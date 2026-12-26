// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

// This file contains yuzu's HLE API version constants.

namespace HLE::ApiVersion {

// Horizon OS version constants.

constexpr uint8_t HOS_VERSION_MAJOR = 12;
constexpr uint8_t HOS_VERSION_MINOR = 1;
constexpr uint8_t HOS_VERSION_MICRO = 0;

// NintendoSDK version constants.

constexpr uint8_t SDK_REVISION_MAJOR = 1;
constexpr uint8_t SDK_REVISION_MINOR = 0;

constexpr char PLATFORM_STRING[] = "NX";
constexpr char VERSION_HASH[] = "76b10c2dab7d3aa73fc162f8dff1655e6a21caf4";
constexpr char DISPLAY_VERSION[] = "12.1.0";
constexpr char DISPLAY_TITLE[] = "NintendoSDK Firmware for NX 12.1.0-1.0";

// Atmosphere version constants.

constexpr uint8_t ATMOSPHERE_RELEASE_VERSION_MAJOR = 1;
constexpr uint8_t ATMOSPHERE_RELEASE_VERSION_MINOR = 0;
constexpr uint8_t ATMOSPHERE_RELEASE_VERSION_MICRO = 0;

constexpr uint32_t AtmosphereTargetFirmwareWithRevision(uint8_t major, uint8_t minor, uint8_t micro, uint8_t rev) {
    return uint32_t{major} << 24 | uint32_t{minor} << 16 | uint32_t{micro} << 8 | uint32_t{rev};
}

constexpr uint32_t AtmosphereTargetFirmware(uint8_t major, uint8_t minor, uint8_t micro) {
    return AtmosphereTargetFirmwareWithRevision(major, minor, micro, 0);
}

constexpr uint32_t GetTargetFirmware() {
    return AtmosphereTargetFirmware(HOS_VERSION_MAJOR, HOS_VERSION_MINOR, HOS_VERSION_MICRO);
}

} // namespace HLE::ApiVersion
