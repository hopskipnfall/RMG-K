/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "Replay/AsyncFileWriter.hpp"

#include "Callback.hpp"
#include "Replay/FilePublish.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace rmgk::replay
{
namespace
{
void Warn(const char* prefix, const std::filesystem::path& path = {}) noexcept
{
    try
    {
        std::string msg(prefix);
        if (!path.empty())
        {
            msg += ": ";
            msg += path.string();
        }
        CoreAddCallbackMessage(CoreDebugMessageType::Warning, std::move(msg));
    }
    catch (...)
    {
    }
}

void WarnDetail(const char* prefix, const std::string& detail,
                const std::filesystem::path& path) noexcept
{
    try
    {
        std::string msg(prefix);
        if (!detail.empty())
        {
            msg += " (";
            msg += detail;
            msg += ")";
        }
        if (!path.empty())
        {
            msg += ": ";
            msg += path.string();
        }
        CoreAddCallbackMessage(CoreDebugMessageType::Warning, std::move(msg));
    }
    catch (...)
    {
    }
}

void WarnCount(const char* prefix, std::size_t count, const char* suffix) noexcept
{
    try
    {
        CoreAddCallbackMessage(CoreDebugMessageType::Warning,
                               std::string(prefix) + std::to_string(count) + suffix);
    }
    catch (...)
    {
    }
}

// Streaming zlib deflate (Z_BEST_COMPRESSION) directly over detached slabs.
bool CompressJobStream(const WriteJob& job, std::vector<std::uint8_t>& compressedOut,
                       std::uint32_t& uncompressedSizeOut)
{
    constexpr std::size_t kMaxU32 = std::numeric_limits<std::uint32_t>::max();
    if (job.events.size > kMaxU32) { return false; }
    uncompressedSizeOut = static_cast<std::uint32_t>(job.events.size);

    z_stream zs{};
    if (deflateInit(&zs, Z_BEST_COMPRESSION) != Z_OK) { return false; }

    bool ok = true;
    compressedOut.clear();
    compressedOut.reserve(static_cast<std::size_t>(
        deflateBound(&zs, static_cast<uLong>(job.events.size))));
    std::array<std::uint8_t, 32u * 1024u> chunkBuf{};

    auto pump = [&](const std::uint8_t* input, std::size_t len, int flush) {
        if (!ok) { return; }
        assert(len <= std::numeric_limits<uInt>::max());
        zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(input));
        zs.avail_in = static_cast<uInt>(len);
        while (zs.avail_in > 0 || flush == Z_FINISH)
        {
            zs.next_out = reinterpret_cast<Bytef*>(chunkBuf.data());
            zs.avail_out = static_cast<uInt>(chunkBuf.size());
            const int rc = deflate(&zs, flush);
            if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR)
            {
                ok = false;
                return;
            }
            const std::size_t produced = chunkBuf.size() - zs.avail_out;
            if (produced > 0)
            {
                compressedOut.insert(compressedOut.end(), chunkBuf.data(), chunkBuf.data() + produced);
            }
            if (rc == Z_STREAM_END) { break; }
            if (flush != Z_FINISH && zs.avail_in == 0) { break; }
        }
    };

    job.events.ForEachSlice([&](const std::uint8_t* ptr, std::size_t len) {
        pump(ptr, len, Z_NO_FLUSH);
    });
    pump(nullptr, 0, Z_FINISH);
    deflateEnd(&zs);
    return ok && compressedOut.size() <= kMaxU32;
}
} // namespace

AsyncFileWriter::AsyncFileWriter(std::size_t maxQueuedJobs) noexcept
    : maxQueuedJobs_(std::max<std::size_t>(1u, maxQueuedJobs))
{
}

AsyncFileWriter::~AsyncFileWriter()
{
    this->Shutdown();
}

bool AsyncFileWriter::Start() noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(this->mutex_);
        if (this->stopping_)
        {
            Warn("Replay: cannot start writer after shutdown");
            return false;
        }
        if (this->started_) { return true; }
        this->worker_ = std::thread(&AsyncFileWriter::WorkerLoop, this);
        this->started_ = true;
        return true;
    }
    catch (...)
    {
        Warn("Replay: failed to start background writer thread");
        return false;
    }
}

bool AsyncFileWriter::Enqueue(WriteJob job) noexcept
{
    // Note: if Enqueue rejects a job, its DetachedBuffer is freed on the caller
    // thread when `job` unwinds (rare error path only).
    if (job.targetPath.empty())
    {
        Warn("Replay: cannot queue match with empty output path");
        return false;
    }
    if (job.events.failed || job.events.size == 0)
    {
        Warn(job.events.failed ? "Replay: refusing to write failed event stream"
                               : "Replay: refusing to write empty event stream",
             job.targetPath);
        return false;
    }
    try
    {
        std::unique_lock<std::mutex> lock(this->mutex_);
        if (this->stopping_)
        {
            lock.unlock();
            Warn("Replay: writer shutting down, dropping match", job.targetPath);
            return false;
        }
        if (!this->started_)
        {
            lock.unlock();
            Warn("Replay: background writer not started, dropping match", job.targetPath);
            return false;
        }
        if (this->queue_.size() >= this->maxQueuedJobs_)
        {
            const std::size_t cap = this->maxQueuedJobs_;
            lock.unlock();
            WarnCount("Replay: write queue full (", cap, " pending), dropping match");
            return false;
        }
        this->queue_.push_back(std::move(job));
        this->workCv_.notify_one();
        return true;
    }
    catch (...)
    {
        Warn("Replay: failed to queue match for background write", job.targetPath);
        return false;
    }
}

bool AsyncFileWriter::Flush(std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lock(this->mutex_);
    return this->doneCv_.wait_for(lock, timeout, [this]() {
        return this->queue_.empty() && !this->writing_;
    });
}

void AsyncFileWriter::Shutdown(std::chrono::milliseconds timeout)
{
    // Serialize shutdown callers under joinMutex_ so two concurrent Shutdown()
    // calls both wait until the drain and worker join have completed.
    std::lock_guard<std::mutex> joinLock(this->joinMutex_);
    std::thread toJoin;
    std::size_t unwritten = 0;
    {
        std::unique_lock<std::mutex> lock(this->mutex_);
        this->stopping_ = true;
        this->workCv_.notify_all();
        const bool drained = this->doneCv_.wait_for(lock, timeout, [this]() {
            return this->queue_.empty() && !this->writing_;
        });
        if (!drained)
        {
            unwritten = this->queue_.size();
            this->queue_.clear();
            this->abandonQueued_ = true;
            this->workCv_.notify_all();
        }
        toJoin = std::move(this->worker_);
    }
    if (unwritten > 0)
    {
        WarnCount("Replay: shutdown timed out, dropped ", unwritten, " unwritten match(es)");
    }
    if (toJoin.joinable())
    {
        toJoin.join();
    }
}

void AsyncFileWriter::WorkerLoop()
{
    while (true)
    {
        WriteJob job;
        {
            std::unique_lock<std::mutex> lock(this->mutex_);
            this->workCv_.wait(lock, [this]() {
                return this->stopping_ || !this->queue_.empty();
            });
            if (this->abandonQueued_ || this->queue_.empty())
            {
                if (this->stopping_) { return; }
                continue;
            }
            job = std::move(this->queue_.front());
            this->queue_.pop_front();
            this->writing_ = true;
        }

        try
        {
            WriteJobToDisk(job);
        }
        catch (...)
        {
            Warn("Replay: unexpected error writing replay", job.targetPath);
        }

        {
            std::lock_guard<std::mutex> lock(this->mutex_);
            this->writing_ = false;
            if (this->queue_.empty() || this->abandonQueued_)
            {
                this->doneCv_.notify_all();
            }
        }
    }
}

bool AsyncFileWriter::WriteJobToDisk(const WriteJob& job)
{
    std::vector<std::uint8_t> compressed;
    std::uint32_t uncompressedLen = 0;
    if (!CompressJobStream(job, compressed, uncompressedLen))
    {
        Warn("Replay: failed to compress replay", job.targetPath);
        return false;
    }

    const auto headerBytes = SerializeHeader(
        job.header, uncompressedLen, static_cast<std::uint32_t>(compressed.size()));
    const PublishResult res = PublishFile(
        job.targetPath.parent_path(),
        job.targetPath.stem().string(),
        job.targetPath.extension().string(),
        headerBytes,
        compressed);
    if (!res.path.has_value())
    {
        WarnDetail("Replay: failed writing replay", res.error, job.targetPath);
        return false;
    }
    return true;
}
} // namespace rmgk::replay
