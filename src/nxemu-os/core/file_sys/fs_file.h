// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace FileSys {

struct ReadOption {
    uint32_t value;

    static const ReadOption None;
};

enum ReadOptionFlag : uint32_t {
    ReadOptionFlag_None = (0 << 0),
};

inline constexpr const ReadOption ReadOption::None = {ReadOptionFlag_None};

inline constexpr bool operator==(const ReadOption& lhs, const ReadOption& rhs) {
    return lhs.value == rhs.value;
}

inline constexpr bool operator!=(const ReadOption& lhs, const ReadOption& rhs) {
    return !(lhs == rhs);
}

static_assert(sizeof(ReadOption) == sizeof(uint32_t));

enum WriteOptionFlag : uint32_t {
    WriteOptionFlag_None = (0 << 0),
    WriteOptionFlag_Flush = (1 << 0),
};

struct WriteOption {
    uint32_t value;

    constexpr inline bool HasFlushFlag() const {
        return value & WriteOptionFlag_Flush;
    }

    static const WriteOption None;
    static const WriteOption Flush;
};

inline constexpr const WriteOption WriteOption::None = {WriteOptionFlag_None};
inline constexpr const WriteOption WriteOption::Flush = {WriteOptionFlag_Flush};

inline constexpr bool operator==(const WriteOption& lhs, const WriteOption& rhs) {
    return lhs.value == rhs.value;
}

inline constexpr bool operator!=(const WriteOption& lhs, const WriteOption& rhs) {
    return !(lhs == rhs);
}

static_assert(sizeof(WriteOption) == sizeof(uint32_t));

struct FileHandle {
    void* handle;
};

} // namespace FileSys
