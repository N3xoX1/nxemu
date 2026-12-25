// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/common_funcs.h"
#include "common/uuid.h"
#include <array>
#include <cstdint>

namespace Service::NS {

enum class ApplicationRecordType : uint8_t {
    Installing = 2,
    Installed = 3,
    GameCardNotInserted = 5,
    Archived = 11,
    GameCard = 16,
};

enum class ApplicationControlSource : uint8_t {
    CacheOnly = 0,
    Storage = 1,
    StorageOnly = 2,
};

enum class BackgroundNetworkUpdateState : uint8_t {
    None,
    InProgress,
    Ready,
};

struct ApplicationRecord {
    uint64_t application_id;
    ApplicationRecordType type;
    uint8_t unknown;
    INSERT_PADDING_BYTES_NOINIT(0x6);
    uint8_t unknown2;
    INSERT_PADDING_BYTES_NOINIT(0x7);
};
static_assert(sizeof(ApplicationRecord) == 0x18, "ApplicationRecord has incorrect size.");

/// ApplicationView
struct ApplicationView {
    uint64_t application_id;           ///< ApplicationId.
    uint32_t unk;                      ///< Unknown.
    uint32_t flags;                    ///< Flags.
    std::array<uint8_t, 0x10> unk_x10; ///< Unknown.
    uint32_t unk_x20;                  ///< Unknown.
    uint16_t unk_x24;                  ///< Unknown.
    std::array<uint8_t, 0x2> unk_x26;  ///< Unknown.
    std::array<uint8_t, 0x8> unk_x28;  ///< Unknown.
    std::array<uint8_t, 0x10> unk_x30; ///< Unknown.
    uint32_t unk_x40;                  ///< Unknown.
    uint8_t unk_x44;                   ///< Unknown.
    std::array<uint8_t, 0xb> unk_x45;  ///< Unknown.
};
static_assert(sizeof(ApplicationView) == 0x50, "ApplicationView has incorrect size.");

struct ApplicationRightsOnClient {
    uint64_t application_id;
    Common::UUID uid;
    uint8_t flags;
    uint8_t flags2;
    INSERT_PADDING_BYTES_NOINIT(0x6);
};
static_assert(sizeof(ApplicationRightsOnClient) == 0x20,
              "ApplicationRightsOnClient has incorrect size.");

/// NsPromotionInfo
struct PromotionInfo {
    uint64_t start_timestamp; ///< POSIX timestamp for the promotion start.
    uint64_t end_timestamp;   ///< POSIX timestamp for the promotion end.
    int64_t remaining_time;  ///< Remaining time until the promotion ends, in nanoseconds
                         ///< ({end_timestamp - current_time} converted to nanoseconds).
    INSERT_PADDING_BYTES_NOINIT(0x4);
    uint8_t flags; ///< Flags. Bit0: whether the PromotionInfo is valid (including bit1). Bit1 clear:
              ///< remaining_time is set.
    INSERT_PADDING_BYTES_NOINIT(0x3);
};
static_assert(sizeof(PromotionInfo) == 0x20, "PromotionInfo has incorrect size.");

/// NsApplicationViewWithPromotionInfo
struct ApplicationViewWithPromotionInfo {
    ApplicationView view;    ///< \ref NsApplicationView
    PromotionInfo promotion; ///< \ref NsPromotionInfo
};
static_assert(sizeof(ApplicationViewWithPromotionInfo) == 0x70,
              "ApplicationViewWithPromotionInfo has incorrect size.");

struct ContentPath {
    uint8_t file_system_proxy_type;
    uint64_t program_id;
};
static_assert(sizeof(ContentPath) == 0x10, "ContentPath has incorrect size.");

struct Uid {
    alignas(8) Common::UUID uuid;
};
static_assert(sizeof(Uid) == 0x10, "Uid has incorrect size.");

} // namespace Service::NS
