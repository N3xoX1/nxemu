// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

// Replaces a file so that a crash leaves the whole old content or the whole new one:
// CreateStaging, Write, Commit, Close, then Replace. After a failure the caller closes and
// removes its staging file; the target is only ever touched by Replace.
namespace Common::DurableFile
{
[[noreturn]] inline void ThrowErrno(const char * operation)
{
    throw std::system_error(errno ? errno : EIO, std::generic_category(), operation);
}

// Keeps out the other processes, and the other holders in this one, that lock the same file. The
// system releases it when its process ends. The file stays: removing it would let two holders in.
class FileLock
{
public:
    enum class Mode
    {
        Wait,
        Try,
    };

    FileLock(const std::filesystem::path & path, Mode mode)
    {
#ifdef _WIN32
        m_file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (m_file == INVALID_HANDLE_VALUE)
        {
            return;
        }
        OVERLAPPED start{};
        const DWORD flags = LOCKFILE_EXCLUSIVE_LOCK | (mode == Mode::Try ? LOCKFILE_FAIL_IMMEDIATELY : 0);
        m_owned = LockFileEx(m_file, flags, 0, 1, 0, &start) != FALSE;
        m_busy = !m_owned && GetLastError() == ERROR_LOCK_VIOLATION;
#else
        m_file = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        if (m_file < 0)
        {
            return;
        }
        int result{};
        do
        {
            result = ::flock(m_file, LOCK_EX | (mode == Mode::Try ? LOCK_NB : 0));
        } while (result != 0 && errno == EINTR);
        m_owned = result == 0;
        m_busy = !m_owned && errno == EWOULDBLOCK;
#endif
    }

    ~FileLock()
    {
#ifdef _WIN32
        if (m_file != INVALID_HANDLE_VALUE)
        {
            if (m_owned)
            {
                // Closing releases it too, but not always at once.
                OVERLAPPED start{};
                UnlockFileEx(m_file, 0, 1, 0, &start);
            }
            CloseHandle(m_file);
        }
#else
        if (m_file >= 0)
        {
            ::close(m_file);
        }
#endif
    }

    FileLock(const FileLock &) = delete;
    FileLock & operator=(const FileLock &) = delete;

    // Someone else holds it. Not set when the file system has no locks or the file cannot be opened.
    bool Busy() const
    {
        return m_busy;
    }

private:
#ifdef _WIN32
    HANDLE m_file = INVALID_HANDLE_VALUE;
#else
    int m_file = -1;
#endif
    bool m_owned = false;
    bool m_busy = false;
};

// Null when it cannot be created, with the reason in errno. The replaced file takes these
// permissions, less the umask; Windows gives it those of the directory.
constexpr unsigned SharedFile = 0666;
constexpr unsigned PrivateFile = 0600;
inline std::FILE * OpenExclusive(const std::filesystem::path & path, [[maybe_unused]] unsigned permissions = SharedFile)
{
#ifdef _WIN32
    const int fd = _wopen(path.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, static_cast<mode_t>(permissions));
#endif
    if (fd < 0)
    {
        return nullptr;
    }
#ifdef _WIN32
    std::FILE * const file = _fdopen(fd, "wb");
#else
    std::FILE * const file = ::fdopen(fd, "wb");
#endif
    if (!file)
    {
        const int error = errno;
#ifdef _WIN32
        _close(fd);
#else
        ::close(fd);
#endif
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        errno = error;
    }
    return file;
}

// A name no other writer uses: "<target>.tmp.<time>.<serial>", next to the target.
inline std::filesystem::path StagingName(const std::filesystem::path & target)
{
    static std::atomic<std::uint64_t> serial{};
    std::filesystem::path staging = target;
    staging += ".tmp." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "." +
               std::to_string(serial.fetch_add(1, std::memory_order_relaxed));
    return staging;
}

inline std::FILE * CreateStaging(const std::filesystem::path & target, std::filesystem::path & staging)
{
    for (unsigned attempt = 0; attempt < 64; ++attempt)
    {
        staging = StagingName(target);
        if (std::FILE * const file = OpenExclusive(staging))
        {
            return file;
        }
        if (errno != EEXIST)
        {
            break;
        }
    }
    ThrowErrno("Create temporary file");
}

inline void Write(std::FILE * file, const void * data, std::size_t size)
{
    if (size == 0)
    {
        return;
    }
    errno = 0;
    if (std::fwrite(data, 1, size, file) != size)
    {
        ThrowErrno("Write temporary file");
    }
}

inline void Commit(std::FILE * file)
{
    errno = 0;
    if (std::fflush(file) != 0)
    {
        ThrowErrno("Flush temporary file");
    }
#ifdef __APPLE__
    // fsync leaves the data in the cache of the drive there. Some file systems refuse this one.
    if (::fcntl(::fileno(file), F_FULLFSYNC) == 0)
    {
        return;
    }
#endif
    int result{};
    do
    {
#ifdef _WIN32
        result = _commit(_fileno(file));
#else
        result = ::fsync(::fileno(file));
#endif
    } while (result != 0 && errno == EINTR);
    if (result != 0)
    {
        ThrowErrno("Commit temporary file");
    }
}

// The stream is gone even when this throws.
inline void Close(std::FILE * file)
{
    errno = 0;
    if (std::fclose(file) != 0)
    {
        ThrowErrno("Close temporary file");
    }
}

inline void Replace(const std::filesystem::path & source, const std::filesystem::path & target)
{
#ifdef _WIN32
    if (!MoveFileExW(source.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        const std::error_code error{static_cast<int>(GetLastError()), std::system_category()};
        throw std::filesystem::filesystem_error("Replace file", source, target, error);
    }
#else
    std::filesystem::rename(source, target);
    // The rename itself is only on disk once the directory is. The file is already replaced, so a
    // file system that cannot sync a directory is not a failure.
    const std::filesystem::path parent = target.parent_path();
    const int directory = ::open(parent.empty() ? "." : parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory >= 0)
    {
        (void)::fsync(directory);
        ::close(directory);
    }
#endif
}

// Removes what writers killed before Replace left behind: "<target>.tmp" of older builds and
// "<target>.tmp.*". Another process may be writing one now, so recent files stay.
inline void RemoveStaleStaging(const std::filesystem::path & target,
                               std::chrono::minutes min_age = std::chrono::hours(1)) noexcept
{
    try
    {
        std::filesystem::path fixed_name = target.filename();
        fixed_name += ".tmp";
        std::filesystem::path prefix = fixed_name;
        prefix += ".";
        const std::filesystem::path parent = target.parent_path();
        const std::filesystem::file_time_type newest = std::filesystem::file_time_type::clock::now() - min_age;
        std::vector<std::filesystem::path> stale;
        for (const std::filesystem::directory_entry & entry : std::filesystem::directory_iterator(parent.empty() ? "." : parent))
        {
            const std::filesystem::path name = entry.path().filename();
            if (name != fixed_name && !name.native().starts_with(prefix.native()))
            {
                continue;
            }
            std::error_code error;
            if (entry.symlink_status(error).type() == std::filesystem::file_type::regular &&
                entry.last_write_time(error) < newest && !error)
            {
                stale.push_back(entry.path());
            }
        }
        for (const std::filesystem::path & path : stale)
        {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    }
    catch (...)
    {
        // Only disk space is at stake.
    }
}
} // namespace Common::DurableFile
