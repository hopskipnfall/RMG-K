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

#include "Replay/RmgrWriter.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace rmgk::replay
{
// Completed match payload moved from the emulation thread to AsyncFileWriter.
// Raw deferredSaves (when non-empty) are unswizzled and chunked off-thread at
// deferredSavesOffset so match start stays cheap on the emulation thread.
struct WriteJob
{
    std::filesystem::path targetPath;
    HeaderInfo header;
    EventBuffer::DetachedBuffer events;
    std::vector<RawSaveKind> deferredSaves;
    std::size_t deferredSavesOffset = 0;
    std::int32_t deferredSavesFrame = 0;
};

// Persistent single-thread worker that deflate-compresses and atomically writes
// completed .rmgr files without blocking or throwing on the emulation thread.
class AsyncFileWriter
{
  public:
    static constexpr std::size_t kDefaultMaxQueuedJobs = 8;

    // Constructs a writer with bounded queue capacity; worker starts lazily on first Enqueue().
    explicit AsyncFileWriter(std::size_t maxQueuedJobs = kDefaultMaxQueuedJobs) noexcept;

    // Drains pending jobs and joins the worker thread.
    ~AsyncFileWriter();

    AsyncFileWriter(const AsyncFileWriter&) = delete;
    AsyncFileWriter& operator=(const AsyncFileWriter&) = delete;

    // Queues a match for off-thread compression and write; returns false and warns on overflow or error.
    bool Enqueue(WriteJob job) noexcept;

    // Waits until all queued and in-flight jobs finish, or returns false on timeout.
    bool Flush(std::chrono::milliseconds timeout);

    // Stops accepting new jobs, drains queued work, and joins the worker thread.
    void Shutdown();

  private:
    void WorkerLoop();
    static bool WriteJobToDisk(const WriteJob& job);

    std::size_t maxQueuedJobs_ = kDefaultMaxQueuedJobs;
    std::mutex mutex_;
    std::condition_variable workCv_;
    std::condition_variable doneCv_;
    std::deque<WriteJob> queue_;
    bool writing_ = false;
    bool stopping_ = false;
    std::thread worker_;
};
} // namespace rmgk::replay

#endif // CORE_REPLAY_ASYNCFILEWRITER_HPP
