/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
// Runs the scanner over made-up files (written by the Rust library's tests).
#include "ReplayMatchScanner.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>

#include <cstdio>

static int s_Failures = 0;

#define CHECK(condition)                                                        \
    do                                                                          \
    {                                                                           \
        if (!(condition))                                                       \
        {                                                                       \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
            s_Failures++;                                                       \
        }                                                                       \
    } while (false)

namespace
{

using Unreadable = ReplayMatchScanner::UnreadableFile;

struct Scan
{
    std::vector<ReplayMatchScanner::Result> results;
    std::vector<ReplayMatchScanner::LooseSession> loose;
    std::vector<Unreadable> unreadable;
};

Scan scan(const QDir& root)
{
    ReplayMatchScanner scanner;
    ReplayMatchScanner::Recording recording;
    recording.path = root.absoluteFilePath(QStringLiteral("Records/game.krec"));
    recording.timestamp = 1800000000;
    recording.records = 1000;
    scanner.start({recording}, root.absoluteFilePath(QStringLiteral("Replays")),
                  root.absoluteFilePath(QStringLiteral("cache.json")));

    Scan found;
    for (bool running = true; running;)
    {
        running = scanner.isRunning();
        auto loose = scanner.takeLooseSessions();
        auto unreadable = scanner.takeUnreadableFiles();
        auto results = scanner.takeResults();
        for (auto& result : results)
        {
            found.results.push_back(std::move(result));
        }
        if (!loose.empty())
        {
            // never before every recording has had its turn
            CHECK(found.results.size() == 1u);
            CHECK(found.loose.empty());
            found.loose = std::move(loose);
        }
        for (auto& file : unreadable)
        {
            found.unreadable.push_back(std::move(file));
        }
        QThread::msleep(1);
    }
    return found;
}

void write(const QString& path, const QByteArray& data, qint64 secondsAgo)
{
    QFile file(path);
    CHECK(file.open(QIODevice::WriteOnly));
    file.write(data);
    file.flush();
    file.setFileTime(QDateTime::currentDateTime().addSecs(-secondsAgo), QFileDevice::FileModificationTime);
}

QByteArray read(const QString& path)
{
    QFile file(path);
    CHECK(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

const Unreadable* named(const Scan& found, const char* name)
{
    for (const Unreadable& file : found.unreadable)
    {
        if (file.path.endsWith(QLatin1String(name)))
        {
            return &file;
        }
    }
    return nullptr;
}

void checkMatches(const Scan& found)
{
    using Rating = ReplayMatches::Match::Rating;
    CHECK(found.results.size() == 1u);
    if (found.results.size() != 1u)
    {
        return;
    }
    const auto& linked = found.results[0].matches;
    CHECK(linked.size() == 2u);
    for (const ReplayMatches::Match& match : linked)
    {
        CHECK(match.rating != Rating::Unknown);
        CHECK(match.desync == ReplayMatches::Match::Desync::NotChecked);
    }
    // the other player's file, found under the same recording
    if (linked.size() == 2u)
    {
        CHECK(linked[0].copies.size() == 1u && linked[1].copies.empty());
    }
    // the day before's, then the one the recording hasn't; no second copy
    CHECK(found.loose.size() == 2u);
    if (found.loose.size() == 2u)
    {
        CHECK(found.loose[0].matches.size() == 1u && found.loose[0].folder.endsWith(QLatin1String("/old")));
        CHECK(found.loose[1].matches.size() == 1u);
        CHECK(found.loose[1].matches[0].path.ends_with("extra.rmgr"));
        CHECK(found.loose[1].matches[0].start == 0 && found.loose[1].matches[0].length > 300);
        CHECK(found.loose[1].timestamp == 1800000040);
        CHECK(found.loose[1].game == QLatin1String("SmashRemix2.0.1"));
    }
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    QTemporaryDir temporary;
    CHECK(temporary.isValid());
    const QDir root(temporary.path());

    const QDir data(QStringLiteral(TEST_DATA_DIR));
    QDirIterator files(data.path(), QDir::Files, QDirIterator::Subdirectories);
    while (files.hasNext())
    {
        const QString source = files.next();
        const QString target = root.absoluteFilePath(data.relativeFilePath(source));
        root.mkpath(QFileInfo(target).absolutePath());
        CHECK(QFile::copy(source, target));
    }

    const Scan first = scan(root);
    checkMatches(first);
    CHECK(first.unreadable.empty());
    // again, from the cache
    checkMatches(scan(root));

    const QString session = root.absoluteFilePath(QStringLiteral("Replays/2027/session/"));
    const QByteArray whole = read(session + "first.rmgr");
    QByteArray newer = whole;
    newer[4] = 8;
    QByteArray random;
    for (int i = 0; i < 4000; i++)
    {
        random.append(static_cast<char>(i * 31 + 7));
    }
    write(session + "cut.rmgr", whole.left(whole.size() / 2), 3600);
    write(session + "empty.rmgr", {}, 3600);
    write(session + "random.rmgr", random, 3600);
    write(session + "newer.rmgr", newer, 0);
    write(root.absoluteFilePath(QStringLiteral("Replays/arriving.rmgr")), whole.left(whole.size() / 2), 0);

    const Scan broken = scan(root);
    checkMatches(broken);
    CHECK(broken.unreadable.size() == 5u);
    for (const char* name : {"cut.rmgr", "empty.rmgr", "random.rmgr"})
    {
        const Unreadable* file = named(broken, name);
        CHECK(file != nullptr && file->kind == Unreadable::Kind::Damaged && !file->reason.isEmpty());
        CHECK(file != nullptr && file->recording.endsWith(QLatin1String("game.krec")));
    }
    CHECK(named(broken, "newer.rmgr") != nullptr &&
          named(broken, "newer.rmgr")->kind == Unreadable::Kind::NewerVersion);
    const Unreadable* arriving = named(broken, "arriving.rmgr");
    CHECK(arriving != nullptr && arriving->kind == Unreadable::Kind::BeingWritten);
    CHECK(arriving != nullptr && arriving->recording.isEmpty() && arriving->looseSession.isEmpty());

    // A damaged file beside a loose match in an import folder must not
    // become part of that session's Delete action, even on a cached scan.
    write(root.absoluteFilePath(QStringLiteral("Replays/old/unrelated.rmgr")), random, 3600);
    for (int i = 0; i < 2; ++i)
    {
        const Scan imports = scan(root);
        checkMatches(imports);
        const Unreadable* unrelated = named(imports, "unrelated.rmgr");
        CHECK(unrelated != nullptr && unrelated->kind == Unreadable::Kind::Damaged);
        CHECK(unrelated != nullptr && unrelated->recording.isEmpty() && unrelated->looseSession.isEmpty());
    }

    // finished since: it's read, and no longer reported
    write(root.absoluteFilePath(QStringLiteral("Replays/arriving.rmgr")), whole, 0);
    CHECK(scan(root).unreadable.size() == 5u);

    return s_Failures == 0 ? 0 : 1;
}
