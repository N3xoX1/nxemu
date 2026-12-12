// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "yuzu_common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_common/common_types.h"

// The nn::hid layouts the input module packs host input into. InputControllerState, InputKeyboardState and
// InputMouseState carry them as raw values, and the operating system reads them back with its own definitions.

// This is nn::hid::NpadButton
enum class SwitchHid_NpadButton : u64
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
enum class SwitchHid_NpadBatteryLevel : u32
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
    s32 x{};
    s32 y{};
};
static_assert(sizeof(SwitchHid_AnalogStickState) == 8, "SwitchHid_AnalogStickState is an invalid size");

struct SwitchHid_NpadButtonState
{
    union
    {
        SwitchHid_NpadButton raw{};

        // Buttons
        BitField<0, 1, u64> a;
        BitField<1, 1, u64> b;
        BitField<2, 1, u64> x;
        BitField<3, 1, u64> y;
        BitField<4, 1, u64> stick_l;
        BitField<5, 1, u64> stick_r;
        BitField<6, 1, u64> l;
        BitField<7, 1, u64> r;
        BitField<8, 1, u64> zl;
        BitField<9, 1, u64> zr;
        BitField<10, 1, u64> plus;
        BitField<11, 1, u64> minus;

        // D-Pad
        BitField<12, 1, u64> left;
        BitField<13, 1, u64> up;
        BitField<14, 1, u64> right;
        BitField<15, 1, u64> down;

        // Left JoyStick
        BitField<16, 1, u64> stick_l_left;
        BitField<17, 1, u64> stick_l_up;
        BitField<18, 1, u64> stick_l_right;
        BitField<19, 1, u64> stick_l_down;

        // Right JoyStick
        BitField<20, 1, u64> stick_r_left;
        BitField<21, 1, u64> stick_r_up;
        BitField<22, 1, u64> stick_r_right;
        BitField<23, 1, u64> stick_r_down;

        BitField<24, 1, u64> left_sl;
        BitField<25, 1, u64> left_sr;

        BitField<26, 1, u64> right_sl;
        BitField<27, 1, u64> right_sr;

        BitField<28, 1, u64> palma;
        BitField<29, 1, u64> verification;
        BitField<30, 1, u64> handheld_left_b;
        BitField<31, 1, u64> lagon_c_left;
        BitField<32, 1, u64> lagon_c_up;
        BitField<33, 1, u64> lagon_c_right;
        BitField<34, 1, u64> lagon_c_down;
    };
};
static_assert(sizeof(SwitchHid_NpadButtonState) == 0x8, "SwitchHid_NpadButtonState has incorrect size.");

// This is nn::hid::DebugPadButton
struct SwitchHid_DebugPadButton
{
    union
    {
        u32 raw{};
        BitField<0, 1, u32> a;
        BitField<1, 1, u32> b;
        BitField<2, 1, u32> x;
        BitField<3, 1, u32> y;
        BitField<4, 1, u32> l;
        BitField<5, 1, u32> r;
        BitField<6, 1, u32> zl;
        BitField<7, 1, u32> zr;
        BitField<8, 1, u32> plus;
        BitField<9, 1, u32> minus;
        BitField<10, 1, u32> d_left;
        BitField<11, 1, u32> d_up;
        BitField<12, 1, u32> d_right;
        BitField<13, 1, u32> d_down;
    };
};
static_assert(sizeof(SwitchHid_DebugPadButton) == 0x4, "SwitchHid_DebugPadButton is an invalid size");

// This is nn::hid::VibrationValue
struct SwitchHid_VibrationValue
{
    f32 low_amplitude{};
    f32 low_frequency{};
    f32 high_amplitude{};
    f32 high_frequency{};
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
        u32 raw{};
        BitField<0, 1, u32> control;
        BitField<1, 1, u32> shift;
        BitField<2, 1, u32> left_alt;
        BitField<3, 1, u32> right_alt;
        BitField<4, 1, u32> gui;
        BitField<8, 1, u32> caps_lock;
        BitField<9, 1, u32> scroll_lock;
        BitField<10, 1, u32> num_lock;
        BitField<11, 1, u32> katakana;
        BitField<12, 1, u32> hiragana;
    };
};
static_assert(sizeof(SwitchHid_KeyboardModifier) == 0x4, "SwitchHid_KeyboardModifier is an invalid size");

// This is nn::hid::KeyboardKey
struct SwitchHid_KeyboardKey
{
    // This should be a 256 bit flag
    std::array<u8, 32> key{};
};
static_assert(sizeof(SwitchHid_KeyboardKey) == 0x20, "SwitchHid_KeyboardKey is an invalid size");

// This is nn::hid::MouseButton
struct SwitchHid_MouseButton
{
    union
    {
        u32_le raw{};
        BitField<0, 1, u32> left;
        BitField<1, 1, u32> right;
        BitField<2, 1, u32> middle;
        BitField<3, 1, u32> forward;
        BitField<4, 1, u32> back;
    };
};
static_assert(sizeof(SwitchHid_MouseButton) == 0x4, "SwitchHid_MouseButton is an invalid size");
