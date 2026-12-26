// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>

#include <array>
#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "hid_core/point.h"
#include "hid_core/hid_types.h"

namespace Service::HID {
constexpr std::size_t MaxFingers = 16;
constexpr std::size_t MaxPoints = 4;
constexpr uint32_t TouchSensorWidth = 1280;
constexpr uint32_t TouchSensorHeight = 720;
constexpr int32_t MaxRotationAngle = 270;
constexpr uint32_t MaxTouchDiameter = 30;
constexpr uint32_t TouchBorders = 15;

// HW is around 700, value is set to 400 to make it easier to trigger with mouse
constexpr float SwipeThreshold = 400.0f; // Threshold in pixels/s
constexpr float AngleThreshold = 0.015f; // Threshold in radians
constexpr float PinchThreshold = 0.5f;   // Threshold in pixels
constexpr float PressDelay = 0.5f;       // Time in seconds
constexpr float DoubleTapDelay = 0.35f;  // Time in seconds

// This is nn::hid::GestureType
enum class GestureType : uint32_t {
    Idle,     // Nothing touching the screen
    Complete, // Set at the end of a touch event
    Cancel,   // Set when the number of fingers change
    Touch,    // A finger just touched the screen
    Press,    // Set if last type is touch and the finger hasn't moved
    Tap,      // Fast press then release
    Pan,      // All points moving together across the screen
    Swipe,    // Fast press movement and release of a single point
    Pinch,    // All points moving away/closer to the midpoint
    Rotate,   // All points rotating from the midpoint
    GestureTypeMax = Rotate,
};

// This is nn::hid::GestureDirection
enum class GestureDirection : uint32_t {
    None,
    Left,
    Up,
    Right,
    Down,
};

// This is nn::hid::GestureAttribute
struct GestureAttribute {
    union {
        uint32_t raw{};

        BitField<4, 1, uint32_t> is_new_touch;
        BitField<8, 1, uint32_t> is_double_tap;
    };
};
static_assert(sizeof(GestureAttribute) == 4, "GestureAttribute is an invalid size");

// This is nn::hid::GestureState
struct GestureState {
    int64_t sampling_number{};
    int64_t detection_count{};
    GestureType type{GestureType::Idle};
    GestureDirection direction{GestureDirection::None};
    Common::Point<int32_t> pos{};
    Common::Point<int32_t> delta{};
    float vel_x{};
    float vel_y{};
    GestureAttribute attributes{};
    float scale{};
    float rotation_angle{};
    int32_t point_count{};
    std::array<Common::Point<int32_t>, 4> points{};
};
static_assert(sizeof(GestureState) == 0x60, "GestureState is an invalid size");

struct GestureProperties {
    std::array<Common::Point<int32_t>, MaxPoints> points{};
    std::size_t active_points{};
    Common::Point<int32_t> mid_point{};
    int64_t detection_count{};
    uint64_t delta_time{};
    float average_distance{};
    float angle{};
};

// This is nn::hid::TouchState
struct TouchState {
    uint64_t delta_time{};
    Core::HID::TouchAttribute attribute{};
    uint32_t finger{};
    Common::Point<uint32_t> position{};
    uint32_t diameter_x{};
    uint32_t diameter_y{};
    int32_t rotation_angle{};
};
static_assert(sizeof(TouchState) == 0x28, "Touchstate is an invalid size");

// This is nn::hid::TouchScreenState
struct TouchScreenState {
    int64_t sampling_number{};
    int32_t entry_count{};
    INSERT_PADDING_BYTES(4); // Reserved
    std::array<TouchState, MaxFingers> states{};
};
static_assert(sizeof(TouchScreenState) == 0x290, "TouchScreenState is an invalid size");

struct TouchFingerMap {
    int32_t finger_count{};
    Core::HID::TouchScreenModeForNx touch_mode;
    INSERT_PADDING_BYTES(3);
    std::array<uint32_t, MaxFingers> finger_ids{};
};
static_assert(sizeof(TouchFingerMap) == 0x48, "TouchFingerMap is an invalid size");

struct TouchAruidData {
    uint64_t aruid;
    uint32_t basic_gesture_id;
    uint64_t used_1;
    uint64_t used_2;
    uint64_t used_3;
    uint64_t used_4;
    GestureType gesture_type;
    uint16_t resolution_width;
    uint16_t resolution_height;
    TouchFingerMap finger_map;
};
static_assert(sizeof(TouchAruidData) == 0x80, "TouchAruidData is an invalid size");

struct AutoPilotState {
    uint64_t count;
    std::array<TouchState, 16> state;
};
static_assert(sizeof(AutoPilotState) == 0x288, "AutoPilotState is an invalid size");

} // namespace Service::HID
