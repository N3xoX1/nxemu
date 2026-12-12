// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Based on dkms-hid-nintendo implementation, CTCaer joycon toolkit and dekuNukem reverse
// engineering https://github.com/nicman23/dkms-hid-nintendo/blob/master/src/hid-nintendo.c
// https://github.com/CTCaer/jc_toolkit
// https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering

#pragma once

#include "joycon/common_protocol.h"
#include "joycon/joycon_types.h"

/// Joycon driver functions that easily implemented
class Joycon_GenericProtocol final : private JoyconCommonProtocol
{
public:
    explicit Joycon_GenericProtocol(std::shared_ptr<JoyconHandle> handle);

    /// Enables passive mode. This mode only sends button data on change. Sticks will return digital
    /// data instead of analog. Motion will be disabled
    InputDriverResult EnablePassiveMode();

    /// Enables active mode. This mode will return the current status every 5-15ms
    InputDriverResult EnableActiveMode();

    /// Enables or disables the low power mode
    InputDriverResult SetLowPowerMode(bool enable);

    /// Unknown function used by the switch
    InputDriverResult TriggersElapsed();

    /**
     * Sends a request to obtain the joycon firmware and mac from handle
     * @returns controller device info
     */
    InputDriverResult GetDeviceInfo(Joycon_DeviceInfo & controller_type);

    /**
     * Sends a request to obtain the joycon type from handle
     * @returns controller type of the joycon
     */
    InputDriverResult GetControllerType(Joycon_ControllerType & controller_type);

    /**
     * Enables motion input
     * @param enable if true motion data will be enabled
     */
    InputDriverResult EnableImu(bool enable);

    /**
     * Configures the motion sensor with the specified parameters
     * @param gsen gyroscope sensor sensitivity in degrees per second
     * @param gfrec gyroscope sensor frequency in hertz
     * @param asen accelerometer sensitivity in G force
     * @param afrec accelerometer frequency in hertz
     */
    InputDriverResult SetImuConfig(Joycon_GyroSensitivity gsen, Joycon_GyroPerformance gfrec, Joycon_AccelerometerSensitivity asen, Joycon_AccelerometerPerformance afrec);

    /**
     * Request battery level from the device
     * @returns battery level
     */
    InputDriverResult GetBattery(u32 & battery_level);

    /**
     * Request joycon colors from the device
     * @returns colors of the body and buttons
     */
    InputDriverResult GetColor(Joycon_Color & color);

    /**
     * Request joycon serial number from the device
     * @returns 16 byte serial number
     */
    InputDriverResult GetSerialNumber(Joycon_SerialNumber & serial_number);

    /**
     * Request joycon serial number from the device
     * @returns 16 byte serial number
     */
    InputDriverResult GetTemperature(u32 & temperature);

    /**
     * Request joycon serial number from the device
     * @returns 16 byte serial number
     */
    InputDriverResult GetVersionNumber(Joycon_FirmwareVersion & version);

    /**
     * Sets home led behaviour
     */
    InputDriverResult SetHomeLight();

    /**
     * Sets home led into a slow breathing state
     */
    InputDriverResult SetLedBusy();

    /**
     * Sets the 4 player leds on the joycon on a solid state
     * @params bit flag containing the led state
     */
    InputDriverResult SetLedPattern(u8 leds);

    /**
     * Sets the 4 player leds on the joycon on a blinking state
     * @returns bit flag containing the led state
     */
    InputDriverResult SetLedBlinkPattern(u8 leds);
};
