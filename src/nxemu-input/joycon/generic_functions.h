// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Based on dkms-hid-nintendo implementation, CTCaer joycon toolkit and dekuNukem reverse
// engineering https://github.com/nicman23/dkms-hid-nintendo/blob/master/src/hid-nintendo.c
// https://github.com/CTCaer/jc_toolkit
// https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering

#pragma once

#include "joycon/common_protocol.h"
#include "joycon/joycon_types.h"
#include <cstdint>

class Joycon_GenericProtocol final : private JoyconCommonProtocol
{
public:
    explicit Joycon_GenericProtocol(std::shared_ptr<JoyconHandle> handle);

    // The Joy-Con then reports buttons only when they change, sticks as digital, and no motion
    InputDriverResult EnablePassiveMode();

    // The Joy-Con then reports its full state every 5-15 ms
    InputDriverResult EnableActiveMode();

    InputDriverResult SetLowPowerMode(bool enable);

    // The Switch sends this; what it does is unknown
    InputDriverResult TriggersElapsed();

    InputDriverResult GetDeviceInfo(Joycon_DeviceInfo & controller_type);

    InputDriverResult GetControllerType(Joycon_ControllerType & controller_type);

    InputDriverResult EnableImu(bool enable);

    InputDriverResult SetImuConfig(Joycon_GyroSensitivity gsen, Joycon_GyroPerformance gfrec, Joycon_AccelerometerSensitivity asen, Joycon_AccelerometerPerformance afrec);

    InputDriverResult GetBattery(uint32_t & battery_level);

    InputDriverResult GetColor(Joycon_Color & color);

    InputDriverResult GetSerialNumber(Joycon_SerialNumber & serial_number);

    InputDriverResult GetTemperature(uint32_t & temperature);

    InputDriverResult GetVersionNumber(Joycon_FirmwareVersion & version);

    InputDriverResult SetHomeLight();

    InputDriverResult SetLedBusy();

    InputDriverResult SetLedPattern(uint8_t leds);

    InputDriverResult SetLedBlinkPattern(uint8_t leds);
};
