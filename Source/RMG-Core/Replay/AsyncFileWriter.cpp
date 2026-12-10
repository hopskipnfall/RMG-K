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
#include <string_view>
#include <vector>

namespace rmgk::replay
{
namespace
{
std::string SafePathUtf8(const std::filesystem::path& path) noexcept
{
    try
    {
        const std::u8string u8 = path.u8string();
        return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    }
    catch (...)
    {
        return "<unprintable path>";
    }
}

void Warn(std::string_view message, const std::filesystem::path& path = {}) noexcept
{
    try
    {
        std::string full(message);
        if (!path.empty())
        {
            full += ": ";
            full += SafePathUtf8(path);
        }
        CoreAddCallbackMessage(CoreDebugMessageType::Warning, std::move(full));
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
    if (job.events.buffer.size > kMaxU32) { return false; }
    uncompressedSizeOut = static_cast<std::uint32_t>(job.events.buffer.size);

    z_stream zs{};
    if (deflateInit(&zs, Z_BEST_COMPRESSION) != Z_OK) { return false; }

    bool ok = true;
    compressedOut.clear();
    compressedOut.reserve(static_cast<std::size_t>(
        deflateBound(&zs, static_cast<uLong>(job.events.buffer.size))));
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

    job.events.buffer.ForEachSlice([&](const std::uint8_t* ptr, std::size_t len) {
        pump(ptr, len, Z_NO_FLUSH);
    });
    pump(nullptr, 0, Z_FINISH);
    deflateEnd(&zs);
    return ok && compressedOut.size() <= kMaxU32;
}
} // namespace

AsyncFileWriter::AsyncFileWriter(std::size_t maxQueuedJobs, std::function<void()> onJobStart)
    : onJobStart_(std::move(onJobStart))
    , ring_(std::max<std::size_t>(1u, maxQueuedJobs))
{
}

AsyncFileWriter::~AsyncFileWriter() noexcept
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
    // Note: if Enqueue rejects a job, its DetachedStream is freed on the caller
    // thread when `job` unwinds (rare error path only).
    if (job.targetPath.empty())
    {
        Warn("Replay: cannot queue match with empty output path");
        return false;
    }
    if (job.events.buffer.failed || job.events.buffer.size == 0)
    {
        Warn(job.events.buffer.failed ? "Replay: refusing to write failed event stream"
                                      : "Replay: refusing to write empty event stream",
             job.targetPath);
        return false;
    }
    if (!job.events.hasMatchEnd)
    {
        Warn("Replay: refusing to write incomplete event stream without MatchEnd", job.targetPath);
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
        if (this->ringCount_ >= this->ring_.size())
        {
            const std::size_t cap = this->ring_.size();
            lock.unlock();
            Warn("Replay: write queue full (" + std::to_string(cap) + " pending), dropping match",
                 job.targetPath);
            return false;
        }
        const std::size_t tail = (this->ringHead_ + this->ringCount_) % this->ring_.size();
        this->ring_[tail] = std::move(job);
        ++this->ringCount_;
        this->workCv_.notify_one();
        return true;
    }
    catch (...)
    {
        Warn("Replay: failed to queue match for background write", job.targetPath);
        return false;
    }
}

void AsyncFileWriter::Shutdown(std::chrono::milliseconds timeout) noexcept
{
    try
    {
        // Serialize shutdown callers under joinMutex_ so concurrent Shutdown()
        // calls all wait until the drain and worker join have completed.
        std::lock_guard<std::mutex> joinLock(this->joinMutex_);
        std::thread toJoin;
        std::size_t unwritten = 0;
        bool hadInFlight = false;
        {
            std::unique_lock<std::mutex> lock(this->mutex_);
            this->stopping_ = true;
            this->workCv_.notify_all();
            const bool drained = this->doneCv_.wait_for(lock, timeout, [this]() {
                return this->ringCount_ == 0 && !this->writing_;
            });
            if (!drained)
            {
                unwritten = this->ringCount_;
                hadInFlight = this->writing_;
                for (std::size_t i = 0; i < this->ringCount_; ++i)
                {
                    this->ring_[(this->ringHead_ + i) % this->ring_.size()] = WriteJob{};
                }
                this->ringHead_ = 0;
                this->ringCount_ = 0;
                this->abandonQueued_ = true;
                this->workCv_.notify_all();
            }
            toJoin = std::move(this->worker_);
        }
        if (unwritten > 0 && hadInFlight)
        {
            Warn("Replay: shutdown timed out, dropped " + std::to_string(unwritten) +
                 " queued match(es) (waiting for in-flight write to finish)");
        }
        else if (unwritten > 0)
        {
            Warn("Replay: shutdown timed out, dropped " + std::to_string(unwritten) +
                 " queued match(es)");
        }
        else if (hadInFlight)
        {
            Warn("Replay: shutdown timed out waiting for in-flight write to finish");
        }
        if (toJoin.joinable())
        {
            toJoin.join();
        }
    }
    catch (...)
    {
        Warn("Replay: unexpected error during writer shutdown");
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
                return this->stopping_ || this->ringCount_ > 0;
            });
            if (this->abandonQueued_ || this->ringCount_ == 0)
            {
                if (this->stopping_) { return; }
                continue;
            }
            job = std::move(this->ring_[this->ringHead_]);
            this->ring_[this->ringHead_] = WriteJob{};
            this->ringHead_ = (this->ringHead_ + 1u) % this->ring_.size();
            --this->ringCount_;
            this->writing_ = true;
        }

        try
        {
            if (this->onJobStart_)
            {
                this->onJobStart_();
            }
            WriteJobToDisk(job);
        }
        catch (...)
        {
            Warn("Replay: unexpected error writing replay", job.targetPath);
        }

        {
            std::lock_guard<std::mutex> lock(this->mutex_);
            this->writing_ = false;
            if (this->ringCount_ == 0 || this->abandonQueued_)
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
        job.targetPath.stem(),
        job.targetPath.extension(),
        headerBytes,
        compressed);
    if (!res.path.has_value())
    {
        Warn("Replay: failed writing replay (" + res.error + ")", job.targetPath);
        return false;
    }
    if (!res.warning.empty())
    {
        Warn("Replay: replay published with warning (" + res.warning + ")", *res.path);
    }
    return true;
}
} // namespace rmgk::replay
