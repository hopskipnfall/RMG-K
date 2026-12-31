/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "ReplayMatchScanner.hpp"

#ifdef NETPLAY

#ifdef RMGK_HAVE_REPLAY_MATCHES

#include "Utilities/KailleraExport/KrecParser.hpp"

#include <rmgk_replays.h>

#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QThreadPool>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <mutex>

struct ReplayMatchScanner::Job
{
    std::atomic<bool> canceled = false;
    std::atomic<bool> done = false;
    std::mutex mutex;
    std::vector<Result> results;
};

namespace
{

// change when matching or what's kept changes, to search again
constexpr int kCacheVersion = 2;
// far more than a match of an hour takes
constexpr qint64 kMaxReplaySize = 64 * 1024 * 1024;
constexpr qint64 kReplayHeaderSize = 152;
// how often what's been found is kept, so a search cut short isn't lost
constexpr int kSaveIntervalMs = 5000;

struct ReplayFile
{
    QString path;
    qint64 size = 0;
    qint64 modified = 0;
    quint64 recordedAt = 0; // 0 when it isn't a match replay
};

static QJsonObject takeJson(char* string)
{
    if (string == nullptr)
    {
        return {};
    }
    const QJsonObject object = QJsonDocument::fromJson(QByteArray(string)).object();
    rmgk_replays_string_free(string);
    return object;
}

static const uint8_t* bytes(const QByteArray& data)
{
    return reinterpret_cast<const uint8_t*>(data.constData());
}

static bool isSameFile(const QJsonObject& entry, qint64 size, qint64 modified)
{
    return entry.value("size").toInteger() == size && entry.value("modified").toInteger() == modified;
}

// the match a cache entry holds, placed where `link` says
static ReplayMatches::Match toMatch(const ReplayFile& file, const QJsonObject& summary, const QJsonObject& link)
{
    ReplayMatches::Match match;
    match.path = file.path.toStdString();
    match.size = static_cast<std::uint64_t>(file.size);
    match.start = link.value("start").toInteger();
    match.length = link.value("length").toInteger();
    match.approximate = link.value("approximate").toBool();
    match.aborted = summary.value("aborted").toBool(true);
    match.gameType = summary.value("gameType").toInt();
    match.stage = summary.value("stage").toString().toStdString();
    const QJsonArray ports = summary.value("ports").toArray();
    for (int i = 0; i < 4 && i < ports.size(); i++)
    {
        const QJsonObject object = ports[i].toObject();
        ReplayMatches::Port& port = match.ports[i];
        const QString slot = object.value("slot").toString();
        port.slot = slot == QLatin1String("human") ? ReplayMatches::Port::Slot::Human
            : slot == QLatin1String("cpu") ? ReplayMatches::Port::Slot::Cpu : ReplayMatches::Port::Slot::Empty;
        port.name = object.value("name").toString().toStdString();
        port.character = object.value("character").toString().toStdString();
        port.team = object.value("team").toInt(-1);
        port.stocks = object.value("stocks").toInt(-1);
        port.damage = object.value("damage").toInt(-1);
    }
    return match;
}

// Every .rmgr below the folder, with when each was recorded. Only the headers
// of files not seen before are read.
static std::vector<ReplayFile> listReplays(const QString& directory, QJsonObject& cache,
                                           const std::atomic<bool>& canceled)
{
    std::vector<ReplayFile> files;
    QJsonObject seen;
    QDirIterator iterator(directory, {QStringLiteral("*.rmgr")}, QDir::Files, QDirIterator::Subdirectories);
    while (iterator.hasNext() && !canceled)
    {
        iterator.next();
        const QFileInfo info = iterator.fileInfo();
        ReplayFile file;
        file.path = info.absoluteFilePath();
        file.size = info.size();
        file.modified = info.lastModified().toMSecsSinceEpoch();

        QJsonObject entry = cache.value(file.path).toObject();
        if (!isSameFile(entry, file.size, file.modified))
        {
            QFile replay(file.path);
            if (!replay.open(QIODevice::ReadOnly))
            {
                continue;
            }
            const QByteArray head = replay.read(kReplayHeaderSize);
            const QJsonObject header = takeJson(rmgk_replays_header(bytes(head), head.size()));
            entry = QJsonObject{{"size", file.size}, {"modified", file.modified},
                                {"recordedAt", header.value("recordedAt").toInteger()}};
        }
        seen.insert(file.path, entry);
        file.recordedAt = static_cast<quint64>(entry.value("recordedAt").toInteger());
        if (file.recordedAt != 0 && file.size <= kMaxReplaySize)
        {
            files.push_back(std::move(file));
        }
    }
    if (!canceled)
    {
        cache = seen; // without the files that are gone
    }
    std::sort(files.begin(), files.end(),
              [](const ReplayFile& a, const ReplayFile& b) { return a.recordedAt < b.recordedAt; });
    return files;
}

// A recording's inputs, ready for finding matches in them.
class KrecHandle
{
public:
    explicit KrecHandle(const QString& path)
    {
        KailleraExport::KrecData data;
        if (!KailleraExport::ParseKrecFile(std::filesystem::path(path.toStdU16String()), data, nullptr) ||
            data.header.numPlayers < 1 || data.header.numPlayers > 4)
        {
            return;
        }
        const size_t width = static_cast<size_t>(data.header.numPlayers) * 4;
        const size_t count = static_cast<size_t>(data.totalInputFrames);
        // records of another size (a few old recordings) can't be lined up
        if (data.inputData.size() != count * width)
        {
            return;
        }
        std::string names;
        for (const std::string& name : data.header.playerNames)
        {
            names += name + '\n';
        }
        for (const KailleraExport::KrecPortChange& change : data.portChanges)
        {
            names += change.name + '\n';
        }
        m_krec = rmgk_replays_krec_new(data.inputData.data(), count, width,
                                       reinterpret_cast<const uint8_t*>(names.data()), names.size());
    }
    ~KrecHandle() { rmgk_replays_krec_free(m_krec); }
    KrecHandle(const KrecHandle&) = delete;
    KrecHandle& operator=(const KrecHandle&) = delete;

    const RmgkReplaysKrec* get() const { return m_krec; }

private:
    RmgkReplaysKrec* m_krec = nullptr;
};

static QJsonObject readCache(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
    {
        return {};
    }
    const QJsonObject cache = QJsonDocument::fromJson(file.readAll()).object();
    return cache.value("version").toInt() == kCacheVersion ? cache : QJsonObject();
}

static void writeCache(const QString& path, const QJsonObject& replays, const QJsonObject& recordings)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
    {
        return;
    }
    file.write(QJsonDocument(QJsonObject{{"version", kCacheVersion}, {"replays", replays},
                                         {"recordings", recordings}}).toJson(QJsonDocument::Compact));
    file.commit();
}

} // namespace

bool ReplayMatchScanner::isAvailable()
{
    return true;
}

void ReplayMatchScanner::start(const QVector<Recording>& recordings, const QString& replaysDirectory,
                               const QString& cachePath)
{
    cancel();
    m_job = std::make_shared<Job>();

    QThreadPool::globalInstance()->start([job = m_job, recordings, replaysDirectory, cachePath]() {
        const QJsonObject cache = readCache(cachePath);
        QJsonObject replays = cache.value("replays").toObject();
        QJsonObject kept = cache.value("recordings").toObject();
        const std::vector<ReplayFile> files = listReplays(replaysDirectory, replays, job->canceled);

        QElapsedTimer sinceSave;
        sinceSave.start();
        QJsonObject current; // entries of the recordings that are still there
        for (const Recording& recording : recordings)
        {
            if (job->canceled)
            {
                break;
            }
            const QFileInfo info(recording.path);
            const qint64 size = info.size();
            const qint64 modified = info.lastModified().toMSecsSinceEpoch();
            QJsonObject entry = kept.value(recording.path).toObject();
            if (!isSameFile(entry, size, modified))
            {
                entry = QJsonObject{{"size", size}, {"modified", modified}};
            }
            const QJsonObject known = entry.value("replays").toObject();
            QJsonObject found;

            // the replays whose time falls in the recording's
            const std::uint64_t earliest =
                static_cast<std::uint64_t>(std::max<qint64>(0, recording.timestamp - 3600)) * 1000;
            auto file = std::lower_bound(files.begin(), files.end(), earliest,
                [](const ReplayFile& f, std::uint64_t at) { return f.recordedAt < at; });
            std::unique_ptr<KrecHandle> krec; // read when there's a replay to look for
            Result result;
            result.path = recording.path;
            for (; file != files.end() && !job->canceled; ++file)
            {
                if (!ReplayMatches::IsInTimeSpan(file->recordedAt, recording.timestamp, recording.records))
                {
                    if (file->recordedAt / 1000 > static_cast<std::uint64_t>(recording.timestamp))
                    {
                        break;
                    }
                    continue;
                }
                QJsonObject pair = known.value(file->path).toObject();
                if (!isSameFile(pair, file->size, file->modified))
                {
                    if (krec == nullptr)
                    {
                        krec = std::make_unique<KrecHandle>(recording.path);
                    }
                    pair = QJsonObject{{"size", file->size}, {"modified", file->modified}};
                    QFile replay(file->path);
                    if (krec->get() != nullptr && replay.open(QIODevice::ReadOnly))
                    {
                        const QByteArray data = replay.readAll();
                        const QJsonObject located = takeJson(rmgk_replays_locate(
                            krec->get(), bytes(data), data.size(),
                            ReplayMatches::EstimateRecord(file->recordedAt, recording.timestamp)));
                        if (located.value("link").isObject())
                        {
                            pair.insert("link", located.value("link"));
                            pair.insert("summary", located.value("summary"));
                        }
                    }
                }
                found.insert(file->path, pair);
                if (pair.contains("link"))
                {
                    result.matches.push_back(
                        toMatch(*file, pair.value("summary").toObject(), pair.value("link").toObject()));
                }
            }
            if (job->canceled)
            {
                break;
            }
            entry.insert("replays", found);
            current.insert(recording.path, entry);
            kept.insert(recording.path, entry);

            ReplayMatches::SortAndDeduplicate(result.matches);
            {
                std::lock_guard<std::mutex> lock(job->mutex);
                job->results.push_back(std::move(result));
            }
            if (sinceSave.elapsed() > kSaveIntervalMs)
            {
                writeCache(cachePath, replays, kept);
                sinceSave.restart();
            }
        }
        writeCache(cachePath, replays, job->canceled ? kept : current);
        job->done = true;
    });
}

void ReplayMatchScanner::cancel()
{
    if (m_job != nullptr)
    {
        m_job->canceled = true;
        m_job.reset();
    }
}

std::vector<ReplayMatchScanner::Result> ReplayMatchScanner::takeResults()
{
    std::vector<Result> results;
    if (m_job != nullptr)
    {
        std::lock_guard<std::mutex> lock(m_job->mutex);
        results.swap(m_job->results);
    }
    return results;
}

bool ReplayMatchScanner::isRunning() const
{
    return m_job != nullptr && !m_job->done;
}

#else // RMGK_HAVE_REPLAY_MATCHES

struct ReplayMatchScanner::Job
{
};

bool ReplayMatchScanner::isAvailable()
{
    return false;
}

void ReplayMatchScanner::start(const QVector<Recording>&, const QString&, const QString&)
{
}

void ReplayMatchScanner::cancel()
{
}

std::vector<ReplayMatchScanner::Result> ReplayMatchScanner::takeResults()
{
    return {};
}

bool ReplayMatchScanner::isRunning() const
{
    return false;
}

#endif // RMGK_HAVE_REPLAY_MATCHES

ReplayMatchScanner::~ReplayMatchScanner()
{
    cancel();
}

#endif // NETPLAY
