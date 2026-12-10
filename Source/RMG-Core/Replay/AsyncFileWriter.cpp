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

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <string>

namespace rmgk::replay
{
namespace
{
void Warn(const std::string& message) noexcept
{
    try
    {
        CoreAddCallbackMessage(CoreDebugMessageType::Warning, message);
    }
    catch (...)
    {
    }
}

std::optional<std::filesystem::path> ResolveCollisionFreePath(const std::filesystem::path& preferred)
{
    std::error_code ec;
    if (!std::filesystem::exists(preferred, ec))
    {
        return ec ? std::nullopt : std::optional<std::filesystem::path>(preferred);
    }

    const std::filesystem::path dir = preferred.parent_path();
    const std::string stem = preferred.stem().string();
    const std::string ext = preferred.extension().string();
    for (int suffix = 2; suffix < 10000; ++suffix)
    {
        const std::filesystem::path candidate = dir / (stem + "-" + std::to_string(suffix) + ext);
        ec.clear();
        if (!std::filesystem::exists(candidate, ec))
        {
            return ec ? std::nullopt : std::optional<std::filesystem::path>(candidate);
        }
    }
    return std::nullopt;
}

// Streaming zlib deflate (Z_BEST_COMPRESSION) over slabs and off-thread
// SaveData chunks without flattening the event stream into a second multi-MB buffer.
bool CompressJobStream(const WriteJob& job, std::vector<std::uint8_t>& compressedOut,
                       std::uint32_t& uncompressedSizeOut)
{
    if (!job.deferredSaves.empty() && job.deferredSavesOffset > job.events.size)
    {
        return false;
    }
    EventBuffer::DetachedBuffer saveBuf;
    if (!job.deferredSaves.empty())
    {
        RmgrWriter saveWriter;
        for (const RawSaveKind& save : job.deferredSaves)
        {
            if (!saveWriter.WriteSaveData(save, job.deferredSavesFrame))
            {
                return false;
            }
        }
        saveBuf = saveWriter.Detach();
    }

    constexpr std::size_t kMaxU32 = std::numeric_limits<std::uint32_t>::max();
    if (job.events.size > kMaxU32 || saveBuf.size > kMaxU32 - job.events.size)
    {
        return false;
    }
    uncompressedSizeOut = static_cast<std::uint32_t>(job.events.size + saveBuf.size);

    z_stream zs{};
    if (deflateInit(&zs, Z_BEST_COMPRESSION) != Z_OK)
    {
        return false;
    }

    bool ok = true;
    compressedOut.clear();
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

    const std::size_t insertOff = std::min(job.deferredSavesOffset, job.events.size);
    job.events.ForEachSlice(0, insertOff, [&](const std::uint8_t* ptr, std::size_t len) {
        pump(ptr, len, Z_NO_FLUSH);
    });
    saveBuf.ForEachSlice(0, saveBuf.size, [&](const std::uint8_t* ptr, std::size_t len) {
        pump(ptr, len, Z_NO_FLUSH);
    });
    job.events.ForEachSlice(insertOff, job.events.size, [&](const std::uint8_t* ptr, std::size_t len) {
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

bool AsyncFileWriter::Enqueue(WriteJob job) noexcept
{
    if (job.targetPath.empty())
    {
        Warn("Replay: cannot queue match with empty output path");
        return false;
    }
    try
    {
        std::unique_lock<std::mutex> lock(this->mutex_);
        if (this->stopping_) { return false; }
        if (this->queue_.size() >= this->maxQueuedJobs_)
        {
            const std::size_t cap = this->maxQueuedJobs_;
            lock.unlock();
            Warn("Replay: write queue full (" + std::to_string(cap) + " pending), dropping match");
            return false;
        }
        if (!this->worker_.joinable())
        {
            this->worker_ = std::thread(&AsyncFileWriter::WorkerLoop, this);
        }
        this->queue_.push_back(std::move(job));
        this->workCv_.notify_one();
        return true;
    }
    catch (...)
    {
        Warn("Replay: failed to queue match for background write");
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

void AsyncFileWriter::Shutdown()
{
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(this->mutex_);
        this->stopping_ = true;
        this->workCv_.notify_all();
        toJoin = std::move(this->worker_);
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
            if (this->queue_.empty())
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
            Warn("Replay: unexpected error writing " + job.targetPath.string());
        }

        {
            std::lock_guard<std::mutex> lock(this->mutex_);
            this->writing_ = false;
            if (this->queue_.empty())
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
        Warn("Replay: failed to compress " + job.targetPath.string());
        return false;
    }

    const std::filesystem::path parent = job.targetPath.parent_path();
    if (!parent.empty())
    {
        std::error_code dirEc;
        std::filesystem::create_directories(parent, dirEc);
        if (dirEc)
        {
            Warn("Replay: failed to create directory for " + job.targetPath.string());
            return false;
        }
    }

    const auto finalPath = ResolveCollisionFreePath(job.targetPath);
    if (!finalPath.has_value())
    {
        Warn("Replay: no collision-free filename available for " + job.targetPath.string());
        return false;
    }
    std::filesystem::path tempPath = *finalPath;
    tempPath += ".tmp";

    const auto headerBytes = SerializeHeader(
        job.header, uncompressedLen, static_cast<std::uint32_t>(compressed.size()));
    {
        std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open())
        {
            Warn("Replay: failed to open " + tempPath.string());
            return false;
        }
        out.write(reinterpret_cast<const char*>(headerBytes.data()),
                  static_cast<std::streamsize>(headerBytes.size()));
        if (!compressed.empty())
        {
            out.write(reinterpret_cast<const char*>(compressed.data()),
                      static_cast<std::streamsize>(compressed.size()));
        }
        out.flush();
        if (!out.good())
        {
            out.close();
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
            Warn("Replay: failed writing " + finalPath->string());
            return false;
        }
    }

    std::error_code renameEc;
    std::filesystem::rename(tempPath, *finalPath, renameEc);
    if (renameEc)
    {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        Warn("Replay: failed finalizing " + finalPath->string());
        return false;
    }
    return true;
}
} // namespace rmgk::replay
