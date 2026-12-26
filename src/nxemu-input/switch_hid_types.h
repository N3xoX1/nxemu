// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>

// The nn::hid layouts the input module packs host input into. InputControllerState, InputKeyboardState and
// InputMouseState carry them as raw values, and the operating system reads them back with its own definitions.

// This is nn::hid::NpadButton
enum class SwitchHid_NpadButton : uint64_t
{
    None = 0,
    A = 1U << 0,
    B = 1U << 1,
    X = 1U << 2,
    Y = 1U << 3,
    StickL = 1U << 4,
    StickR = 1U << 5,
    L = 1U << 6,
    R = 1U << 7,
    ZL = 1U << 8,
    ZR = 1U << 9,
    Plus = 1U << 10,
    Minus = 1U << 11,

    Left = 1U << 12,
    Up = 1U << 13,
    Right = 1U << 14,
    Down = 1U << 15,

    StickLLeft = 1U << 16,
    StickLUp = 1U << 17,
    StickLRight = 1U << 18,
    StickLDown = 1U << 19,

    StickRLeft = 1U << 20,
    StickRUp = 1U << 21,
    StickRRight = 1U << 22,
    StickRDown = 1U << 23,

    LeftSL = 1U << 24,
    LeftSR = 1U << 25,

    RightSL = 1U << 26,
    RightSR = 1U << 27,

    Palma = 1U << 28,
    Verification = 1U << 29,
    HandheldLeftB = 1U << 30,
    LagonCLeft = 1U << 31,
    LagonCUp = 1ULL << 32,
    LagonCRight = 1ULL << 33,
    LagonCDown = 1ULL << 34,

    All = 0xFFFFFFFFFFFFFFFFULL,
};
DECLARE_ENUM_FLAG_OPERATORS(SwitchHid_NpadButton);

// This is nn::hid::system::NpadBatteryLevel
enum class SwitchHid_NpadBatteryLevel : uint32_t
{
    Empty,
    Critical,
    Low,
    High,
    Full,
};

// This is nn::hid::AnalogStickState
struct SwitchHid_AnalogStickState
{
    int32_t x{};
    int32_t y{};
};
static_assert(sizeof(SwitchHid_AnalogStickState) == 8, "SwitchHid_AnalogStickState is an invalid size");

struct SwitchHid_NpadButtonState
{
    union
    {
        SwitchHid_NpadButton raw{};

        BitField<0, 1, uint64_t> a;
        BitField<1, 1, uint64_t> b;
        BitField<2, 1, uint64_t> x;
        BitField<3, 1, uint64_t> y;
        BitField<4, 1, uint64_t> stick_l;
        BitField<5, 1, uint64_t> stick_r;
        BitField<6, 1, uint64_t> l;
        BitField<7, 1, uint64_t> r;
        BitField<8, 1, uint64_t> zl;
        BitField<9, 1, uint64_t> zr;
        BitField<10, 1, uint64_t> plus;
        BitField<11, 1, uint64_t> minus;

        BitField<12, 1, uint64_t> left;
        BitField<13, 1, uint64_t> up;
        BitField<14, 1, uint64_t> right;
        BitField<15, 1, uint64_t> down;

        BitField<16, 1, uint64_t> stick_l_left;
        BitField<17, 1, uint64_t> stick_l_up;
        BitField<18, 1, uint64_t> stick_l_right;
        BitField<19, 1, uint64_t> stick_l_down;

        BitField<20, 1, uint64_t> stick_r_left;
        BitField<21, 1, uint64_t> stick_r_up;
        BitField<22, 1, uint64_t> stick_r_right;
        BitField<23, 1, uint64_t> stick_r_down;

        BitField<24, 1, uint64_t> left_sl;
        BitField<25, 1, uint64_t> left_sr;

        BitField<26, 1, uint64_t> right_sl;
        BitField<27, 1, uint64_t> right_sr;

        BitField<28, 1, uint64_t> palma;
        BitField<29, 1, uint64_t> verification;
        BitField<30, 1, uint64_t> handheld_left_b;
        BitField<31, 1, uint64_t> lagon_c_left;
        BitField<32, 1, uint64_t> lagon_c_up;
        BitField<33, 1, uint64_t> lagon_c_right;
        BitField<34, 1, uint64_t> lagon_c_down;
    };
};
static_assert(sizeof(SwitchHid_NpadButtonState) == 0x8, "SwitchHid_NpadButtonState has incorrect size.");

// This is nn::hid::DebugPadButton
enum class SwitchHid_DebugPadButton : uint32_t
{
    None = 0,
    A = 1U << 0,
    B = 1U << 1,
    X = 1U << 2,
    Y = 1U << 3,
    L = 1U << 4,
    R = 1U << 5,
    ZL = 1U << 6,
    ZR = 1U << 7,
    Plus = 1U << 8,
    Minus = 1U << 9,
    Left = 1U << 10,
    Up = 1U << 11,
    Right = 1U << 12,
    Down = 1U << 13,
};
DECLARE_ENUM_FLAG_OPERATORS(SwitchHid_DebugPadButton);

// This is nn::hid::VibrationValue
struct SwitchHid_VibrationValue
{
    float low_amplitude{};
    float low_frequency{};
    float high_amplitude{};
    float high_frequency{};
    bool operator==(const SwitchHid_VibrationValue & b)
    {
        if (low_amplitude != b.low_amplitude || high_amplitude != b.high_amplitude)
        {
            return false;
        }
        // Changes in frequency without amplitude don't have any effect
        if (low_amplitude == 0 && high_amplitude == 0)
        {
            return true;
        }
        if (low_frequency != b.low_frequency || high_frequency != b.high_frequency)
        {
            return false;
        }
        return true;
    }
};
static_assert(sizeof(SwitchHid_VibrationValue) == 0x10, "SwitchHid_VibrationValue has incorrect size.");

constexpr SwitchHid_VibrationValue SWITCHHID_DEFAULT_VIBRATION_VALUE{
    .low_amplitude = 0.0f,
    .low_frequency = 160.0f,
    .high_amplitude = 0.0f,
    .high_frequency = 320.0f,
};

// This is nn::hid::KeyboardModifier
struct SwitchHid_KeyboardModifier
{
    union
    {
        uint32_t raw{};
        BitField<0, 1, uint32_t> control;
        BitField<1, 1, uint32_t> shift;
        BitField<2, 1, uint32_t> left_alt;
        BitField<3, 1, uint32_t> right_alt;
        BitField<4, 1, uint32_t> gui;
        BitField<8, 1, uint32_t> caps_lock;
        BitField<9, 1, uint32_t> scroll_lock;
        BitField<10, 1, uint32_t> num_lock;
        BitField<11, 1, uint32_t> katakana;
        BitField<12, 1, uint32_t> hiragana;
    };
};
static_assert(sizeof(SwitchHid_KeyboardModifier) == 0x4, "SwitchHid_KeyboardModifier is an invalid size");

// This is nn::hid::KeyboardKey
struct SwitchHid_KeyboardKey
{
    // This should be a 256 bit flag
    std::array<uint8_t, 32> key{};
};
static_assert(sizeof(SwitchHid_KeyboardKey) == 0x20, "SwitchHid_KeyboardKey is an invalid size");

// This is nn::hid::MouseButton
struct SwitchHid_MouseButton
{
    union
    {
        u32_le raw{};
        BitField<0, 1, uint32_t> left;
        BitField<1, 1, uint32_t> right;
        BitField<2, 1, uint32_t> middle;
        BitField<3, 1, uint32_t> forward;
        BitField<4, 1, uint32_t> back;
    };
};
static_assert(sizeof(SwitchHid_MouseButton) == 0x4, "SwitchHid_MouseButton is an invalid size");
