// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "common/durable_file.h"

namespace Vulkan::DriverPipelineCacheIO {
namespace Detail {
struct FileOperations {
    static std::FILE* OpenExclusive(const std::filesystem::path& path) {
        return Common::DurableFile::OpenExclusive(path, Common::DurableFile::PrivateFile);
    }
    static void Write(std::FILE* file, std::span<const char> bytes) {
        Common::DurableFile::Write(file, bytes.data(), bytes.size());
    }
    static void Commit(std::FILE* file) {
        Common::DurableFile::Commit(file);
    }
    // fclose disassociates the stream even when flushing/closing reports failure.
    static void Close(std::FILE* file) {
        Common::DurableFile::Close(file);
    }
    static void Replace(const std::filesystem::path& temporary,
                        const std::filesystem::path& filename) {
        Common::DurableFile::Replace(temporary, filename);
    }
};
} // namespace Detail

// A writer owns its exclusively created temporary sibling. Concurrent instances
// cannot truncate one another's staging file; a failed save never removes the cache.
// Operations also lets the regression tests inject I/O failures into the real path.
template <class Operations = Detail::FileOperations>
void SaveAtomically(const std::filesystem::path& filename, std::span<const char> magic,
                    std::uint32_t version, std::span<const char> payload,
                    const Operations& operations = {}) {
    if (payload.size() > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()))
        throw std::length_error("Vulkan driver cache exceeds stream size limit");

    Common::DurableFile::RemoveStaleStaging(filename);
    std::filesystem::path temporary;
    std::FILE* file{};
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        temporary = Common::DurableFile::StagingName(filename);
        file = operations.OpenExclusive(temporary);
        if (file) break;
        if (errno != EEXIST) Common::DurableFile::ThrowErrno("Create temporary Vulkan driver cache");
    }
    if (!file) Common::DurableFile::ThrowErrno("Create unique temporary Vulkan driver cache");

    try {
        operations.Write(file, magic);
        operations.Write(file, {reinterpret_cast<const char*>(&version), sizeof(version)});
        operations.Write(file, payload);
        operations.Commit(file);
        operations.Close(std::exchange(file, nullptr));
        operations.Replace(temporary, filename);
    } catch (...) {
        if (file) std::fclose(file);
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw;
    }
}

enum class LoadStatus { Loaded, Unavailable, Truncated, InvalidHeader, ReadFailure, TooLarge };
struct LoadResult {
    LoadStatus status;
    std::vector<char> payload;
};

namespace Detail {
// Stream state is checked explicitly: malformed/short files are ordinary cache
// misses, without relying on an implementation-specific ios_base::failure type.
template <class ReadBytes>
LoadResult ReadContents(ReadBytes read, std::streamoff size, std::span<const char> magic,
                        std::uint32_t expected_version) {
    if (size < 0) return {LoadStatus::ReadFailure, {}};
    const std::uintmax_t header_size = magic.size() + sizeof(expected_version);
    const std::uintmax_t total_size = static_cast<std::uintmax_t>(size);
    if (total_size < header_size) return {LoadStatus::Truncated, {}};
    const std::uintmax_t payload_size = total_size - header_size;
    if (payload_size > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max()) ||
        payload_size > std::vector<char>{}.max_size())
        return {LoadStatus::TooLarge, {}};

    std::vector<char> actual_magic(magic.size());
    std::uint32_t version{};
    if (!read(actual_magic.data(), actual_magic.size()) ||
        !read(reinterpret_cast<char*>(&version), sizeof(version)))
        return {LoadStatus::ReadFailure, {}};
    if (!std::equal(actual_magic.begin(), actual_magic.end(), magic.begin()) ||
        version != expected_version)
        return {LoadStatus::InvalidHeader, {}};

    std::vector<char> payload(static_cast<std::size_t>(payload_size));
    if (!payload.empty() && !read(payload.data(), payload.size()))
        return {LoadStatus::ReadFailure, {}};
    return {LoadStatus::Loaded, std::move(payload)};
}
inline LoadResult Read(std::istream& file, std::streamoff size, std::span<const char> magic,
                       std::uint32_t expected_version) {
    return ReadContents([&](char* data, size_t count) {
        return static_cast<bool>(file.read(data, static_cast<std::streamsize>(count)));
    }, size, magic, expected_version);
}
} // namespace Detail

inline LoadResult Load(const std::filesystem::path& filename, std::span<const char> magic,
                       std::uint32_t expected_version) {
#ifdef _WIN32
    // A replacement may open the old file for deletion while a reader is opening it.
    // Share delete access so the reader can finish reading its original file handle.
    // The replacement itself makes the name fail to open for a moment: try again before
    // treating a cache another instance is saving as missing.
    constexpr int MaxAttempts = 20;
    HANDLE raw = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < MaxAttempts; ++attempt) {
        raw = CreateFileW(filename.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
                          FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (raw != INVALID_HANDLE_VALUE) break;
        const DWORD error = GetLastError();
        if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION) break;
        Sleep(1);
    }
    if (raw == INVALID_HANDLE_VALUE) return {LoadStatus::Unavailable, {}};
    std::unique_ptr<void, decltype(&CloseHandle)> file{raw, CloseHandle};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size)) return {LoadStatus::ReadFailure, {}};
    return Detail::ReadContents([&](char* data, size_t count) {
        while (count != 0) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(count, 1u << 30));
            DWORD received{};
            if (!ReadFile(file.get(), data, chunk, &received, nullptr) || received == 0) return false;
            data += received;
            count -= received;
        }
        return true;
    }, size.QuadPart, magic, expected_version);
#else
    std::ifstream file(filename, std::ios::binary | std::ios::ate);
    if (!file.is_open()) return {LoadStatus::Unavailable, {}};
    const std::streampos end = file.tellg();
    if (end == std::streampos{-1}) return {LoadStatus::ReadFailure, {}};
    if (!file.seekg(0, std::ios::beg)) return {LoadStatus::ReadFailure, {}};
    return Detail::Read(file, static_cast<std::streamoff>(end), magic, expected_version);
#endif
}

inline const char* StatusName(LoadStatus status) {
    switch (status) {
    case LoadStatus::Loaded: return "wrapper-valid";
    case LoadStatus::Unavailable: return "missing-or-unreadable";
    case LoadStatus::Truncated: return "truncated-wrapper";
    case LoadStatus::InvalidHeader: return "invalid-wrapper";
    case LoadStatus::ReadFailure: return "read-failure";
    case LoadStatus::TooLarge: return "size-out-of-range";
    }
    return "unknown";
}
} // namespace Vulkan::DriverPipelineCacheIO
