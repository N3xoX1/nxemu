// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "joycon/generic_functions.h"
#include "device_interface.h"
#include "yuzu_common/logging/log.h"

Joycon_GenericProtocol::Joycon_GenericProtocol(std::shared_ptr<JoyconHandle> handle) :
    JoyconCommonProtocol(std::move(handle))
{
}

InputDriverResult Joycon_GenericProtocol::EnablePassiveMode()
{
    Joycon_ScopedSetBlocking sb(this);
    return SetReportMode(Joycon_ReportMode::SIMPLE_HID_MODE);
}

InputDriverResult Joycon_GenericProtocol::EnableActiveMode()
{
    Joycon_ScopedSetBlocking sb(this);
    return SetReportMode(Joycon_ReportMode::STANDARD_FULL_60HZ);
}

InputDriverResult Joycon_GenericProtocol::SetLowPowerMode(bool enable)
{
    Joycon_ScopedSetBlocking sb(this);
    const std::array<uint8_t, 1> buffer{static_cast<uint8_t>(enable ? 1 : 0)};
    return SendSubCommand(Joycon_SubCommand::LOW_POWER_MODE, buffer);
}

InputDriverResult Joycon_GenericProtocol::TriggersElapsed()
{
    Joycon_ScopedSetBlocking sb(this);
    return SendSubCommand(Joycon_SubCommand::TRIGGERS_ELAPSED, {});
}

InputDriverResult Joycon_GenericProtocol::GetDeviceInfo(Joycon_DeviceInfo & device_info)
{
    Joycon_ScopedSetBlocking sb(this);
    Joycon_SubCommandResponse output{};

    const InputDriverResult result = SendSubCommand(Joycon_SubCommand::REQ_DEV_INFO, {}, output);

    device_info = {};
    if (result == InputDriverResult::Success)
    {
        device_info = output.device_info;
    }

    return result;
}

InputDriverResult Joycon_GenericProtocol::GetControllerType(Joycon_ControllerType & controller_type)
{
    return GetDeviceType(controller_type);
}

InputDriverResult Joycon_GenericProtocol::EnableImu(bool enable)
{
    Joycon_ScopedSetBlocking sb(this);
    const std::array<uint8_t, 1> buffer{static_cast<uint8_t>(enable ? 1 : 0)};
    return SendSubCommand(Joycon_SubCommand::ENABLE_IMU, buffer);
}

InputDriverResult Joycon_GenericProtocol::SetImuConfig(Joycon_GyroSensitivity gsen, Joycon_GyroPerformance gfrec, Joycon_AccelerometerSensitivity asen, Joycon_AccelerometerPerformance afrec)
{
    Joycon_ScopedSetBlocking sb(this);
    const std::array<uint8_t, 4> buffer{static_cast<uint8_t>(gsen), static_cast<uint8_t>(asen), static_cast<uint8_t>(gfrec), static_cast<uint8_t>(afrec)};
    return SendSubCommand(Joycon_SubCommand::SET_IMU_SENSITIVITY, buffer);
}

InputDriverResult Joycon_GenericProtocol::GetBattery(uint32_t & battery_level)
{
    // TODO: Request the high resolution battery status
    battery_level = 0;
    return InputDriverResult::NotSupported;
}

InputDriverResult Joycon_GenericProtocol::GetColor(Joycon_Color & color)
{
    Joycon_ScopedSetBlocking sb(this);
    std::array<uint8_t, 12> buffer{};
    const InputDriverResult result = ReadRawSPI(Joycon_SpiAddress::COLOR_DATA, buffer);

    color = {};
    if (result == InputDriverResult::Success)
    {
        color.body = static_cast<uint32_t>((buffer[0] << 16) | (buffer[1] << 8) | buffer[2]);
        color.buttons = static_cast<uint32_t>((buffer[3] << 16) | (buffer[4] << 8) | buffer[5]);
        color.left_grip = static_cast<uint32_t>((buffer[6] << 16) | (buffer[7] << 8) | buffer[8]);
        color.right_grip = static_cast<uint32_t>((buffer[9] << 16) | (buffer[10] << 8) | buffer[11]);
    }

    return result;
}

InputDriverResult Joycon_GenericProtocol::GetSerialNumber(Joycon_SerialNumber & serial_number)
{
    Joycon_ScopedSetBlocking sb(this);
    std::array<uint8_t, 16> buffer{};
    const InputDriverResult result = ReadRawSPI(Joycon_SpiAddress::SERIAL_NUMBER, buffer);

    serial_number = {};
    if (result == InputDriverResult::Success)
    {
        memcpy(serial_number.data(), buffer.data() + 1, sizeof(Joycon_SerialNumber));
    }

    return result;
}

InputDriverResult Joycon_GenericProtocol::GetTemperature(uint32_t & temperature)
{
    // Not all devices have temperature sensor
    temperature = 25;
    return InputDriverResult::NotSupported;
}

InputDriverResult Joycon_GenericProtocol::GetVersionNumber(Joycon_FirmwareVersion & version)
{
    Joycon_DeviceInfo device_info{};

    const InputDriverResult result = GetDeviceInfo(device_info);
    version = device_info.firmware;

    return result;
}

InputDriverResult Joycon_GenericProtocol::SetHomeLight()
{
    Joycon_ScopedSetBlocking sb(this);
    static constexpr std::array<uint8_t, 3> JOYCON_HOME_LIGHT_PATTERN{0x0f, 0xf0, 0x00};
    return SendSubCommand(Joycon_SubCommand::SET_HOME_LIGHT, JOYCON_HOME_LIGHT_PATTERN);
}

InputDriverResult Joycon_GenericProtocol::SetLedBusy()
{
    return InputDriverResult::NotSupported;
}

InputDriverResult Joycon_GenericProtocol::SetLedPattern(uint8_t leds)
{
    Joycon_ScopedSetBlocking sb(this);
    const std::array<uint8_t, 1> buffer{leds};
    return SendSubCommand(Joycon_SubCommand::SET_PLAYER_LIGHTS, buffer);
}

InputDriverResult Joycon_GenericProtocol::SetLedBlinkPattern(uint8_t leds)
{
    return SetLedPattern(static_cast<uint8_t>(leds << 4));
}
