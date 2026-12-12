// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Based on dkms-hid-nintendo implementation, CTCaer joycon toolkit and dekuNukem reverse
// engineering https://github.com/nicman23/dkms-hid-nintendo/blob/master/src/hid-nintendo.c
// https://github.com/CTCaer/jc_toolkit
// https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering

#pragma once

#include <vector>

#include "joycon/common_protocol.h"
#include "joycon/joycon_types.h"

namespace Common::Input
{
enum class DriverResult;
}

class Joycon_IrsProtocol final : private JoyconCommonProtocol
{
public:
    explicit Joycon_IrsProtocol(std::shared_ptr<JoyconHandle> handle);

    Common::Input::DriverResult EnableIrs();

    Common::Input::DriverResult DisableIrs();

    Common::Input::DriverResult SetIrsConfig(Joycon_IrsMode mode, Joycon_IrsResolution format);

    Common::Input::DriverResult RequestImage(std::span<u8> buffer);

    std::vector<u8> GetImage() const;

    Joycon_IrsResolution GetIrsFormat() const;

    bool IsEnabled() const;

private:
    Common::Input::DriverResult ConfigureIrs();

    Common::Input::DriverResult WriteRegistersStep1();
    Common::Input::DriverResult WriteRegistersStep2();

    Common::Input::DriverResult RequestFrame(u8 frame);
    Common::Input::DriverResult ResendFrame(u8 frame);

    Joycon_IrsMode irs_mode{Joycon_IrsMode::ImageTransfer};
    Joycon_IrsResolution resolution{Joycon_IrsResolution::Size40x30};
    Joycon_IrsResolutionCode resolution_code{Joycon_IrsResolutionCode::Size40x30};
    Joycon_IrsFragments fragments{Joycon_IrsFragments::Size40x30};
    Joycon_IrLeds leds{Joycon_IrLeds::BrightAndDim};
    Joycon_IrExLedFilter led_filter{Joycon_IrExLedFilter::Enabled};
    Joycon_IrImageFlip image_flip{Joycon_IrImageFlip::Normal};
    u8 digital_gain{0x01};
    u16 exposure{0x2490};
    u16 led_intensity{0x0f10};
    u32 denoise{0x012344};

    u8 packet_fragment{};
    std::vector<u8> buf_image; // 8bpp greyscale image.

    bool is_enabled{};
};
