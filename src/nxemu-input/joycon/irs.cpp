// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "joycon/irs.h"
#include "input.h"
#include "yuzu_common/logging/log.h"

Joycon_IrsProtocol::Joycon_IrsProtocol(std::shared_ptr<JoyconHandle> handle) :
    JoyconCommonProtocol(std::move(handle))
{
}

Common::Input::DriverResult Joycon_IrsProtocol::EnableIrs()
{
    LOG_INFO(Input, "Enable IRS");
    Joycon_ScopedSetBlocking sb(this);
    Common::Input::DriverResult result{Common::Input::DriverResult::Success};

    if (result == Common::Input::DriverResult::Success)
    {
        result = SetReportMode(Joycon_ReportMode::NFC_IR_MODE_60HZ);
    }
    if (result == Common::Input::DriverResult::Success)
    {
        result = EnableMCU(true);
    }
    if (result == Common::Input::DriverResult::Success)
    {
        result = WaitSetMCUMode(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUMode::Standby);
    }
    if (result == Common::Input::DriverResult::Success)
    {
        const Joycon_MCUConfig config{
            .command = Joycon_MCUCommand::ConfigureMCU,
            .sub_command = Joycon_MCUSubCommand::SetMCUMode,
            .mode = Joycon_MCUMode::IR,
            .crc = {},
        };

        result = ConfigureMCU(config);
    }
    if (result == Common::Input::DriverResult::Success)
    {
        result = WaitSetMCUMode(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUMode::IR);
    }
    if (result == Common::Input::DriverResult::Success)
    {
        result = ConfigureIrs();
    }
    if (result == Common::Input::DriverResult::Success)
    {
        result = WriteRegistersStep1();
    }
    if (result == Common::Input::DriverResult::Success)
    {
        result = WriteRegistersStep2();
    }

    is_enabled = true;

    return result;
}

Common::Input::DriverResult Joycon_IrsProtocol::DisableIrs()
{
    LOG_DEBUG(Input, "Disable IRS");
    Joycon_ScopedSetBlocking sb(this);
    Common::Input::DriverResult result{Common::Input::DriverResult::Success};

    if (result == Common::Input::DriverResult::Success)
    {
        result = EnableMCU(false);
    }

    is_enabled = false;

    return result;
}

Common::Input::DriverResult Joycon_IrsProtocol::SetIrsConfig(Joycon_IrsMode mode, Joycon_IrsResolution format)
{
    irs_mode = mode;
    switch (format)
    {
    case Joycon_IrsResolution::Size320x240:
        resolution_code = Joycon_IrsResolutionCode::Size320x240;
        fragments = Joycon_IrsFragments::Size320x240;
        resolution = Joycon_IrsResolution::Size320x240;
        break;
    case Joycon_IrsResolution::Size160x120:
        resolution_code = Joycon_IrsResolutionCode::Size160x120;
        fragments = Joycon_IrsFragments::Size160x120;
        resolution = Joycon_IrsResolution::Size160x120;
        break;
    case Joycon_IrsResolution::Size80x60:
        resolution_code = Joycon_IrsResolutionCode::Size80x60;
        fragments = Joycon_IrsFragments::Size80x60;
        resolution = Joycon_IrsResolution::Size80x60;
        break;
    case Joycon_IrsResolution::Size20x15:
        resolution_code = Joycon_IrsResolutionCode::Size20x15;
        fragments = Joycon_IrsFragments::Size20x15;
        resolution = Joycon_IrsResolution::Size20x15;
        break;
    case Joycon_IrsResolution::Size40x30:
    default:
        resolution_code = Joycon_IrsResolutionCode::Size40x30;
        fragments = Joycon_IrsFragments::Size40x30;
        resolution = Joycon_IrsResolution::Size40x30;
        break;
    }

    // Restart feature
    if (is_enabled)
    {
        DisableIrs();
        return EnableIrs();
    }

    return Common::Input::DriverResult::Success;
}

Common::Input::DriverResult Joycon_IrsProtocol::RequestImage(std::span<u8> buffer)
{
    const u8 next_packet_fragment = static_cast<u8>((packet_fragment + 1) % (static_cast<u8>(fragments) + 1));

    if (buffer[0] == 0x31 && buffer[49] == 0x03)
    {
        u8 new_packet_fragment = buffer[52];
        if (new_packet_fragment == next_packet_fragment)
        {
            packet_fragment = next_packet_fragment;
            memcpy(buf_image.data() + (300 * packet_fragment), buffer.data() + 59, 300);

            return RequestFrame(packet_fragment);
        }

        if (new_packet_fragment == packet_fragment)
        {
            return RequestFrame(packet_fragment);
        }

        return ResendFrame(next_packet_fragment);
    }

    return RequestFrame(packet_fragment);
}

Common::Input::DriverResult Joycon_IrsProtocol::ConfigureIrs()
{
    LOG_DEBUG(Input, "Configure IRS");
    constexpr std::size_t max_tries = 28;
    Joycon_SubCommandResponse output{};
    std::size_t tries = 0;

    const Joycon_IrsConfigure irs_configuration{
        .command = Joycon_MCUCommand::ConfigureIR,
        .sub_command = Joycon_MCUSubCommand::SetDeviceMode,
        .irs_mode = Joycon_IrsMode::ImageTransfer,
        .number_of_fragments = fragments,
        .mcu_major_version = 0x0500,
        .mcu_minor_version = 0x1800,
        .crc = {},
    };
    buf_image.resize((static_cast<u8>(fragments) + 1) * 300);

    std::array<u8, sizeof(Joycon_IrsConfigure)> request_data{};
    memcpy(request_data.data(), &irs_configuration, sizeof(Joycon_IrsConfigure));
    request_data[37] = CalculateMCU_CRC8(request_data.data() + 1, 36);
    do
    {
        const auto result = SendSubCommand(Joycon_SubCommand::SET_MCU_CONFIG, request_data, output);

        if (result != Common::Input::DriverResult::Success)
        {
            return result;
        }
        if (tries++ >= max_tries)
        {
            return Common::Input::DriverResult::WrongReply;
        }
    } while (output.command_data[0] != 0x0b);

    return Common::Input::DriverResult::Success;
}

Common::Input::DriverResult Joycon_IrsProtocol::WriteRegistersStep1()
{
    LOG_DEBUG(Input, "WriteRegistersStep1");
    Common::Input::DriverResult result{Common::Input::DriverResult::Success};
    constexpr std::size_t max_tries = 28;
    Joycon_SubCommandResponse output{};
    std::size_t tries = 0;

    const Joycon_IrsWriteRegisters irs_registers{
        .command = Joycon_MCUCommand::ConfigureIR,
        .sub_command = Joycon_MCUSubCommand::WriteDeviceRegisters,
        .number_of_registers = 0x9,
        .registers =
            {
                Joycon_IrsRegister{Joycon_IrRegistersAddress::Resolution, static_cast<u8>(resolution_code)},
                {Joycon_IrRegistersAddress::ExposureLSB, static_cast<u8>(exposure & 0xff)},
                {Joycon_IrRegistersAddress::ExposureMSB, static_cast<u8>(exposure >> 8)},
                {Joycon_IrRegistersAddress::ExposureTime, 0x00},
                {Joycon_IrRegistersAddress::Leds, static_cast<u8>(leds)},
                {Joycon_IrRegistersAddress::DigitalGainLSB, static_cast<u8>((digital_gain & 0x0f) << 4)},
                {Joycon_IrRegistersAddress::DigitalGainMSB, static_cast<u8>((digital_gain & 0xf0) >> 4)},
                {Joycon_IrRegistersAddress::LedFilter, static_cast<u8>(led_filter)},
                {Joycon_IrRegistersAddress::WhitePixelThreshold, 0xc8},
            },
        .crc = {},
    };

    std::array<u8, sizeof(Joycon_IrsWriteRegisters)> request_data{};
    memcpy(request_data.data(), &irs_registers, sizeof(Joycon_IrsWriteRegisters));
    request_data[37] = CalculateMCU_CRC8(request_data.data() + 1, 36);

    std::array<u8, 38> mcu_request{0x02};
    mcu_request[36] = CalculateMCU_CRC8(mcu_request.data(), 36);
    mcu_request[37] = 0xFF;

    if (result != Common::Input::DriverResult::Success)
    {
        return result;
    }

    do
    {
        result = SendSubCommand(Joycon_SubCommand::SET_MCU_CONFIG, request_data, output);

        // First time we need to set the report mode
        if (result == Common::Input::DriverResult::Success && tries == 0)
        {
            result = SendMCUCommand(Joycon_SubCommand::SET_REPORT_MODE, mcu_request);
        }
        if (result == Common::Input::DriverResult::Success && tries == 0)
        {
            GetSubCommandResponse(Joycon_SubCommand::SET_MCU_CONFIG, output);
        }

        if (result != Common::Input::DriverResult::Success)
        {
            return result;
        }
        if (tries++ >= max_tries)
        {
            return Common::Input::DriverResult::WrongReply;
        }
    } while (!(output.command_data[0] == 0x13 && output.command_data[2] == 0x07) &&
             output.command_data[0] != 0x23);

    return Common::Input::DriverResult::Success;
}

Common::Input::DriverResult Joycon_IrsProtocol::WriteRegistersStep2()
{
    LOG_DEBUG(Input, "WriteRegistersStep2");
    constexpr std::size_t max_tries = 28;
    Joycon_SubCommandResponse output{};
    std::size_t tries = 0;

    const Joycon_IrsWriteRegisters irs_registers{
        .command = Joycon_MCUCommand::ConfigureIR,
        .sub_command = Joycon_MCUSubCommand::WriteDeviceRegisters,
        .number_of_registers = 0x8,
        .registers =
            {
                Joycon_IrsRegister{Joycon_IrRegistersAddress::LedIntensityMSB,
                                   static_cast<u8>(led_intensity >> 8)},
                {Joycon_IrRegistersAddress::LedIntensityLSB, static_cast<u8>(led_intensity & 0xff)},
                {Joycon_IrRegistersAddress::ImageFlip, static_cast<u8>(image_flip)},
                {Joycon_IrRegistersAddress::DenoiseSmoothing, static_cast<u8>((denoise >> 16) & 0xff)},
                {Joycon_IrRegistersAddress::DenoiseEdge, static_cast<u8>((denoise >> 8) & 0xff)},
                {Joycon_IrRegistersAddress::DenoiseColor, static_cast<u8>(denoise & 0xff)},
                {Joycon_IrRegistersAddress::UpdateTime, 0x2d},
                {Joycon_IrRegistersAddress::FinalizeConfig, 0x01},
            },
        .crc = {},
    };

    std::array<u8, sizeof(Joycon_IrsWriteRegisters)> request_data{};
    memcpy(request_data.data(), &irs_registers, sizeof(Joycon_IrsWriteRegisters));
    request_data[37] = CalculateMCU_CRC8(request_data.data() + 1, 36);
    do
    {
        const auto result = SendSubCommand(Joycon_SubCommand::SET_MCU_CONFIG, request_data, output);

        if (result != Common::Input::DriverResult::Success)
        {
            return result;
        }
        if (tries++ >= max_tries)
        {
            return Common::Input::DriverResult::WrongReply;
        }
    } while (output.command_data[0] != 0x13 && output.command_data[0] != 0x23);

    return Common::Input::DriverResult::Success;
}

Common::Input::DriverResult Joycon_IrsProtocol::RequestFrame(u8 frame)
{
    std::array<u8, 38> mcu_request{};
    mcu_request[3] = frame;
    mcu_request[36] = CalculateMCU_CRC8(mcu_request.data(), 36);
    mcu_request[37] = 0xFF;
    return SendMCUCommand(Joycon_SubCommand::SET_REPORT_MODE, mcu_request);
}

Common::Input::DriverResult Joycon_IrsProtocol::ResendFrame(u8 frame)
{
    std::array<u8, 38> mcu_request{};
    mcu_request[1] = 0x1;
    mcu_request[2] = frame;
    mcu_request[3] = 0x0;
    mcu_request[36] = CalculateMCU_CRC8(mcu_request.data(), 36);
    mcu_request[37] = 0xFF;
    return SendMCUCommand(Joycon_SubCommand::SET_REPORT_MODE, mcu_request);
}

std::vector<u8> Joycon_IrsProtocol::GetImage() const
{
    return buf_image;
}

Joycon_IrsResolution Joycon_IrsProtocol::GetIrsFormat() const
{
    return resolution;
}

bool Joycon_IrsProtocol::IsEnabled() const
{
    return is_enabled;
}
