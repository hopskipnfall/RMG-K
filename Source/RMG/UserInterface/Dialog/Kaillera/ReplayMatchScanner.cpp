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

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>
#include <QThreadPool>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>

struct ReplayMatchScanner::Job
{
    std::atomic<bool> canceled = false;
    std::atomic<bool> done = false;
    std::mutex mutex;
    std::vector<Result> results;
    std::vector<LooseSession> loose;
    std::vector<UnreadableFile> unreadable;
};

namespace
{

// change when matching or what's kept changes, to search again
constexpr int kCacheVersion = 12;
// far more than a match of an hour takes
constexpr qint64 kMaxReplaySize = 64 * 1024 * 1024;
constexpr qint64 kReplayHeaderSize = 152;
constexpr int kSaveIntervalMs = 5000;
// a file cut short that changed this recently may still be arriving
constexpr qint64 kBeingWrittenMs = 60 * 1000;

struct ReplayFile
{
    QString path;
    qint64 size = 0;
    qint64 modified = 0;
    quint64 recordedAt = 0; // 0 when it isn't a match replay
    QString sessionFolder;  // relative, when in the recorder's <year>/<session>/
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
    match.recordedAt = file.recordedAt;
    match.path = file.path.toStdString();
    match.size = static_cast<std::uint64_t>(file.size);
    match.start = link.value("start").toInteger();
    match.length = link.value("length").toInteger();
    match.aborted = summary.value("aborted").toBool(true);
    match.gameType = summary.value("gameType").toInt();
    match.game = summary.value("goodName").toString().toStdString();
    match.stage = summary.value("stage").toString().toStdString();
    const QString rating = summary.value("replayability").toString();
    match.rating = rating == QLatin1String("replayable") ? ReplayMatches::Match::Rating::Replayable
        : rating == QLatin1String("unsupported") ? ReplayMatches::Match::Rating::Unsupported
        : ReplayMatches::Match::Rating::Unknown;
    const QString desync = summary.value("desync").toString();
    match.desync = desync == QLatin1String("possible") ? ReplayMatches::Match::Desync::Possible
        : desync == QLatin1String("noSigns") ? ReplayMatches::Match::Desync::NoSigns
        : ReplayMatches::Match::Desync::NotChecked;
    match.desyncFrame = summary.value("desyncFrame").toInt(-1);
    for (const QJsonValue& reason : summary.value("reasons").toArray())
    {
        match.ratingReasons.push_back(reason.toString().toStdString());
    }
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

// the match, with no position in any recording
static ReplayMatches::Match toUnlocated(const ReplayFile& file, const QJsonObject& summary)
{
    ReplayMatches::Match match = toMatch(file, summary, {{"length", summary.value("frames")}});
    match.located = false;
    return match;
}

static ReplayMatches::ReplayEntry toEntry(const ReplayFile& file, const QJsonObject& summary,
                                          ReplayMatches::Match match)
{
    ReplayMatches::ReplayEntry entry;
    entry.match = std::move(match);
    entry.recordedAt = file.recordedAt;
    entry.game = summary.value("goodName").toString().toStdString();
    entry.inputs = summary.value("inputs").toString().toStdString();
    entry.pressed = summary.value("pressed").toBool();
    entry.sessionFolder = file.sessionFolder.toStdString();
    return entry;
}

using Unreadable = ReplayMatchScanner::UnreadableFile;

// `error` is the library's, or "open" or "large"
static Unreadable unreadableFile(const QString& path, qint64 modified, const QString& error)
{
    const auto text = [](const char* source) { return QCoreApplication::translate("ReplayMatchScanner", source); };
    Unreadable file;
    file.path = path;
    if ((error == QLatin1String("truncated") || error == QLatin1String("damaged")) &&
        QDateTime::currentMSecsSinceEpoch() - modified < kBeingWrittenMs)
    {
        file.kind = Unreadable::Kind::BeingWritten;
        file.reason = text("This file is still being written.");
    }
    else if (error == QLatin1String("newer"))
    {
        file.kind = Unreadable::Kind::NewerVersion;
        file.reason = text("This replay was made by a newer version. Update to read it.");
    }
    else if (error == QLatin1String("truncated"))
    {
        file.reason = text("This file is incomplete.");
    }
    else if (error == QLatin1String("older"))
    {
        file.reason = text("This replay's format is too old to read.");
    }
    else if (error == QLatin1String("large"))
    {
        file.reason = text("This file is too large to be a replay.");
    }
    else if (error == QLatin1String("open"))
    {
        file.reason = text("This file could not be opened.");
    }
    else
    {
        file.reason = text("This file is damaged or is not a replay.");
    }
    return file;
}

// Only the recorder's <year>/<session>/ layout groups files by folder.
// A folder of imported matches may contain unrelated sessions.
static QString sessionFolder(const QString& directory, const QString& path)
{
    const QStringList parts = QDir(directory).relativeFilePath(path).split('/');
    if (parts.size() != 3 || parts[0].size() != 4)
        return {};
    bool year = false;
    parts[0].toUInt(&year);
    return year ? parts[0] + '/' + parts[1] : QString();
}

// Every .rmgr below the folder, with when each was recorded. Only the headers
// of files not seen before are read. Failures aren't kept: the file is read
// again next time.
static std::vector<ReplayFile> listReplays(const QString& directory, QJsonObject& cache,
                                           std::vector<Unreadable>& unreadable,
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
                unreadable.push_back(unreadableFile(file.path, file.modified, QStringLiteral("open")));
                continue;
            }
            const QByteArray head = replay.read(kReplayHeaderSize);
            const QJsonObject header = takeJson(rmgk_replays_header(bytes(head), head.size()));
            const QString error = header.value("error").toString();
            if (header.isEmpty() || !error.isEmpty())
            {
                unreadable.push_back(unreadableFile(file.path, file.modified, error));
                continue;
            }
            entry = QJsonObject{{"size", file.size}, {"modified", file.modified},
                                {"recordedAt", header.value("recordedAt").toInteger()}};
        }
        seen.insert(file.path, entry);
        file.sessionFolder = sessionFolder(directory, file.path);
        file.recordedAt = static_cast<quint64>(entry.value("recordedAt").toInteger());
        if (file.size > kMaxReplaySize)
        {
            unreadable.push_back(unreadableFile(file.path, file.modified, QStringLiteral("large")));
        }
        else if (file.recordedAt == 0)
        {
            unreadable.push_back(unreadableFile(file.path, file.modified, QStringLiteral("damaged")));
        }
        else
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
        if (!KailleraExport::ParseKrecFile(std::filesystem::path(path.toStdU16String()), data, nullptr))
        {
            return;
        }
        m_parsed = true;
        const auto add = [this](const std::string& name) {
            const QString player = QString::fromStdString(ReplayMatches::KrecName(name));
            if (!player.isEmpty() && !m_players.contains(player))
            {
                m_players.append(player);
            }
        };
        for (const std::string& name : data.header.playerNames)
        {
            add(name);
        }
        // and who joined or changed ports later
        for (const KailleraExport::KrecPortChange& change : data.portChanges)
        {
            add(change.name);
        }
        if (data.header.numPlayers < 1 || data.header.numPlayers > 4)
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
        m_krec = rmgk_replays_krec_new(data.inputData.data(), count, width);
    }
    ~KrecHandle() { rmgk_replays_krec_free(m_krec); }
    KrecHandle(const KrecHandle&) = delete;
    KrecHandle& operator=(const KrecHandle&) = delete;

    const RmgkReplaysKrec* get() const { return m_krec; }
    // false for a file that can't be read, whose players aren't known then
    bool parsed() const { return m_parsed; }
    const QJsonArray& players() const { return m_players; }

private:
    bool m_parsed = false;
    QJsonArray m_players;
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

// Whether one file's inputs begin with all of another's; the answer is kept
// with the shorter file.
static bool beginsWith(const std::vector<ReplayFile>& files, QJsonObject& replays,
                       const std::string& longerPath, const std::string& shorterPath)
{
    const QString longer = QString::fromStdString(longerPath);
    const QString shorter = QString::fromStdString(shorterPath);
    const auto file = std::find_if(files.begin(), files.end(),
                                   [&](const ReplayFile& f) { return f.path == longer; });
    if (file == files.end())
    {
        return false;
    }
    QJsonObject entry = replays.value(shorter).toObject();
    QJsonObject answers = entry.value("beginsWith").toObject();
    QJsonObject answer = answers.value(longer).toObject();
    if (!isSameFile(answer, file->size, file->modified))
    {
        QFile a(longer), b(shorter);
        if (!a.open(QIODevice::ReadOnly) || !b.open(QIODevice::ReadOnly))
        {
            return false;
        }
        const QByteArray first = a.readAll();
        const QByteArray second = b.readAll();
        const bool yes = rmgk_replays_begins_with(bytes(first), first.size(), bytes(second), second.size()) != 0;
        answer = QJsonObject{{"size", file->size}, {"modified", file->modified}, {"yes", yes}};
        answers.insert(longer, answer);
        entry.insert("beginsWith", answers);
        replays.insert(shorter, entry);
    }
    return answer.value("yes").toBool();
}

// What's known of a recording that was searched.
struct Searched
{
    ReplayMatchScanner::Result given; // as first delivered
    std::vector<ReplayMatches::Match> located;
    ReplayMatches::RecordingInfo info;
    bool readable = false; // its players are known
    std::vector<ReplayMatches::ReplayEntry> placed; // by time
};

// Places the files no recording's inputs have in a recording by time, and
// returns the sessions of those that fit none. What the files hold is kept in
// `replays` with their headers.
static std::vector<ReplayMatchScanner::LooseSession> placeUnlocated(
    const std::vector<ReplayFile>& files, const QSet<QString>& claimedPaths,
    const std::vector<ReplayMatches::ReplayEntry>& claimed, std::vector<Searched>& searched, QJsonObject& replays,
    std::vector<Unreadable>& unreadable, const std::atomic<bool>& canceled, const std::function<void()>& keep,
    std::vector<ReplayMatches::ClaimedCopy>& claimedCopies)
{
    std::vector<ReplayMatches::ReplayEntry> unlocated;
    for (const ReplayFile& file : files)
    {
        if (canceled)
        {
            return {};
        }
        if (claimedPaths.contains(file.path))
        {
            continue;
        }
        QJsonObject entry = replays.value(file.path).toObject();
        if (!entry.contains("summary"))
        {
            QFile replay(file.path);
            if (!replay.open(QIODevice::ReadOnly))
            {
                unreadable.push_back(unreadableFile(file.path, file.modified, QStringLiteral("open")));
                continue;
            }
            const QByteArray data = replay.readAll();
            const QJsonObject summary = takeJson(rmgk_replays_summary(bytes(data), data.size()));
            const QString error = summary.value("error").toString();
            if (summary.isEmpty() || !error.isEmpty())
            {
                unreadable.push_back(unreadableFile(file.path, file.modified, error));
                continue;
            }
            entry.insert("summary", summary);
            replays.insert(file.path, entry);
            keep();
        }
        const QJsonObject summary = entry.value("summary").toObject();
        unlocated.push_back(toEntry(file, summary, toUnlocated(file, summary)));
    }

    unlocated = ReplayMatches::DropCopies(
        std::move(unlocated), claimed, &claimedCopies, [&](const std::string& longer, const std::string& shorter) {
            return !canceled && beginsWith(files, replays, longer, shorter);
        });

    std::vector<ReplayMatches::RecordingInfo> recordings;
    std::vector<Searched*> recordingOf;
    for (Searched& recording : searched)
    {
        if (recording.readable)
        {
            recordings.push_back(recording.info);
            recordingOf.push_back(&recording);
        }
    }
    const std::vector<int> placed = ReplayMatches::PlaceByTime(unlocated, recordings);
    std::vector<ReplayMatches::ReplayEntry> loose;
    for (size_t i = 0; i < unlocated.size(); i++)
    {
        (placed[i] < 0 ? loose : recordingOf[placed[i]]->placed).push_back(std::move(unlocated[i]));
    }

    std::vector<ReplayMatchScanner::LooseSession> sessions;
    for (ReplayMatches::LooseSession& found : ReplayMatches::GroupSessions(std::move(loose)))
    {
        sessions.push_back({QString::fromStdString(found.folder), found.timestamp,
                            QString::fromStdString(found.game), std::move(found.matches)});
    }
    return sessions;
}

// Whether the same files are listed, each with the same copies.
static bool sameFiles(const std::vector<ReplayMatches::Match>& a, const std::vector<ReplayMatches::Match>& b)
{
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto& x, const auto& y) {
        return x.path == y.path && x.located == y.located &&
            std::equal(x.copies.begin(), x.copies.end(), y.copies.begin(), y.copies.end(),
                       [](const auto& c, const auto& d) { return c.path == d.path; });
    });
}

// The recordings whose matches are others than first given: with those placed
// by time, and with the copies among the files no recording's inputs have.
static std::vector<ReplayMatchScanner::Result> changedResults(
    const std::vector<Searched>& searched, const std::vector<ReplayMatches::ClaimedCopy>& copies)
{
    std::vector<ReplayMatchScanner::Result> changed;
    for (const Searched& recording : searched)
    {
        ReplayMatchScanner::Result result{recording.given.path, recording.located};
        for (const ReplayMatches::ReplayEntry& entry : recording.placed)
        {
            result.matches.push_back(entry.match);
        }
        ReplayMatches::SortAndDeduplicate(result.matches);
        for (const ReplayMatches::ClaimedCopy& copy : copies)
        {
            for (ReplayMatches::Match& match : result.matches)
            {
                // the claimed file may itself be one of the match's copies
                const bool of = match.path == copy.of ||
                    std::any_of(match.copies.begin(), match.copies.end(),
                                [&](const ReplayMatches::Copy& other) { return other.path == copy.of; });
                if (of)
                {
                    ReplayMatches::AddCopy(match, copy.copy);
                }
            }
        }
        if (!sameFiles(result.matches, recording.given.matches))
        {
            changed.push_back(std::move(result));
        }
    }
    return changed;
}

// Says which recording or loose session has each file's session folder.
static void placeUnreadable(const QString& directory, std::vector<Unreadable>& unreadable,
                            const QHash<QString, QString>& recordingOfFolder,
                            const std::vector<ReplayMatchScanner::LooseSession>& loose)
{
    for (Unreadable& file : unreadable)
    {
        if (sessionFolder(directory, file.path).isEmpty())
            continue;
        const QString folder = QFileInfo(file.path).absolutePath();
        file.recording = recordingOfFolder.value(folder);
        for (const ReplayMatchScanner::LooseSession& session : loose)
        {
            if (file.recording.isEmpty() && session.folder == folder)
            {
                file.looseSession = folder;
            }
        }
    }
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
        std::vector<Unreadable> unreadable;
        const std::vector<ReplayFile> files = listReplays(replaysDirectory, replays, unreadable, job->canceled);

        QElapsedTimer sinceSave;
        sinceSave.start();
        QJsonObject current; // entries of the recordings that are still there
        QSet<QString> claimedPaths;
        std::vector<ReplayMatches::ReplayEntry> claimed;
        std::vector<Searched> searched; // to give again if their matches change
        // of the recorder's session folders only: others hold anything
        QHash<QString, QString> recordingOfFolder;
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
            // placed here by time the last time: listed at once, so that they
            // don't go and come back
            const QJsonArray placedBefore = entry.value("placed").toArray();

            // the replays whose time falls in the recording's
            const std::uint64_t earliest =
                static_cast<std::uint64_t>(std::max<qint64>(0, recording.timestamp - 3600)) * 1000;
            auto file = std::lower_bound(files.begin(), files.end(), earliest,
                [](const ReplayFile& f, std::uint64_t at) { return f.recordedAt < at; });
            std::unique_ptr<KrecHandle> krec; // read when there's a replay to look for
            Searched now;
            Result& result = now.given;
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
                        if (krec->parsed())
                        {
                            entry.insert("players", krec->players());
                        }
                    }
                    pair = QJsonObject{{"size", file->size}, {"modified", file->modified}};
                    QFile replay(file->path);
                    if (krec->get() != nullptr && replay.open(QIODevice::ReadOnly))
                    {
                        const QByteArray data = replay.readAll();
                        const QJsonObject located = takeJson(rmgk_replays_locate(
                            krec->get(), bytes(data), data.size()));
                        if (located.value("link").isObject())
                        {
                            pair.insert("link", located.value("link"));
                            pair.insert("summary", located.value("summary"));
                        }
                        else if (located.value("summary").isObject())
                        {
                            // kept for placing it by time, without reading it again
                            QJsonObject cached = replays.value(file->path).toObject();
                            cached.insert("summary", located.value("summary"));
                            replays.insert(file->path, cached);
                        }
                    }
                }
                found.insert(file->path, pair);
                if (pair.contains("link"))
                {
                    const QJsonObject summary = pair.value("summary").toObject();
                    result.matches.push_back(toMatch(*file, summary, pair.value("link").toObject()));
                    claimedPaths.insert(file->path);
                    if (!file->sessionFolder.isEmpty())
                    {
                        recordingOfFolder.insert(QFileInfo(file->path).absolutePath(), recording.path);
                    }
                    claimed.push_back(toEntry(*file, summary, result.matches.back()));
                    now.located.push_back(result.matches.back());
                    if (!file->sessionFolder.isEmpty())
                    {
                        now.info.sessionFolders.insert(file->sessionFolder.toStdString());
                    }
                }
                else if (placedBefore.contains(file->path) && !claimedPaths.contains(file->path))
                {
                    const QJsonObject summary = replays.value(file->path).toObject().value("summary").toObject();
                    if (!summary.isEmpty())
                    {
                        result.matches.push_back(toUnlocated(*file, summary));
                    }
                }
            }
            if (job->canceled)
            {
                break;
            }
            entry.insert("replays", found);
            current.insert(recording.path, entry);
            kept.insert(recording.path, entry);

            now.readable = entry.contains("players");
            now.info.timestamp = recording.timestamp;
            now.info.records = recording.records;
            now.info.game = recording.game.toStdString();
            now.info.unrecordable = recording.unrecordable;
            for (const QJsonValue& player : entry.value("players").toArray())
            {
                now.info.players.push_back(player.toString().toStdString());
            }
            ReplayMatches::SortAndDeduplicate(now.located);
            ReplayMatches::SortAndDeduplicate(result.matches);
            {
                std::lock_guard<std::mutex> lock(job->mutex);
                job->results.push_back(result);
            }
            searched.push_back(std::move(now));
            if (sinceSave.elapsed() > kSaveIntervalMs)
            {
                writeCache(cachePath, replays, kept);
                sinceSave.restart();
            }
        }
        std::vector<ReplayMatches::ClaimedCopy> claimedCopies;
        std::vector<LooseSession> loose = placeUnlocated(files, claimedPaths, claimed, searched, replays, unreadable, job->canceled, [&]() {
            if (sinceSave.elapsed() > kSaveIntervalMs)
            {
                writeCache(cachePath, replays, kept);
                sinceSave.restart();
            }
        }, claimedCopies);
        for (const Searched& recording : searched)
        {
            if (job->canceled)
            {
                break;
            }
            QJsonArray placed;
            for (const ReplayMatches::ReplayEntry& file : recording.placed)
            {
                const QString path = QString::fromStdString(file.match.path);
                placed.append(path);
                const QString folder = QFileInfo(path).absolutePath();
                if (!file.sessionFolder.empty() && !recordingOfFolder.contains(folder))
                {
                    recordingOfFolder.insert(folder, recording.given.path);
                }
            }
            QJsonObject entry = current.value(recording.given.path).toObject();
            entry.insert("placed", placed);
            current.insert(recording.given.path, entry);
            kept.insert(recording.given.path, entry);
        }
        {
            std::lock_guard<std::mutex> lock(job->mutex);
            if (!job->canceled)
            {
                for (Result& result : changedResults(searched, claimedCopies))
                {
                    job->results.push_back(std::move(result));
                }
            }
            placeUnreadable(replaysDirectory, unreadable, recordingOfFolder, loose);
            job->loose = std::move(loose);
            job->unreadable = std::move(unreadable);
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

std::vector<ReplayMatchScanner::LooseSession> ReplayMatchScanner::takeLooseSessions()
{
    std::vector<LooseSession> sessions;
    if (m_job != nullptr)
    {
        std::lock_guard<std::mutex> lock(m_job->mutex);
        sessions.swap(m_job->loose);
    }
    return sessions;
}

std::vector<ReplayMatchScanner::UnreadableFile> ReplayMatchScanner::takeUnreadableFiles()
{
    std::vector<UnreadableFile> files;
    if (m_job != nullptr)
    {
        std::lock_guard<std::mutex> lock(m_job->mutex);
        files.swap(m_job->unreadable);
    }
    return files;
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

std::vector<ReplayMatchScanner::LooseSession> ReplayMatchScanner::takeLooseSessions()
{
    return {};
}

std::vector<ReplayMatchScanner::UnreadableFile> ReplayMatchScanner::takeUnreadableFiles()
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
