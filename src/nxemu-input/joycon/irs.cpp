// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "joycon/irs.h"
#include "device_interface.h"
#include "yuzu_common/logging/log.h"

Joycon_IrsProtocol::Joycon_IrsProtocol(std::shared_ptr<JoyconHandle> handle) :
    JoyconCommonProtocol(std::move(handle))
{
}

InputDriverResult Joycon_IrsProtocol::EnableIrs()
{
    LOG_INFO(Input, "Enable IRS");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};

    if (result == InputDriverResult::Success)
    {
        result = SetReportMode(Joycon_ReportMode::NFC_IR_MODE_60HZ);
    }
    if (result == InputDriverResult::Success)
    {
        result = EnableMCU(true);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitSetMCUMode(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUMode::Standby);
    }
    if (result == InputDriverResult::Success)
    {
        const Joycon_MCUConfig config{
            .command = Joycon_MCUCommand::ConfigureMCU,
            .sub_command = Joycon_MCUSubCommand::SetMCUMode,
            .mode = Joycon_MCUMode::IR,
            .crc = {},
        };

        result = ConfigureMCU(config);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitSetMCUMode(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUMode::IR);
    }
    if (result == InputDriverResult::Success)
    {
        result = ConfigureIrs();
    }
    if (result == InputDriverResult::Success)
    {
        result = WriteRegistersStep1();
    }
    if (result == InputDriverResult::Success)
    {
        result = WriteRegistersStep2();
    }

    m_isEnabled = true;

    return result;
}

InputDriverResult Joycon_IrsProtocol::DisableIrs()
{
    LOG_DEBUG(Input, "Disable IRS");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};

    if (result == InputDriverResult::Success)
    {
        result = EnableMCU(false);
    }

    m_isEnabled = false;

    return result;
}

InputDriverResult Joycon_IrsProtocol::SetIrsConfig(Joycon_IrsMode mode, Joycon_IrsResolution format)
{
    m_irsMode = mode;
    switch (format)
    {
    case Joycon_IrsResolution::Size320x240:
        m_resolutionCode = Joycon_IrsResolutionCode::Size320x240;
        m_fragments = Joycon_IrsFragments::Size320x240;
        m_resolution = Joycon_IrsResolution::Size320x240;
        break;
    case Joycon_IrsResolution::Size160x120:
        m_resolutionCode = Joycon_IrsResolutionCode::Size160x120;
        m_fragments = Joycon_IrsFragments::Size160x120;
        m_resolution = Joycon_IrsResolution::Size160x120;
        break;
    case Joycon_IrsResolution::Size80x60:
        m_resolutionCode = Joycon_IrsResolutionCode::Size80x60;
        m_fragments = Joycon_IrsFragments::Size80x60;
        m_resolution = Joycon_IrsResolution::Size80x60;
        break;
    case Joycon_IrsResolution::Size20x15:
        m_resolutionCode = Joycon_IrsResolutionCode::Size20x15;
        m_fragments = Joycon_IrsFragments::Size20x15;
        m_resolution = Joycon_IrsResolution::Size20x15;
        break;
    case Joycon_IrsResolution::Size40x30:
    default:
        m_resolutionCode = Joycon_IrsResolutionCode::Size40x30;
        m_fragments = Joycon_IrsFragments::Size40x30;
        m_resolution = Joycon_IrsResolution::Size40x30;
        break;
    }

    if (m_isEnabled)
    {
        DisableIrs();
        return EnableIrs();
    }

    return InputDriverResult::Success;
}

InputDriverResult Joycon_IrsProtocol::RequestImage(std::span<uint8_t> buffer)
{
    const uint8_t next_packet_fragment = static_cast<uint8_t>((m_packetFragment + 1) % (static_cast<uint8_t>(m_fragments) + 1));

    if (buffer[0] == 0x31 && buffer[49] == 0x03)
    {
        uint8_t new_packet_fragment = buffer[52];
        if (new_packet_fragment == next_packet_fragment)
        {
            m_packetFragment = next_packet_fragment;
            memcpy(m_bufImage.data() + (300 * m_packetFragment), buffer.data() + 59, 300);

            return RequestFrame(m_packetFragment);
        }

        if (new_packet_fragment == m_packetFragment)
        {
            return RequestFrame(m_packetFragment);
        }

        return ResendFrame(next_packet_fragment);
    }

    return RequestFrame(m_packetFragment);
}

InputDriverResult Joycon_IrsProtocol::ConfigureIrs()
{
    LOG_DEBUG(Input, "Configure IRS");
    constexpr std::size_t JOYCON_IRS_MAX_TRIES = 28;
    Joycon_SubCommandResponse output{};
    std::size_t tries = 0;

    const Joycon_IrsConfigure irs_configuration{
        .command = Joycon_MCUCommand::ConfigureIR,
        .sub_command = Joycon_MCUSubCommand::SetDeviceMode,
        .irs_mode = Joycon_IrsMode::ImageTransfer,
        .number_of_fragments = m_fragments,
        .mcu_major_version = 0x0500,
        .mcu_minor_version = 0x1800,
        .crc = {},
    };
    m_bufImage.resize((static_cast<uint8_t>(m_fragments) + 1) * 300);

    std::array<uint8_t, sizeof(Joycon_IrsConfigure)> request_data{};
    memcpy(request_data.data(), &irs_configuration, sizeof(Joycon_IrsConfigure));
    request_data[37] = CalculateMCU_CRC8(request_data.data() + 1, 36);
    do
    {
        const InputDriverResult result = SendSubCommand(Joycon_SubCommand::SET_MCU_CONFIG, request_data, output);

        if (result != InputDriverResult::Success)
        {
            return result;
        }
        if (tries++ >= JOYCON_IRS_MAX_TRIES)
        {
            return InputDriverResult::WrongReply;
        }
    } while (output.command_data[0] != 0x0b);

    return InputDriverResult::Success;
}

InputDriverResult Joycon_IrsProtocol::WriteRegistersStep1()
{
    LOG_DEBUG(Input, "WriteRegistersStep1");
    InputDriverResult result{InputDriverResult::Success};
    constexpr std::size_t JOYCON_IRS_MAX_TRIES = 28;
    Joycon_SubCommandResponse output{};
    std::size_t tries = 0;

    const Joycon_IrsWriteRegisters irs_registers{
        .command = Joycon_MCUCommand::ConfigureIR,
        .sub_command = Joycon_MCUSubCommand::WriteDeviceRegisters,
        .number_of_registers = 0x9,
        .registers =
            {
                Joycon_IrsRegister{Joycon_IrRegistersAddress::Resolution, static_cast<uint8_t>(m_resolutionCode)},
                {Joycon_IrRegistersAddress::ExposureLSB, static_cast<uint8_t>(m_exposure & 0xff)},
                {Joycon_IrRegistersAddress::ExposureMSB, static_cast<uint8_t>(m_exposure >> 8)},
                {Joycon_IrRegistersAddress::ExposureTime, 0x00},
                {Joycon_IrRegistersAddress::Leds, static_cast<uint8_t>(m_leds)},
                {Joycon_IrRegistersAddress::DigitalGainLSB, static_cast<uint8_t>((m_digitalGain & 0x0f) << 4)},
                {Joycon_IrRegistersAddress::DigitalGainMSB, static_cast<uint8_t>((m_digitalGain & 0xf0) >> 4)},
                {Joycon_IrRegistersAddress::LedFilter, static_cast<uint8_t>(m_ledFilter)},
                {Joycon_IrRegistersAddress::WhitePixelThreshold, 0xc8},
            },
        .crc = {},
    };

    std::array<uint8_t, sizeof(Joycon_IrsWriteRegisters)> request_data{};
    memcpy(request_data.data(), &irs_registers, sizeof(Joycon_IrsWriteRegisters));
    request_data[37] = CalculateMCU_CRC8(request_data.data() + 1, 36);

    std::array<uint8_t, 38> mcu_request{0x02};
    mcu_request[36] = CalculateMCU_CRC8(mcu_request.data(), 36);
    mcu_request[37] = 0xFF;

    if (result != InputDriverResult::Success)
    {
        return result;
    }

    do
    {
        result = SendSubCommand(Joycon_SubCommand::SET_MCU_CONFIG, request_data, output);

        if (result == InputDriverResult::Success && tries == 0)
        {
            result = SendMCUCommand(Joycon_SubCommand::SET_REPORT_MODE, mcu_request);
        }
        if (result == InputDriverResult::Success && tries == 0)
        {
            GetSubCommandResponse(Joycon_SubCommand::SET_MCU_CONFIG, output);
        }

        if (result != InputDriverResult::Success)
        {
            return result;
        }
        if (tries++ >= JOYCON_IRS_MAX_TRIES)
        {
            return InputDriverResult::WrongReply;
        }
    } while (!(output.command_data[0] == 0x13 && output.command_data[2] == 0x07) &&
             output.command_data[0] != 0x23);

    return InputDriverResult::Success;
}

InputDriverResult Joycon_IrsProtocol::WriteRegistersStep2()
{
    LOG_DEBUG(Input, "WriteRegistersStep2");
    constexpr std::size_t JOYCON_IRS_MAX_TRIES = 28;
    Joycon_SubCommandResponse output{};
    std::size_t tries = 0;

    const Joycon_IrsWriteRegisters irs_registers{
        .command = Joycon_MCUCommand::ConfigureIR,
        .sub_command = Joycon_MCUSubCommand::WriteDeviceRegisters,
        .number_of_registers = 0x8,
        .registers =
            {
                Joycon_IrsRegister{Joycon_IrRegistersAddress::LedIntensityMSB,
                                   static_cast<uint8_t>(m_ledIntensity >> 8)},
                {Joycon_IrRegistersAddress::LedIntensityLSB, static_cast<uint8_t>(m_ledIntensity & 0xff)},
                {Joycon_IrRegistersAddress::ImageFlip, static_cast<uint8_t>(m_imageFlip)},
                {Joycon_IrRegistersAddress::DenoiseSmoothing, static_cast<uint8_t>((m_denoise >> 16) & 0xff)},
                {Joycon_IrRegistersAddress::DenoiseEdge, static_cast<uint8_t>((m_denoise >> 8) & 0xff)},
                {Joycon_IrRegistersAddress::DenoiseColor, static_cast<uint8_t>(m_denoise & 0xff)},
                {Joycon_IrRegistersAddress::UpdateTime, 0x2d},
                {Joycon_IrRegistersAddress::FinalizeConfig, 0x01},
            },
        .crc = {},
    };

    std::array<uint8_t, sizeof(Joycon_IrsWriteRegisters)> request_data{};
    memcpy(request_data.data(), &irs_registers, sizeof(Joycon_IrsWriteRegisters));
    request_data[37] = CalculateMCU_CRC8(request_data.data() + 1, 36);
    do
    {
        const InputDriverResult result = SendSubCommand(Joycon_SubCommand::SET_MCU_CONFIG, request_data, output);

        if (result != InputDriverResult::Success)
        {
            return result;
        }
        if (tries++ >= JOYCON_IRS_MAX_TRIES)
        {
            return InputDriverResult::WrongReply;
        }
    } while (output.command_data[0] != 0x13 && output.command_data[0] != 0x23);

    return InputDriverResult::Success;
}

InputDriverResult Joycon_IrsProtocol::RequestFrame(uint8_t frame)
{
    std::array<uint8_t, 38> mcu_request{};
    mcu_request[3] = frame;
    mcu_request[36] = CalculateMCU_CRC8(mcu_request.data(), 36);
    mcu_request[37] = 0xFF;
    return SendMCUCommand(Joycon_SubCommand::SET_REPORT_MODE, mcu_request);
}

InputDriverResult Joycon_IrsProtocol::ResendFrame(uint8_t frame)
{
    std::array<uint8_t, 38> mcu_request{};
    mcu_request[1] = 0x1;
    mcu_request[2] = frame;
    mcu_request[3] = 0x0;
    mcu_request[36] = CalculateMCU_CRC8(mcu_request.data(), 36);
    mcu_request[37] = 0xFF;
    return SendMCUCommand(Joycon_SubCommand::SET_REPORT_MODE, mcu_request);
}

std::vector<uint8_t> Joycon_IrsProtocol::GetImage() const
{
    return m_bufImage;
}

Joycon_IrsResolution Joycon_IrsProtocol::GetIrsFormat() const
{
    return m_resolution;
}

bool Joycon_IrsProtocol::IsEnabled() const
{
    return m_isEnabled;
}
