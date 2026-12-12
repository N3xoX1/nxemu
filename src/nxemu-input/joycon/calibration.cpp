// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>

#include "device_interface.h"
#include "joycon/calibration.h"
#include "joycon/joycon_types.h"

Joycon_CalibrationProtocol::Joycon_CalibrationProtocol(std::shared_ptr<JoyconHandle> handle) :
    JoyconCommonProtocol(std::move(handle))
{
}

InputDriverResult Joycon_CalibrationProtocol::GetLeftStickCalibration(Joycon_StickCalibration & calibration)
{
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};
    Joycon_LeftStickSpiCalibration spi_calibration{};
    bool has_user_calibration = false;
    calibration = {};

    if (result == InputDriverResult::Success)
    {
        result = HasUserCalibration(Joycon_SpiAddress::USER_LEFT_MAGIC, has_user_calibration);
    }

    // Read User defined calibration
    if (result == InputDriverResult::Success && has_user_calibration)
    {
        result = ReadSPI(Joycon_SpiAddress::USER_LEFT_DATA, spi_calibration);
    }

    // Read Factory calibration
    if (result == InputDriverResult::Success && !has_user_calibration)
    {
        result = ReadSPI(Joycon_SpiAddress::FACT_LEFT_DATA, spi_calibration);
    }

    if (result == InputDriverResult::Success)
    {
        calibration.x.center = GetXAxisCalibrationValue(spi_calibration.center);
        calibration.y.center = GetYAxisCalibrationValue(spi_calibration.center);
        calibration.x.min = GetXAxisCalibrationValue(spi_calibration.min);
        calibration.y.min = GetYAxisCalibrationValue(spi_calibration.min);
        calibration.x.max = GetXAxisCalibrationValue(spi_calibration.max);
        calibration.y.max = GetYAxisCalibrationValue(spi_calibration.max);
    }

    // Set a valid default calibration if data is missing
    ValidateCalibration(calibration);

    return result;
}

InputDriverResult Joycon_CalibrationProtocol::GetRightStickCalibration(Joycon_StickCalibration & calibration)
{
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};
    Joycon_RightStickSpiCalibration spi_calibration{};
    bool has_user_calibration = false;
    calibration = {};

    if (result == InputDriverResult::Success)
    {
        result = HasUserCalibration(Joycon_SpiAddress::USER_RIGHT_MAGIC, has_user_calibration);
    }

    // Read User defined calibration
    if (result == InputDriverResult::Success && has_user_calibration)
    {
        result = ReadSPI(Joycon_SpiAddress::USER_RIGHT_DATA, spi_calibration);
    }

    // Read Factory calibration
    if (result == InputDriverResult::Success && !has_user_calibration)
    {
        result = ReadSPI(Joycon_SpiAddress::FACT_RIGHT_DATA, spi_calibration);
    }

    if (result == InputDriverResult::Success)
    {
        calibration.x.center = GetXAxisCalibrationValue(spi_calibration.center);
        calibration.y.center = GetYAxisCalibrationValue(spi_calibration.center);
        calibration.x.min = GetXAxisCalibrationValue(spi_calibration.min);
        calibration.y.min = GetYAxisCalibrationValue(spi_calibration.min);
        calibration.x.max = GetXAxisCalibrationValue(spi_calibration.max);
        calibration.y.max = GetYAxisCalibrationValue(spi_calibration.max);
    }

    // Set a valid default calibration if data is missing
    ValidateCalibration(calibration);

    return result;
}

InputDriverResult Joycon_CalibrationProtocol::GetImuCalibration(Joycon_MotionCalibration & calibration)
{
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};
    Joycon_ImuSpiCalibration spi_calibration{};
    bool has_user_calibration = false;
    calibration = {};

    if (result == InputDriverResult::Success)
    {
        result = HasUserCalibration(Joycon_SpiAddress::USER_IMU_MAGIC, has_user_calibration);
    }

    // Read User defined calibration
    if (result == InputDriverResult::Success && has_user_calibration)
    {
        result = ReadSPI(Joycon_SpiAddress::USER_IMU_DATA, spi_calibration);
    }

    // Read Factory calibration
    if (result == InputDriverResult::Success && !has_user_calibration)
    {
        result = ReadSPI(Joycon_SpiAddress::FACT_IMU_DATA, spi_calibration);
    }

    if (result == InputDriverResult::Success)
    {
        calibration.accelerometer[0].offset = spi_calibration.accelerometer_offset[0];
        calibration.accelerometer[1].offset = spi_calibration.accelerometer_offset[1];
        calibration.accelerometer[2].offset = spi_calibration.accelerometer_offset[2];

        calibration.accelerometer[0].scale = spi_calibration.accelerometer_scale[0];
        calibration.accelerometer[1].scale = spi_calibration.accelerometer_scale[1];
        calibration.accelerometer[2].scale = spi_calibration.accelerometer_scale[2];

        calibration.gyro[0].offset = spi_calibration.gyroscope_offset[0];
        calibration.gyro[1].offset = spi_calibration.gyroscope_offset[1];
        calibration.gyro[2].offset = spi_calibration.gyroscope_offset[2];

        calibration.gyro[0].scale = spi_calibration.gyroscope_scale[0];
        calibration.gyro[1].scale = spi_calibration.gyroscope_scale[1];
        calibration.gyro[2].scale = spi_calibration.gyroscope_scale[2];
    }

    ValidateCalibration(calibration);

    return result;
}

InputDriverResult Joycon_CalibrationProtocol::GetRingCalibration(Joycon_RingCalibration & calibration, s16 current_value)
{
    constexpr s16 JOYCON_DEFAULT_RING_RANGE{800};

    // TODO: Get default calibration form ring itself
    if (m_ringDataMax == 0 && m_ringDataMin == 0)
    {
        m_ringDataMax = current_value + JOYCON_DEFAULT_RING_RANGE;
        m_ringDataMin = current_value - JOYCON_DEFAULT_RING_RANGE;
        m_ringDataDefault = current_value;
    }
    m_ringDataMax = std::max(m_ringDataMax, current_value);
    m_ringDataMin = std::min(m_ringDataMin, current_value);
    calibration = {
        .default_value = m_ringDataDefault,
        .max_value = m_ringDataMax,
        .min_value = m_ringDataMin,
    };
    return InputDriverResult::Success;
}

InputDriverResult Joycon_CalibrationProtocol::HasUserCalibration(Joycon_SpiAddress address, bool & has_user_calibration)
{
    Joycon_MagicSpiCalibration spi_magic{};
    const InputDriverResult result{ReadSPI(address, spi_magic)};
    has_user_calibration = false;
    if (result == InputDriverResult::Success)
    {
        has_user_calibration = spi_magic.first == Joycon_CalibrationMagic::USR_MAGIC_0 && spi_magic.second == Joycon_CalibrationMagic::USR_MAGIC_1;
    }
    return result;
}

u16 Joycon_CalibrationProtocol::GetXAxisCalibrationValue(std::span<u8> block) const
{
    return static_cast<u16>(((block[1] & 0x0F) << 8) | block[0]);
}

u16 Joycon_CalibrationProtocol::GetYAxisCalibrationValue(std::span<u8> block) const
{
    return static_cast<u16>((block[2] << 4) | (block[1] >> 4));
}

void Joycon_CalibrationProtocol::ValidateCalibration(Joycon_StickCalibration & calibration)
{
    constexpr u16 JOYCON_DEFAULT_STICK_CENTER{0x800};
    constexpr u16 JOYCON_DEFAULT_STICK_RANGE{0x6cc};

    calibration.x.center = ValidateValue(calibration.x.center, JOYCON_DEFAULT_STICK_CENTER);
    calibration.x.max = ValidateValue(calibration.x.max, JOYCON_DEFAULT_STICK_RANGE);
    calibration.x.min = ValidateValue(calibration.x.min, JOYCON_DEFAULT_STICK_RANGE);

    calibration.y.center = ValidateValue(calibration.y.center, JOYCON_DEFAULT_STICK_CENTER);
    calibration.y.max = ValidateValue(calibration.y.max, JOYCON_DEFAULT_STICK_RANGE);
    calibration.y.min = ValidateValue(calibration.y.min, JOYCON_DEFAULT_STICK_RANGE);
}

void Joycon_CalibrationProtocol::ValidateCalibration(Joycon_MotionCalibration & calibration)
{
    constexpr s16 JOYCON_DEFAULT_ACCELEROMETER_SCALE{0x4000};
    constexpr s16 JOYCON_DEFAULT_GYRO_SCALE{0x3be7};
    constexpr s16 JOYCON_DEFAULT_MOTION_OFFSET{0};

    for (Joycon_MotionSensorCalibration & sensor : calibration.accelerometer)
    {
        sensor.scale = ValidateValue(sensor.scale, JOYCON_DEFAULT_ACCELEROMETER_SCALE);
        sensor.offset = ValidateValue(sensor.offset, JOYCON_DEFAULT_MOTION_OFFSET);
    }
    for (Joycon_MotionSensorCalibration & sensor : calibration.gyro)
    {
        sensor.scale = ValidateValue(sensor.scale, JOYCON_DEFAULT_GYRO_SCALE);
        sensor.offset = ValidateValue(sensor.offset, JOYCON_DEFAULT_MOTION_OFFSET);
    }
}

u16 Joycon_CalibrationProtocol::ValidateValue(u16 value, u16 default_value) const
{
    if (value == 0)
    {
        return default_value;
    }
    if (value == 0xFFF)
    {
        return default_value;
    }
    return value;
}

s16 Joycon_CalibrationProtocol::ValidateValue(s16 value, s16 default_value) const
{
    if (value == 0)
    {
        return default_value;
    }
    if (value == 0xFFF)
    {
        return default_value;
    }
    return value;
}
