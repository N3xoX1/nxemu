// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "joycon/common_protocol.h"
#include "device_interface.h"
#include "yuzu_common/logging/log.h"

JoyconCommonProtocol::JoyconCommonProtocol(std::shared_ptr<JoyconHandle> hidapi_handle_) :
    m_hidapiHandle{std::move(hidapi_handle_)}
{
}

uint8_t JoyconCommonProtocol::GetCounter()
{
    m_hidapiHandle->packet_counter = (m_hidapiHandle->packet_counter + 1) & 0x0F;
    return m_hidapiHandle->packet_counter;
}

void JoyconCommonProtocol::SetBlocking()
{
    SDL_hid_set_nonblocking(m_hidapiHandle->handle, 0);
}

void JoyconCommonProtocol::SetNonBlocking()
{
    SDL_hid_set_nonblocking(m_hidapiHandle->handle, 1);
}

InputDriverResult JoyconCommonProtocol::GetDeviceType(Joycon_ControllerType & controller_type)
{
    const InputDriverResult result = ReadSPI(Joycon_SpiAddress::DEVICE_TYPE, controller_type);

    if (result == InputDriverResult::Success)
    {
        // Third-party Pro Controllers report no type
        if (controller_type == Joycon_ControllerType::None)
        {
            controller_type = Joycon_ControllerType::Pro;
        }
    }

    return result;
}

InputDriverResult JoyconCommonProtocol::CheckDeviceAccess(SDL_hid_device_info * device_info)
{
    Joycon_ControllerType controller_type{Joycon_ControllerType::None};
    const InputDriverResult result = GetDeviceType(controller_type);

    if (result != InputDriverResult::Success || controller_type == Joycon_ControllerType::None)
    {
        return InputDriverResult::UnsupportedControllerType;
    }

    m_hidapiHandle->handle = SDL_hid_open(device_info->vendor_id, device_info->product_id, device_info->serial_number);

    if (!m_hidapiHandle->handle)
    {
        LOG_ERROR(Input, "Yuzu can't gain access to this device: ID {:04X}:{:04X}.", device_info->vendor_id, device_info->product_id);
        return InputDriverResult::HandleInUse;
    }

    SetNonBlocking();
    return InputDriverResult::Success;
}

InputDriverResult JoyconCommonProtocol::SetReportMode(Joycon_ReportMode report_mode)
{
    const std::array<uint8_t, 1> buffer{static_cast<uint8_t>(report_mode)};
    return SendSubCommand(Joycon_SubCommand::SET_REPORT_MODE, buffer);
}

InputDriverResult JoyconCommonProtocol::SendRawData(std::span<const uint8_t> buffer)
{
    const int result = SDL_hid_write(m_hidapiHandle->handle, buffer.data(), buffer.size());

    if (result == -1)
    {
        return InputDriverResult::ErrorWritingData;
    }

    return InputDriverResult::Success;
}

InputDriverResult JoyconCommonProtocol::GetSubCommandResponse(Joycon_SubCommand sc, Joycon_SubCommandResponse & output)
{
    constexpr int JOYCON_SUBCOMMAND_READ_TIMEOUT_MS = 66;
    constexpr int JOYCON_SUBCOMMAND_MAX_TRIES = 10;
    int tries = 0;

    do
    {
        int result = SDL_hid_read_timeout(m_hidapiHandle->handle, reinterpret_cast<uint8_t *>(&output), sizeof(Joycon_SubCommandResponse), JOYCON_SUBCOMMAND_READ_TIMEOUT_MS);

        if (result < 1)
        {
            LOG_ERROR(Input, "No response from joycon");
        }
        if (tries++ > JOYCON_SUBCOMMAND_MAX_TRIES)
        {
            return InputDriverResult::Timeout;
        }
    } while (output.input_report.report_mode != Joycon_ReportMode::SUBCMD_REPLY &&
             output.sub_command != sc);

    return InputDriverResult::Success;
}

InputDriverResult JoyconCommonProtocol::SendSubCommand(Joycon_SubCommand sc, std::span<const uint8_t> buffer, Joycon_SubCommandResponse & output)
{
    Joycon_SubCommandPacket packet{
        .output_report = Joycon_OutputReport::RUMBLE_AND_SUBCMD,
        .packet_counter = GetCounter(),
        .sub_command = sc,
        .command_data = {},
    };

    if (buffer.size() > packet.command_data.size())
    {
        return InputDriverResult::InvalidParameters;
    }

    memcpy(packet.command_data.data(), buffer.data(), buffer.size());

    InputDriverResult result = SendData(packet);

    if (result != InputDriverResult::Success)
    {
        return result;
    }

    return GetSubCommandResponse(sc, output);
}

InputDriverResult JoyconCommonProtocol::SendSubCommand(Joycon_SubCommand sc, std::span<const uint8_t> buffer)
{
    Joycon_SubCommandResponse output{};
    return SendSubCommand(sc, buffer, output);
}

InputDriverResult JoyconCommonProtocol::SendMCUCommand(Joycon_SubCommand sc, std::span<const uint8_t> buffer)
{
    Joycon_SubCommandPacket packet{
        .output_report = Joycon_OutputReport::MCU_DATA,
        .packet_counter = GetCounter(),
        .sub_command = sc,
        .command_data = {},
    };

    if (buffer.size() > packet.command_data.size())
    {
        return InputDriverResult::InvalidParameters;
    }

    memcpy(packet.command_data.data(), buffer.data(), buffer.size());

    return SendData(packet);
}

InputDriverResult JoyconCommonProtocol::SendVibrationReport(std::span<const uint8_t> buffer)
{
    Joycon_VibrationPacket packet{
        .output_report = Joycon_OutputReport::RUMBLE_ONLY,
        .packet_counter = GetCounter(),
        .vibration_data = {},
    };

    if (buffer.size() > packet.vibration_data.size())
    {
        return InputDriverResult::InvalidParameters;
    }

    memcpy(packet.vibration_data.data(), buffer.data(), buffer.size());

    return SendData(packet);
}

InputDriverResult JoyconCommonProtocol::ReadRawSPI(Joycon_SpiAddress addr, std::span<uint8_t> output)
{
    constexpr std::size_t JOYCON_SPI_READ_HEADER_SIZE = 5;
    constexpr std::size_t JOYCON_SPI_READ_MAX_TRIES = 5;
    std::size_t tries = 0;
    Joycon_SubCommandResponse response{};
    std::array<uint8_t, sizeof(Joycon_ReadSpiPacket)> buffer{};
    const Joycon_ReadSpiPacket packet_data{
        .spi_address = addr,
        .size = static_cast<uint8_t>(output.size()),
    };

    memcpy(buffer.data(), &packet_data, sizeof(Joycon_ReadSpiPacket));
    do
    {
        const InputDriverResult result = SendSubCommand(Joycon_SubCommand::SPI_FLASH_READ, buffer, response);
        if (result != InputDriverResult::Success)
        {
            return result;
        }

        if (tries++ > JOYCON_SPI_READ_MAX_TRIES)
        {
            return InputDriverResult::Timeout;
        }
    } while (response.spi_address != addr);

    if (response.command_data.size() < packet_data.size + JOYCON_SPI_READ_HEADER_SIZE)
    {
        return InputDriverResult::WrongReply;
    }

    memcpy(output.data(), response.command_data.data() + JOYCON_SPI_READ_HEADER_SIZE, packet_data.size);
    return InputDriverResult::Success;
}

InputDriverResult JoyconCommonProtocol::EnableMCU(bool enable)
{
    const std::array<uint8_t, 1> mcu_state{static_cast<uint8_t>(enable ? 1 : 0)};
    const InputDriverResult result = SendSubCommand(Joycon_SubCommand::SET_MCU_STATE, mcu_state);

    if (result != InputDriverResult::Success)
    {
        LOG_ERROR(Input, "Failed with error {}", result);
    }

    return result;
}

InputDriverResult JoyconCommonProtocol::ConfigureMCU(const Joycon_MCUConfig & config)
{
    LOG_DEBUG(Input, "ConfigureMCU");
    std::array<uint8_t, sizeof(Joycon_MCUConfig)> config_buffer;
    memcpy(config_buffer.data(), &config, sizeof(Joycon_MCUConfig));
    config_buffer[37] = CalculateMCU_CRC8(config_buffer.data() + 1, 36);

    const InputDriverResult result = SendSubCommand(Joycon_SubCommand::SET_MCU_CONFIG, config_buffer);

    if (result != InputDriverResult::Success)
    {
        LOG_ERROR(Input, "Failed with error {}", result);
    }

    return result;
}

InputDriverResult JoyconCommonProtocol::GetMCUDataResponse(Joycon_ReportMode report_mode, Joycon_MCUCommandResponse & output)
{
    constexpr int JOYCON_MCU_READ_TIMEOUT_MS = 200;
    constexpr int JOYCON_MCU_READ_MAX_TRIES = 9;
    int tries = 0;

    do
    {
        int result = SDL_hid_read_timeout(m_hidapiHandle->handle, reinterpret_cast<uint8_t *>(&output), sizeof(Joycon_MCUCommandResponse), JOYCON_MCU_READ_TIMEOUT_MS);

        if (result < 1)
        {
            LOG_ERROR(Input, "No response from joycon attempt {}", tries);
        }
        if (tries++ > JOYCON_MCU_READ_MAX_TRIES)
        {
            return InputDriverResult::Timeout;
        }
    } while (output.input_report.report_mode != report_mode ||
             output.mcu_report == Joycon_MCUReport::EmptyAwaitingCmd);

    return InputDriverResult::Success;
}

InputDriverResult JoyconCommonProtocol::SendMCUData(Joycon_ReportMode report_mode, Joycon_MCUSubCommand sc, std::span<const uint8_t> buffer, Joycon_MCUCommandResponse & output)
{
    Joycon_SubCommandPacket packet{
        .output_report = Joycon_OutputReport::MCU_DATA,
        .packet_counter = GetCounter(),
        .mcu_sub_command = sc,
        .command_data = {},
    };

    if (buffer.size() > packet.command_data.size())
    {
        return InputDriverResult::InvalidParameters;
    }

    memcpy(packet.command_data.data(), buffer.data(), buffer.size());

    InputDriverResult result = SendData(packet);

    if (result != InputDriverResult::Success)
    {
        return result;
    }

    result = GetMCUDataResponse(report_mode, output);

    return InputDriverResult::Success;
}

InputDriverResult JoyconCommonProtocol::WaitSetMCUMode(Joycon_ReportMode report_mode, Joycon_MCUMode mode)
{
    Joycon_MCUCommandResponse output{};
    constexpr std::size_t JOYCON_MCU_MODE_MAX_TRIES{16};
    std::size_t tries{};

    do
    {
        const InputDriverResult result = SendMCUData(report_mode, Joycon_MCUSubCommand::SetDeviceMode, {}, output);

        if (result != InputDriverResult::Success)
        {
            return result;
        }

        if (tries++ > JOYCON_MCU_MODE_MAX_TRIES)
        {
            return InputDriverResult::WrongReply;
        }
    } while (output.mcu_report != Joycon_MCUReport::StateReport ||
             output.mcu_data[6] != static_cast<uint8_t>(mode));

    return InputDriverResult::Success;
}

// crc-8-ccitt / polynomial 0x07 look up table
constexpr std::array<uint8_t, 256> JOYCON_MCU_CRC8_TABLE = {
    0x00, 0x07, 0x0E, 0x09, 0x1C, 0x1B, 0x12, 0x15, 0x38, 0x3F, 0x36, 0x31, 0x24, 0x23, 0x2A, 0x2D,
    0x70, 0x77, 0x7E, 0x79, 0x6C, 0x6B, 0x62, 0x65, 0x48, 0x4F, 0x46, 0x41, 0x54, 0x53, 0x5A, 0x5D,
    0xE0, 0xE7, 0xEE, 0xE9, 0xFC, 0xFB, 0xF2, 0xF5, 0xD8, 0xDF, 0xD6, 0xD1, 0xC4, 0xC3, 0xCA, 0xCD,
    0x90, 0x97, 0x9E, 0x99, 0x8C, 0x8B, 0x82, 0x85, 0xA8, 0xAF, 0xA6, 0xA1, 0xB4, 0xB3, 0xBA, 0xBD,
    0xC7, 0xC0, 0xC9, 0xCE, 0xDB, 0xDC, 0xD5, 0xD2, 0xFF, 0xF8, 0xF1, 0xF6, 0xE3, 0xE4, 0xED, 0xEA,
    0xB7, 0xB0, 0xB9, 0xBE, 0xAB, 0xAC, 0xA5, 0xA2, 0x8F, 0x88, 0x81, 0x86, 0x93, 0x94, 0x9D, 0x9A,
    0x27, 0x20, 0x29, 0x2E, 0x3B, 0x3C, 0x35, 0x32, 0x1F, 0x18, 0x11, 0x16, 0x03, 0x04, 0x0D, 0x0A,
    0x57, 0x50, 0x59, 0x5E, 0x4B, 0x4C, 0x45, 0x42, 0x6F, 0x68, 0x61, 0x66, 0x73, 0x74, 0x7D, 0x7A,
    0x89, 0x8E, 0x87, 0x80, 0x95, 0x92, 0x9B, 0x9C, 0xB1, 0xB6, 0xBF, 0xB8, 0xAD, 0xAA, 0xA3, 0xA4,
    0xF9, 0xFE, 0xF7, 0xF0, 0xE5, 0xE2, 0xEB, 0xEC, 0xC1, 0xC6, 0xCF, 0xC8, 0xDD, 0xDA, 0xD3, 0xD4,
    0x69, 0x6E, 0x67, 0x60, 0x75, 0x72, 0x7B, 0x7C, 0x51, 0x56, 0x5F, 0x58, 0x4D, 0x4A, 0x43, 0x44,
    0x19, 0x1E, 0x17, 0x10, 0x05, 0x02, 0x0B, 0x0C, 0x21, 0x26, 0x2F, 0x28, 0x3D, 0x3A, 0x33, 0x34,
    0x4E, 0x49, 0x40, 0x47, 0x52, 0x55, 0x5C, 0x5B, 0x76, 0x71, 0x78, 0x7F, 0x6A, 0x6D, 0x64, 0x63,
    0x3E, 0x39, 0x30, 0x37, 0x22, 0x25, 0x2C, 0x2B, 0x06, 0x01, 0x08, 0x0F, 0x1A, 0x1D, 0x14, 0x13,
    0xAE, 0xA9, 0xA0, 0xA7, 0xB2, 0xB5, 0xBC, 0xBB, 0x96, 0x91, 0x98, 0x9F, 0x8A, 0x8D, 0x84, 0x83,
    0xDE, 0xD9, 0xD0, 0xD7, 0xC2, 0xC5, 0xCC, 0xCB, 0xE6, 0xE1, 0xE8, 0xEF, 0xFA, 0xFD, 0xF4, 0xF3};

uint8_t JoyconCommonProtocol::CalculateMCU_CRC8(uint8_t * buffer, uint8_t size) const
{
    uint8_t crc8 = 0x0;

    for (int i = 0; i < size; ++i)
    {
        crc8 = JOYCON_MCU_CRC8_TABLE[static_cast<uint8_t>(crc8 ^ buffer[i])];
    }
    return crc8;
}
