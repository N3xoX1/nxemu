// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <cstring>

#include <nxemu-module-spec/input.h>

// Everything a game can read from the player at one moment, without what depends on the host device
// (colours, battery) or on accessories (amiibo, infrared camera).
namespace Core::HID::Movie
{

// Floats that are kept bit for bit
template <std::size_t N>
struct FloatBlock
{
    std::array<float, N> values{};

    bool operator==(const FloatBlock & other) const
    {
        return std::memcmp(values.data(), other.values.data(), sizeof(values)) == 0;
    }
};

template <std::size_t N>
struct MotionSample
{
    FloatBlock<N> block;
    bool at_rest = false;

    bool operator==(const MotionSample &) const = default;
};

using ControllerMotionSample = MotionSample<21>; // ControllerMotion
using ConsoleMotionSample = MotionSample<26>;    // InputConsoleMotion

// Buttons that are not in nn::hid::NpadButton share its 64 bits here
constexpr uint64_t LeftTriggerPressed = 1ULL << 60;
constexpr uint64_t RightTriggerPressed = 1ULL << 61;
constexpr uint64_t HomePressed = 1ULL << 62;
constexpr uint64_t CapturePressed = 1ULL << 63;
// The bits that follow from the position of the sticks
constexpr uint64_t StickDirections = 0xFFULL << 16;

struct PlayerSample
{
    bool connected = false;
    ControllerType type = ControllerType::ProController;
    uint64_t buttons = 0;
    uint32_t debug_buttons = 0;
    std::array<int32_t, 2> left_stick{};
    std::array<int32_t, 2> right_stick{};
    std::array<int32_t, 2> triggers{};
    FloatBlock<1> ring_force;
    std::array<ControllerMotionSample, 2> motion;

    bool operator==(const PlayerSample &) const = default;
};

struct TouchSample
{
    bool pressed = false;
    uint32_t id = 0;
    std::array<int32_t, 2> position{}; // in pixels of the touch screen, which is what a game reads

    bool operator==(const TouchSample &) const = default;
};

struct KeyboardSample
{
    std::array<uint8_t, INPUT_KEYBOARD_KEY_BYTES> keys{};
    uint32_t modifiers = 0;

    bool operator==(const KeyboardSample &) const = default;
};

struct InputSample
{
    std::array<PlayerSample, INPUT_MAX_PLAYERS> players;
    std::array<TouchSample, INPUT_MAX_TOUCH_FINGERS> touch;
    KeyboardSample keyboard;
    ConsoleMotionSample console_motion;
    uint32_t idle_steps = 0; // before the last frame, for the fixed clock

    bool operator==(const InputSample &) const = default;
};

} // namespace Core::HID::Movie
