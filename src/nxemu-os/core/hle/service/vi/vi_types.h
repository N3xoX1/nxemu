// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/common_funcs.h"

namespace Service::VI {

enum class DisplayResolution : uint32_t {
    DockedWidth = 1920,
    DockedHeight = 1080,
    UndockedWidth = 1280,
    UndockedHeight = 720,
};

/// Permission level for a particular VI service instance
enum class Permission {
    User,
    System,
    Manager,
};

/// A policy type that may be requested via GetDisplayService and
/// GetDisplayServiceWithProxyNameExchange
enum class Policy : uint32_t {
    User,
    Compositor,
};

enum class ConvertedScaleMode : uint64_t {
    Freeze = 0,
    ScaleToWindow = 1,
    ScaleAndCrop = 2,
    None = 3,
    PreserveAspectRatio = 4,
};

enum class NintendoScaleMode : uint32_t {
    None = 0,
    Freeze = 1,
    ScaleToWindow = 2,
    ScaleAndCrop = 3,
    PreserveAspectRatio = 4,
};

using DisplayName = std::array<char, 0x40>;

struct DisplayInfo {
    /// The name of this particular display.
    DisplayName display_name{"Default"};

    /// Whether or not the display has a limited number of layers.
    uint8_t has_limited_layers{1};
    INSERT_PADDING_BYTES(7);

    /// Indicates the total amount of layers supported by the display.
    /// @note This is only valid if has_limited_layers is set.
    uint64_t max_layers{1};

    /// Maximum width in pixels.
    uint64_t width{1920};

    /// Maximum height in pixels.
    uint64_t height{1080};
};
static_assert(sizeof(DisplayInfo) == 0x60, "DisplayInfo has wrong size");

struct DisplayMode {
    uint32_t width;
    uint32_t height;
    float refresh_rate;
    uint32_t unknown;
};
static_assert(sizeof(DisplayMode) == 0x10, "DisplayMode has wrong size");

class NativeWindow final {
public:
    constexpr explicit NativeWindow(int32_t id_) : id{static_cast<uint64_t>(id_)} {}
    constexpr explicit NativeWindow(const NativeWindow& other) = default;

private:
    const uint32_t magic = 2;
    const uint32_t process_id = 1;
    const uint64_t id;
    INSERT_PADDING_WORDS(2);
    std::array<uint8_t, 8> dispdrv = {'d', 'i', 's', 'p', 'd', 'r', 'v', '\0'};
    INSERT_PADDING_WORDS(2);
};
static_assert(sizeof(NativeWindow) == 0x28, "NativeWindow has wrong size");

} // namespace Service::VI
