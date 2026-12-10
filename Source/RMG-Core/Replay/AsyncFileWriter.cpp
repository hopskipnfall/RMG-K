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
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace rmgk::replay
{
namespace
{
std::atomic<std::uint64_t> g_TempCounter{0};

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

struct TempFileGuard
{
    std::filesystem::path path;
    bool active = true;

    ~TempFileGuard()
    {
        if (this->active && !this->path.empty())
        {
            std::error_code ec;
            std::filesystem::remove(this->path, ec);
        }
    }
    void Dismiss() noexcept { this->active = false; }
};

std::filesystem::path MakeUniqueTempPath(const std::filesystem::path& preferred)
{
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(_getpid());
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    const std::uint64_t seq = g_TempCounter.fetch_add(1u, std::memory_order_relaxed);
    return preferred.parent_path() /
           (preferred.stem().string() + "." + std::to_string(pid) + "-" + std::to_string(seq) + ".tmp");
}

std::filesystem::path CandidatePath(const std::filesystem::path& preferred, int suffix)
{
    if (suffix <= 1) { return preferred; }
    return preferred.parent_path() /
           (preferred.stem().string() + "-" + std::to_string(suffix) + preferred.extension().string());
}

// Writes header + compressed payload exclusively to tempPath, fsyncs/flushes, and checks close.
bool WriteAndSyncTempFile(const std::filesystem::path& tempPath,
                          const std::array<std::uint8_t, kHeaderSize>& header,
                          const std::vector<std::uint8_t>& compressed)
{
#ifdef _WIN32
    HANDLE handle = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) { return false; }

    auto writeAll = [&](const std::uint8_t* ptr, std::size_t len) -> bool {
        while (len > 0)
        {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(len, std::numeric_limits<DWORD>::max()));
            DWORD written = 0;
            if (!WriteFile(handle, ptr, chunk, &written, nullptr) || written == 0) { return false; }
            ptr += written;
            len -= written;
        }
        return true;
    };

    const bool ok = writeAll(header.data(), header.size()) &&
                    writeAll(compressed.data(), compressed.size()) &&
                    FlushFileBuffers(handle) != 0;
    const bool closed = CloseHandle(handle) != 0;
    return ok && closed;
#else
    const int fd = ::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) { return false; }

    auto writeAll = [&](const std::uint8_t* ptr, std::size_t len) -> bool {
        while (len > 0)
        {
            const ssize_t n = ::write(fd, ptr, len);
            if (n < 0)
            {
                if (errno == EINTR) { continue; }
                return false;
            }
            if (n == 0) { return false; }
            ptr += static_cast<std::size_t>(n);
            len -= static_cast<std::size_t>(n);
        }
        return true;
    };

    bool ok = writeAll(header.data(), header.size()) &&
              writeAll(compressed.data(), compressed.size());
    if (ok && ::fsync(fd) != 0 && errno != EINVAL && errno != EROFS)
    {
        ok = false;
    }
    const bool closed = (::close(fd) == 0);
    return ok && closed;
#endif
}

// Publishes tempPath at a collision-free suffix without ever overwriting an existing file.
bool FinalizeWithoutOverwrite(const std::filesystem::path& tempPath,
                              const std::filesystem::path& preferred,
                              TempFileGuard& guard)
{
    for (int suffix = 1; suffix < 10000; ++suffix)
    {
        const std::filesystem::path dst = CandidatePath(preferred, suffix);
#ifdef _WIN32
        if (MoveFileExW(tempPath.c_str(), dst.c_str(), 0) != 0)
        {
            guard.Dismiss();
            return true;
        }
        const DWORD err = GetLastError();
        if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) { continue; }
        return false;
#else
        if (::link(tempPath.c_str(), dst.c_str()) == 0)
        {
            (void)::unlink(tempPath.c_str());
            guard.Dismiss();
            const std::filesystem::path dir = dst.parent_path().empty()
                ? std::filesystem::path(".")
                : dst.parent_path();
            const int dirFd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
            if (dirFd >= 0)
            {
                (void)::fsync(dirFd);
                (void)::close(dirFd);
            }
            return true;
        }
        if (errno == EEXIST) { continue; }
        return false;
#endif
    }
    return false;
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

    const std::filesystem::path parent = job.targetPath.parent_path();
    if (!parent.empty())
    {
        std::error_code dirEc;
        std::filesystem::create_directories(parent, dirEc);
        if (dirEc)
        {
            Warn("Replay: failed to create directory for replay", job.targetPath);
            return false;
        }
    }

    TempFileGuard guard{MakeUniqueTempPath(job.targetPath), true};
    const auto headerBytes = SerializeHeader(
        job.header, uncompressedLen, static_cast<std::uint32_t>(compressed.size()));
    if (!WriteAndSyncTempFile(guard.path, headerBytes, compressed))
    {
        Warn("Replay: failed writing temporary replay file", job.targetPath);
        return false;
    }
    if (!FinalizeWithoutOverwrite(guard.path, job.targetPath, guard))
    {
        Warn("Replay: failed finalizing replay file", job.targetPath);
        return false;
    }
    return true;
}
} // namespace rmgk::replay
