/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef CORE_REPLAY_ASYNCFILEWRITER_HPP
#define CORE_REPLAY_ASYNCFILEWRITER_HPP

#include "Replay/EventBuffer.hpp"
#include "Replay/RmgrFormat.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>

namespace rmgk::replay
{
// Completed match payload moved from the emulation thread to AsyncFileWriter.
struct WriteJob
{
    std::filesystem::path targetPath;
    HeaderInfo header;
    EventBuffer::DetachedBuffer events;
};

// Persistent single-thread worker that deflate-compresses and atomically writes
// completed .rmgr files without blocking or throwing on the emulation thread.
// Call Start() when a session begins; Enqueue() never spawns a thread.
class AsyncFileWriter
{
  public:
    static constexpr std::size_t kDefaultMaxQueuedJobs = 8;
    static constexpr std::chrono::seconds kDefaultShutdownTimeout{10};

    // Constructs a writer whose waiting queue holds at most maxQueuedJobs pending matches
    // (plus at most 1 match currently being compressed and written by the worker).
    explicit AsyncFileWriter(std::size_t maxQueuedJobs = kDefaultMaxQueuedJobs) noexcept;

    // Drains pending jobs up to the default timeout and joins the worker thread.
    ~AsyncFileWriter();

    AsyncFileWriter(const AsyncFileWriter&) = delete;
    AsyncFileWriter& operator=(const AsyncFileWriter&) = delete;

    // Starts the background worker thread; returns false and warns if thread creation fails.
    bool Start() noexcept;

    // Queues a match for off-thread compression and write; returns false and warns on error or overflow.
    bool Enqueue(WriteJob job) noexcept;

    // Waits until queued and in-flight jobs finish, or returns false if timeout expires first.
    bool Flush(std::chrono::milliseconds timeout);

    // Stops accepting new jobs, waits up to timeout for queued work to drain, warns on
    // unwritten matches if timeout expires, and joins the worker thread.
    void Shutdown(std::chrono::milliseconds timeout = kDefaultShutdownTimeout);

  private:
    void WorkerLoop();
    static bool WriteJobToDisk(const WriteJob& job);

    std::size_t maxQueuedJobs_ = kDefaultMaxQueuedJobs;
    std::mutex mutex_;
    std::mutex joinMutex_;
    std::condition_variable workCv_;
    std::condition_variable doneCv_;
    std::deque<WriteJob> queue_;
    bool started_ = false;
    bool writing_ = false;
    bool stopping_ = false;
    bool abandonQueued_ = false;
    std::thread worker_;
};
} // namespace rmgk::replay

#endif // CORE_REPLAY_ASYNCFILEWRITER_HPP
