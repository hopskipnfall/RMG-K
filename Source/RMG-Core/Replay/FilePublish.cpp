/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "Replay/FilePublish.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <limits>
#include <string>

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

std::filesystem::path MakeUniqueTempPath(const std::filesystem::path& dir, std::string_view stem)
{
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(_getpid());
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    const std::uint64_t seq = g_TempCounter.fetch_add(1u, std::memory_order_relaxed);
    std::string name(stem);
    name += ".";
    name += std::to_string(pid);
    name += "-";
    name += std::to_string(seq);
    name += ".tmp";
    return dir.empty() ? std::filesystem::path(name) : (dir / name);
}

std::filesystem::path CandidatePath(const std::filesystem::path& dir,
                                    std::string_view stem,
                                    std::string_view ext,
                                    int suffix)
{
    std::string name(stem);
    if (suffix > 1)
    {
        name += "-";
        name += std::to_string(suffix);
    }
    name += ext;
    return dir.empty() ? std::filesystem::path(name) : (dir / name);
}

bool WriteAndSyncTempFile(const std::filesystem::path& tempPath,
                          std::span<const std::uint8_t> head,
                          std::span<const std::uint8_t> body)
{
#ifdef _WIN32
    HANDLE handle = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) { return false; }

    auto writeAll = [&](std::span<const std::uint8_t> buf) -> bool {
        const std::uint8_t* ptr = buf.data();
        std::size_t len = buf.size();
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

    const bool ok = writeAll(head) && writeAll(body) && FlushFileBuffers(handle) != 0;
    const bool closed = CloseHandle(handle) != 0;
    return ok && closed;
#else
    const int fd = ::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) { return false; }

    auto writeAll = [&](std::span<const std::uint8_t> buf) -> bool {
        const std::uint8_t* ptr = buf.data();
        std::size_t len = buf.size();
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

    bool ok = writeAll(head) && writeAll(body);
    if (ok && ::fsync(fd) != 0 && errno != EINVAL && errno != EROFS)
    {
        ok = false;
    }
    const bool closed = (::close(fd) == 0);
    return ok && closed;
#endif
}

std::optional<std::filesystem::path> FinalizeWithoutOverwrite(
    const std::filesystem::path& tempPath,
    const std::filesystem::path& dir,
    std::string_view stem,
    std::string_view ext,
    TempFileGuard& guard)
{
    for (int suffix = 1; suffix < 10000; ++suffix)
    {
        const std::filesystem::path dst = CandidatePath(dir, stem, ext, suffix);
#ifdef _WIN32
        if (MoveFileExW(tempPath.c_str(), dst.c_str(), 0) != 0)
        {
            guard.Dismiss();
            return dst;
        }
        const DWORD err = GetLastError();
        if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) { continue; }
        return std::nullopt;
#else
        if (::link(tempPath.c_str(), dst.c_str()) == 0)
        {
            (void)::unlink(tempPath.c_str());
            guard.Dismiss();
            const std::filesystem::path syncDir = dir.empty() ? std::filesystem::path(".") : dir;
            const int dirFd = ::open(syncDir.c_str(), O_RDONLY | O_DIRECTORY);
            if (dirFd >= 0)
            {
                (void)::fsync(dirFd);
                (void)::close(dirFd);
            }
            return dst;
        }
        if (errno == EEXIST) { continue; }
        return std::nullopt;
#endif
    }
    return std::nullopt;
}
} // namespace

PublishResult PublishFile(
    const std::filesystem::path& dir,
    std::string_view stem,
    std::string_view ext,
    std::span<const std::uint8_t> head,
    std::span<const std::uint8_t> body)
{
    if (stem.empty())
    {
        return {std::nullopt, "empty filename stem"};
    }
    if (!dir.empty())
    {
        std::error_code dirEc;
        std::filesystem::create_directories(dir, dirEc);
        if (dirEc)
        {
            return {std::nullopt, "failed to create directory"};
        }
    }

    TempFileGuard guard{MakeUniqueTempPath(dir, stem), true};
    if (!WriteAndSyncTempFile(guard.path, head, body))
    {
        return {std::nullopt, "failed writing temporary file"};
    }
    auto published = FinalizeWithoutOverwrite(guard.path, dir, stem, ext, guard);
    if (!published.has_value())
    {
        return {std::nullopt, "failed publishing file without overwrite"};
    }
    return {std::move(published), {}};
}
} // namespace rmgk::replay
