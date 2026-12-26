// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>

#include "yuzu_common/common_funcs.h"
#include <cstdint>

namespace Service::NFC {
enum class BackendType : uint32_t {
    None,
    Nfc,
    Nfp,
    Mifare,
};

// This is nn::nfc::DeviceState
enum class DeviceState : uint32_t {
    Initialized,
    SearchingForTag,
    TagFound,
    TagRemoved,
    TagMounted,
    Unavailable,
    Finalized,
};

// This is nn::nfc::State
enum class State : uint32_t {
    NonInitialized,
    Initialized,
};

// This is nn::nfc::TagType
enum class TagType : uint32_t {
    None = 0,
    Type1 = 1U << 0,  // ISO14443A RW. Topaz
    Type2 = 1U << 1,  // ISO14443A RW. Ultralight, NTAGX, ST25TN
    Type3 = 1U << 2,  // ISO14443A RW/RO. Sony FeliCa
    Type4A = 1U << 3, // ISO14443A RW/RO. DESFire
    Type4B = 1U << 4, // ISO14443B RW/RO. DESFire
    Type5 = 1U << 5,  // ISO15693 RW/RO. SLI, SLIX, ST25TV
    Mifare = 1U << 6, // Mifare classic. Skylanders
    All = 0xFFFFFFFF,
};

enum class PackedTagType : uint8_t {
    None = 0,
    Type1 = 1U << 0,  // ISO14443A RW. Topaz
    Type2 = 1U << 1,  // ISO14443A RW. Ultralight, NTAGX, ST25TN
    Type3 = 1U << 2,  // ISO14443A RW/RO. Sony FeliCa
    Type4A = 1U << 3, // ISO14443A RW/RO. DESFire
    Type4B = 1U << 4, // ISO14443B RW/RO. DESFire
    Type5 = 1U << 5,  // ISO15693 RW/RO. SLI, SLIX, ST25TV
    Mifare = 1U << 6, // Mifare classic. Skylanders
    All = 0xFF,
};

// This is nn::nfc::NfcProtocol
enum class NfcProtocol : uint32_t {
    None,
    TypeA = 1U << 0, // ISO14443A
    TypeB = 1U << 1, // ISO14443B
    TypeF = 1U << 2, // Sony FeliCa
    All = 0xFFFFFFFFU,
};

// this is nn::nfc::TestWaveType
enum class TestWaveType : uint32_t {
    Unknown,
};

using UniqueSerialNumber = std::array<uint8_t, 10>;

// This is nn::nfc::DeviceHandle
using DeviceHandle = uint64_t;

// This is nn::nfc::TagInfo
struct TagInfo {
    UniqueSerialNumber uuid;
    uint8_t uuid_length;
    INSERT_PADDING_BYTES(0x15);
    NfcProtocol protocol;
    TagType tag_type;
    INSERT_PADDING_BYTES(0x30);
};
static_assert(sizeof(TagInfo) == 0x58, "TagInfo is an invalid size");

} // namespace Service::NFC
