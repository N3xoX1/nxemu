// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/common_funcs.h"
#include <cstdint>

namespace FileSys {

struct Int64 {
    uint32_t low;
    uint32_t high;

    constexpr void Set(int64_t v) {
        this->low = static_cast<uint32_t>((v & static_cast<uint64_t>(0x00000000FFFFFFFFULL)) >> 0);
        this->high = static_cast<uint32_t>((v & static_cast<uint64_t>(0xFFFFFFFF00000000ULL)) >> 32);
    }

    constexpr int64_t Get() const {
        return (static_cast<int64_t>(this->high) << 32) | (static_cast<int64_t>(this->low));
    }

    constexpr Int64& operator=(int64_t v) {
        this->Set(v);
        return *this;
    }

    constexpr operator int64_t() const {
        return this->Get();
    }
};

struct HashSalt {
    static constexpr size_t Size = 32;

    std::array<uint8_t, Size> value;
};
static_assert(std::is_trivial_v<HashSalt>);
static_assert(sizeof(HashSalt) == HashSalt::Size);

constexpr inline size_t IntegrityMinLayerCount = 2;
constexpr inline size_t IntegrityMaxLayerCount = 7;
constexpr inline size_t IntegrityLayerCountSave = 5;
constexpr inline size_t IntegrityLayerCountSaveDataMeta = 4;

} // namespace FileSys
