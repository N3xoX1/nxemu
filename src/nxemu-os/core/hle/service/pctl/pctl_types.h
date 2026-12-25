// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/common_funcs.h"

namespace Service::PCTL {

enum class Capability : uint32_t {
    None = 0,
    Application = 1 << 0,
    SnsPost = 1 << 1,
    Recovery = 1 << 6,
    Status = 1 << 8,
    StereoVision = 1 << 9,
    System = 1 << 15,
};
DECLARE_ENUM_FLAG_OPERATORS(Capability);

struct ApplicationInfo {
    uint64_t application_id{};
    std::array<uint8_t, 32> age_rating{};
    uint32_t parental_control_flag{};
    Capability capability{};
};
static_assert(sizeof(ApplicationInfo) == 0x30, "ApplicationInfo has incorrect size.");

// This is nn::pctl::RestrictionSettings
struct RestrictionSettings {
    uint8_t rating_age;
    bool sns_post_restriction;
    bool free_communication_restriction;
};
static_assert(sizeof(RestrictionSettings) == 0x3, "RestrictionSettings has incorrect size.");

// Legacy IPC command 1456 retains this layout.
struct PlayTimerSettings {
    std::array<uint32_t, 13> settings;
};
static_assert(sizeof(PlayTimerSettings) == 0x34, "PlayTimerSettings has incorrect size.");

// Separate response for command 145601 (Eden #3175, firmware 21+ layout).
struct PlayTimerSettingsModern {
    std::array<uint32_t, 17> settings;
};
static_assert(sizeof(PlayTimerSettingsModern) == 0x44);

// Firmware 23 play-timer display reply (Eden #4390).
struct PlayTimerRemainingTimeDisplayInfo {
    uint8_t state{};
    std::array<uint8_t, 7> padding{};
    uint64_t unknown_08{};
    uint64_t remaining_time{};
};
static_assert(sizeof(PlayTimerRemainingTimeDisplayInfo) == 0x18);

inline constexpr uint8_t PlayTimerNotConfigured = 7;

} // namespace Service::PCTL
