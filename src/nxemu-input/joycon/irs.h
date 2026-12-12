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

class Joycon_IrsProtocol final : private JoyconCommonProtocol
{
public:
    explicit Joycon_IrsProtocol(std::shared_ptr<JoyconHandle> handle);

    InputDriverResult EnableIrs();

    InputDriverResult DisableIrs();

    InputDriverResult SetIrsConfig(Joycon_IrsMode mode, Joycon_IrsResolution format);

    InputDriverResult RequestImage(std::span<u8> buffer);

    std::vector<u8> GetImage() const;

    Joycon_IrsResolution GetIrsFormat() const;

    bool IsEnabled() const;

private:
    InputDriverResult ConfigureIrs();

    InputDriverResult WriteRegistersStep1();
    InputDriverResult WriteRegistersStep2();

    InputDriverResult RequestFrame(u8 frame);
    InputDriverResult ResendFrame(u8 frame);

    Joycon_IrsMode m_irsMode{Joycon_IrsMode::ImageTransfer};
    Joycon_IrsResolution m_resolution{Joycon_IrsResolution::Size40x30};
    Joycon_IrsResolutionCode m_resolutionCode{Joycon_IrsResolutionCode::Size40x30};
    Joycon_IrsFragments m_fragments{Joycon_IrsFragments::Size40x30};
    Joycon_IrLeds m_leds{Joycon_IrLeds::BrightAndDim};
    Joycon_IrExLedFilter m_ledFilter{Joycon_IrExLedFilter::Enabled};
    Joycon_IrImageFlip m_imageFlip{Joycon_IrImageFlip::Normal};
    u8 m_digitalGain{0x01};
    u16 m_exposure{0x2490};
    u16 m_ledIntensity{0x0f10};
    u32 m_denoise{0x012344};

    u8 m_packetFragment{};
    std::vector<u8> m_bufImage; // 8bpp greyscale image.

    bool m_isEnabled{};
};
