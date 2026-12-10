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
#include <chrono>
#include <limits>
#include <string>
#include <system_error>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1u << 0)
#endif
#endif
#endif

namespace rmgk::replay
{
namespace
{
constexpr int kMaxTempCreateAttempts = 128;
constexpr int kMaxSuffixAttempts = 10000;
#ifdef _WIN32
constexpr int kMaxWinRenameRetries = 5;
constexpr std::chrono::milliseconds kWinRenameRetryDelay{10};
#endif

std::atomic<std::uint64_t> g_TempCounter{0};

std::string OsErrorMessage(int code)
{
    return std::system_category().message(code);
}

void AppendWarning(std::string& warningOut, const std::string& msg)
{
    if (!warningOut.empty()) { warningOut += "; "; }
    warningOut += msg;
}

// Removes a temp file we created on any early failure path. Armed only after
// O_EXCL/CREATE_NEW creation succeeds so a colliding pre-existing file is never deleted.
struct TempFileGuard
{
    std::filesystem::path path;
    bool active = false;

    ~TempFileGuard()
    {
        if (this->active && !this->path.empty())
        {
            std::error_code ec;
            std::filesystem::remove(this->path, ec);
        }
    }

    void Arm(std::filesystem::path createdPath)
    {
        this->path = std::move(createdPath);
        this->active = true;
    }

    void Dismiss() noexcept { this->active = false; }
};

std::filesystem::path MakeUniqueTempPath(
    const std::filesystem::path& dir, const std::filesystem::path& stem)
{
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(_getpid());
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    const std::uint64_t seq = g_TempCounter.fetch_add(1u, std::memory_order_relaxed);
    std::filesystem::path name = stem;
    name += ".";
    name += std::to_string(pid);
    name += "-";
    name += std::to_string(seq);
    name += ".tmp";
    return dir.empty() ? name : (dir / name);
}

std::filesystem::path CandidatePath(const std::filesystem::path& dir,
                                    const std::filesystem::path& stem,
                                    const std::filesystem::path& ext,
                                    int suffix)
{
    std::filesystem::path name = stem;
    if (suffix > 1)
    {
        name += "-";
        name += std::to_string(suffix);
    }
    name += ext;
    return dir.empty() ? name : (dir / name);
}

#ifndef _WIN32
bool IsSyncIgnorable(int err) noexcept
{
    return err == EINVAL || err == ENOTSUP || err == EOPNOTSUPP || err == EROFS;
}

bool IsLinkUnsupported(int err) noexcept
{
    return err == EPERM || err == ENOTSUP || err == EOPNOTSUPP || err == ENOSYS;
}

bool IsNoReplaceUnsupported(int err) noexcept
{
    return err == EPERM || err == ENOTSUP || err == EOPNOTSUPP || err == ENOSYS || err == EINVAL;
}

int SyncFd(int fd) noexcept
{
#ifdef __APPLE__
    if (::fcntl(fd, F_FULLFSYNC) == 0) { return 0; }
    if (errno != ENOTSUP && errno != EINVAL) { return errno; }
#endif
    return (::fsync(fd) == 0) ? 0 : errno;
}

int RenameNoReplace(const std::filesystem::path& src, const std::filesystem::path& dst) noexcept
{
#if defined(__linux__) && defined(SYS_renameat2)
    if (::syscall(SYS_renameat2, AT_FDCWD, src.c_str(), AT_FDCWD, dst.c_str(),
                  static_cast<unsigned int>(RENAME_NOREPLACE)) == 0)
    {
        return 0;
    }
    return errno;
#elif defined(__APPLE__)
    if (::renamex_np(src.c_str(), dst.c_str(), RENAME_EXCL) == 0) { return 0; }
    return errno;
#else
    (void)src;
    (void)dst;
    return ENOSYS;
#endif
}

void SyncParentDirectory(const std::filesystem::path& dir, std::string& warningOut)
{
    const std::filesystem::path syncDir = dir.empty() ? std::filesystem::path(".") : dir;
    const int dirFd = ::open(syncDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0)
    {
        const int err = errno;
        if (!IsSyncIgnorable(err))
        {
            AppendWarning(warningOut, "failed opening directory for sync: " + OsErrorMessage(err));
        }
        return;
    }
    const int syncErr = SyncFd(dirFd);
    if (syncErr != 0 && !IsSyncIgnorable(syncErr))
    {
        AppendWarning(warningOut, "failed syncing directory: " + OsErrorMessage(syncErr));
    }
    (void)::close(dirFd);
}
#endif

bool CreateAndWriteTempFile(const std::filesystem::path& dir,
                            const std::filesystem::path& stem,
                            std::span<const std::uint8_t> head,
                            std::span<const std::uint8_t> body,
                            TempFileGuard& guard,
                            std::string& errorOut)
{
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
    DWORD lastCreateErr = ERROR_SUCCESS;
    for (int attempt = 0; attempt < kMaxTempCreateAttempts; ++attempt)
    {
        std::filesystem::path candidate = MakeUniqueTempPath(dir, stem);
        handle = CreateFileW(candidate.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE)
        {
            guard.Arm(std::move(candidate));
            break;
        }
        lastCreateErr = GetLastError();
        if (lastCreateErr == ERROR_FILE_EXISTS || lastCreateErr == ERROR_ALREADY_EXISTS)
        {
            continue;
        }
        errorOut = "failed creating temporary file: " + OsErrorMessage(static_cast<int>(lastCreateErr));
        return false;
    }
    if (handle == INVALID_HANDLE_VALUE)
    {
        errorOut = "failed creating unique temporary file after retries: " +
                   OsErrorMessage(static_cast<int>(lastCreateErr));
        return false;
    }

    DWORD ioErr = ERROR_SUCCESS;
    auto writeAll = [&](std::span<const std::uint8_t> buf) -> bool {
        const std::uint8_t* ptr = buf.data();
        std::size_t len = buf.size();
        while (len > 0)
        {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(len, std::numeric_limits<DWORD>::max()));
            DWORD written = 0;
            if (!WriteFile(handle, ptr, chunk, &written, nullptr) || written == 0)
            {
                ioErr = GetLastError();
                return false;
            }
            ptr += written;
            len -= written;
        }
        return true;
    };

    bool ok = writeAll(head) && writeAll(body);
    if (ok && FlushFileBuffers(handle) == 0)
    {
        ioErr = GetLastError();
        ok = false;
    }
    if (CloseHandle(handle) == 0)
    {
        if (ok) { ioErr = GetLastError(); }
        ok = false;
    }
    if (!ok)
    {
        errorOut = "failed writing temporary file: " + OsErrorMessage(static_cast<int>(ioErr));
    }
    return ok;
#else
    int fd = -1;
    int lastCreateErr = 0;
    for (int attempt = 0; attempt < kMaxTempCreateAttempts; ++attempt)
    {
        std::filesystem::path candidate = MakeUniqueTempPath(dir, stem);
        fd = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd >= 0)
        {
            guard.Arm(std::move(candidate));
            break;
        }
        lastCreateErr = errno;
        if (lastCreateErr == EEXIST) { continue; }
        errorOut = "failed creating temporary file: " + OsErrorMessage(lastCreateErr);
        return false;
    }
    if (fd < 0)
    {
        errorOut = "failed creating unique temporary file after retries: " + OsErrorMessage(lastCreateErr);
        return false;
    }

    int ioErr = 0;
    auto writeAll = [&](std::span<const std::uint8_t> buf) -> bool {
        const std::uint8_t* ptr = buf.data();
        std::size_t len = buf.size();
        while (len > 0)
        {
            const ssize_t n = ::write(fd, ptr, len);
            if (n < 0)
            {
                if (errno == EINTR) { continue; }
                ioErr = errno;
                return false;
            }
            if (n == 0)
            {
                ioErr = EIO;
                return false;
            }
            ptr += static_cast<std::size_t>(n);
            len -= static_cast<std::size_t>(n);
        }
        return true;
    };

    bool ok = writeAll(head) && writeAll(body);
    if (ok)
    {
        const int syncErr = SyncFd(fd);
        if (syncErr != 0 && !IsSyncIgnorable(syncErr))
        {
            ioErr = syncErr;
            ok = false;
        }
    }
    if (::close(fd) != 0)
    {
        if (ok) { ioErr = errno; }
        ok = false;
    }
    if (!ok)
    {
        errorOut = "failed writing temporary file: " + OsErrorMessage(ioErr);
    }
    return ok;
#endif
}

std::optional<std::filesystem::path> FinalizeWithoutOverwrite(
    const std::filesystem::path& tempPath,
    const std::filesystem::path& dir,
    const std::filesystem::path& stem,
    const std::filesystem::path& ext,
    TempFileGuard& guard,
    std::string& errorOut,
    std::string& warningOut)
{
    for (int suffix = 1; suffix < kMaxSuffixAttempts; ++suffix)
    {
        const std::filesystem::path dst = CandidatePath(dir, stem, ext, suffix);
#ifdef _WIN32
        bool collision = false;
        for (int retry = 0; retry < kMaxWinRenameRetries; ++retry)
        {
            if (MoveFileExW(tempPath.c_str(), dst.c_str(), MOVEFILE_WRITE_THROUGH) != 0)
            {
                guard.Dismiss();
                return dst;
            }
            const DWORD err = GetLastError();
            if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS)
            {
                collision = true;
                break;
            }
            if ((err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED) &&
                retry + 1 < kMaxWinRenameRetries)
            {
                std::this_thread::sleep_for(kWinRenameRetryDelay);
                continue;
            }
            errorOut = "failed publishing file: " + OsErrorMessage(static_cast<int>(err));
            return std::nullopt;
        }
        if (collision) { continue; }
        return std::nullopt;
#else
        if (::link(tempPath.c_str(), dst.c_str()) == 0)
        {
            if (::unlink(tempPath.c_str()) != 0)
            {
                AppendWarning(warningOut,
                              "failed removing temporary file after publish: " + OsErrorMessage(errno));
            }
            guard.Dismiss();
            SyncParentDirectory(dir, warningOut);
            return dst;
        }
        const int linkErr = errno;
        if (linkErr == EEXIST) { continue; }
        if (!IsLinkUnsupported(linkErr))
        {
            errorOut = "failed linking published file: " + OsErrorMessage(linkErr);
            return std::nullopt;
        }

        // Hard links are unsupported on vfat/exFAT/SMB; fall back to atomic no-overwrite rename.
        const int renameErr = RenameNoReplace(tempPath, dst);
        if (renameErr == 0)
        {
            guard.Dismiss();
            SyncParentDirectory(dir, warningOut);
            return dst;
        }
        if (renameErr == EEXIST) { continue; }
        if (IsNoReplaceUnsupported(renameErr))
        {
            errorOut = "filesystem does not support no-overwrite publish: " + OsErrorMessage(renameErr);
        }
        else
        {
            errorOut = "failed publishing file via rename fallback: " + OsErrorMessage(renameErr);
        }
        return std::nullopt;
#endif
    }
    errorOut = "exhausted filename collision suffixes";
    return std::nullopt;
}
} // namespace

PublishResult PublishFile(
    const std::filesystem::path& dir,
    const std::filesystem::path& stem,
    const std::filesystem::path& ext,
    std::span<const std::uint8_t> head,
    std::span<const std::uint8_t> body)
{
    if (stem.empty())
    {
        return {std::nullopt, "empty filename stem", {}};
    }
    if (!dir.empty())
    {
        std::error_code dirEc;
        std::filesystem::create_directories(dir, dirEc);
        if (dirEc)
        {
            return {std::nullopt, "failed to create directory: " + dirEc.message(), {}};
        }
    }

    TempFileGuard guard;
    std::string error;
    if (!CreateAndWriteTempFile(dir, stem, head, body, guard, error))
    {
        return {std::nullopt, std::move(error), {}};
    }
    std::string warning;
    auto published = FinalizeWithoutOverwrite(guard.path, dir, stem, ext, guard, error, warning);
    if (!published.has_value())
    {
        return {std::nullopt, std::move(error), std::move(warning)};
    }
    return {std::move(published), {}, std::move(warning)};
}
} // namespace rmgk::replay
