/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef REPLAYMATCHSCANNER_HPP
#define REPLAYMATCHSCANNER_HPP

#ifdef NETPLAY

#include "ReplayMatches.hpp"

#include <QString>
#include <QVector>

#include <memory>
#include <vector>

// Finds the match replays of recordings on a worker thread. The owner collects
// what's been found from a timer. Destroying it cancels the search without
// waiting for it.
class ReplayMatchScanner
{
public:
    struct Recording
    {
        QString path;
        qint64 timestamp = 0; // its header's, in seconds
        qint64 records = 0;   // input records
        QString game;         // the ROM's name as .rmgr files give it, empty when not known
        bool unrecordable = false; // see ReplayMatches::RecordingInfo
    };

    struct Result
    {
        QString path; // the recording's
        std::vector<ReplayMatches::Match> matches;
    };

    // Matches no recording has. They aren't located, and `length` is the file's.
    struct LooseSession
    {
        QString folder;
        qint64 timestamp = 0; // of its first match, in seconds
        QString game;
        std::vector<ReplayMatches::Match> matches; // in the order played
    };

    // A .rmgr file that couldn't be read.
    struct UnreadableFile
    {
        enum class Kind
        {
            Damaged,
            BeingWritten, // cut short, and changed in the last minute
            NewerVersion
        };

        QString path;
        Kind kind = Kind::Damaged;
        QString reason; // in plain words
        // when it's in a session folder whose other files were claimed: by
        // which recording (its path), or which loose session (its folder)
        QString recording;
        QString looseSession;
    };

    // false in a build without the Rust library
    static bool isAvailable();

    ~ReplayMatchScanner();

    // Cancels what's running and searches again. replaysDirectory holds the
    // .rmgr files, in any layout; cachePath is where results are kept.
    void start(const QVector<Recording>& recordings, const QString& replaysDirectory, const QString& cachePath);
    void cancel();
    // A recording comes a second time, at the end, when its matches turn out
    // to be others than first given: ones placed in it by time rather than by
    // their inputs (Match::located is false), or with more Match::copies. Both
    // are complete once isRunning() is false.
    std::vector<Result> takeResults();
    // All of them, once, after every recording has been tried; a new start()
    // gives the whole list again. Collect it after isRunning() turns false.
    std::vector<LooseSession> takeLooseSessions();
    // As takeLooseSessions(), of the files that couldn't be read.
    std::vector<UnreadableFile> takeUnreadableFiles();
    bool isRunning() const;

private:
    struct Job;
    std::shared_ptr<Job> m_job;
};

#endif // NETPLAY
#endif // REPLAYMATCHSCANNER_HPP
