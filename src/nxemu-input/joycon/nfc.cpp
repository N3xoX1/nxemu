// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "joycon/nfc.h"
#include "device_interface.h"
#include "yuzu_common/logging/log.h"

Joycon_NfcProtocol::Joycon_NfcProtocol(std::shared_ptr<JoyconHandle> handle) :
    JoyconCommonProtocol(std::move(handle))
{
}

InputDriverResult Joycon_NfcProtocol::EnableNfc()
{
    LOG_INFO(Input, "Enable NFC");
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
            .mode = Joycon_MCUMode::NFC,
            .crc = {},
        };

        result = ConfigureMCU(config);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitSetMCUMode(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUMode::NFC);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitUntilNfcIs(Joycon_NFCStatus::Ready);
    }
    if (result == InputDriverResult::Success)
    {
        Joycon_MCUCommandResponse output{};
        result = SendStopPollingRequest(output);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitUntilNfcIs(Joycon_NFCStatus::Ready);
    }
    if (result == InputDriverResult::Success)
    {
        m_isEnabled = true;
    }

    return result;
}

InputDriverResult Joycon_NfcProtocol::DisableNfc()
{
    LOG_DEBUG(Input, "Disable NFC");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};

    if (result == InputDriverResult::Success)
    {
        result = EnableMCU(false);
    }

    m_isEnabled = false;
    m_isPolling = false;

    return result;
}

InputDriverResult Joycon_NfcProtocol::StartNFCPollingMode()
{
    LOG_DEBUG(Input, "Start NFC polling Mode");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};

    if (result == InputDriverResult::Success)
    {
        Joycon_MCUCommandResponse output{};
        result = SendStartPollingRequest(output);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitUntilNfcIs(Joycon_NFCStatus::Polling);
    }
    if (result == InputDriverResult::Success)
    {
        m_isPolling = true;
    }

    return result;
}

InputDriverResult Joycon_NfcProtocol::StopNFCPollingMode()
{
    LOG_DEBUG(Input, "Stop NFC polling Mode");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};

    if (result == InputDriverResult::Success)
    {
        Joycon_MCUCommandResponse output{};
        result = SendStopPollingRequest(output);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitUntilNfcIs(Joycon_NFCStatus::WriteReady);
    }
    if (result == InputDriverResult::Success)
    {
        m_isPolling = false;
    }

    return result;
}

InputDriverResult Joycon_NfcProtocol::GetTagInfo(Joycon_TagInfo & tag_info)
{
    if (m_updateCounter++ < JOYCON_AMIIBO_UPDATE_DELAY)
    {
        return InputDriverResult::Delayed;
    }
    m_updateCounter = 0;

    LOG_DEBUG(Input, "Scan for amiibos");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};
    TagFoundData tag_data{};

    if (result == InputDriverResult::Success)
    {
        result = IsTagInRange(tag_data);
    }

    if (result == InputDriverResult::Success)
    {
        tag_info = {
            .uuid_length = tag_data.uuid_size,
            .protocol = 1,
            .tag_type = tag_data.type,
            .uuid = {},
        };

        memcpy(tag_info.uuid.data(), tag_data.uuid.data(), tag_data.uuid_size);

        // TODO: Find out why Mifare tags report type 144
        if (tag_info.tag_type == 144)
        {
            tag_info.tag_type = 1U << 6;
        }

        std::string uuid_string;
        for (uint8_t & content : tag_data.uuid)
        {
            uuid_string += fmt::format(" {:02x}", content);
        }
        LOG_INFO(Input, "Tag detected, type={}, uuid={}", tag_data.type, uuid_string);
    }

    return result;
}

InputDriverResult Joycon_NfcProtocol::ReadAmiibo(std::vector<uint8_t> & data)
{
    LOG_DEBUG(Input, "Scan for amiibos");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};
    TagFoundData tag_data{};

    if (result == InputDriverResult::Success)
    {
        result = IsTagInRange(tag_data, 7);
    }

    if (result == InputDriverResult::Success)
    {
        result = GetAmiiboData(data);
    }

    return result;
}

InputDriverResult Joycon_NfcProtocol::WriteAmiibo(std::span<const uint8_t> data)
{
    LOG_DEBUG(Input, "Write amiibo");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};
    Joycon_TagUUID tag_uuid = GetTagUUID(data);
    TagFoundData tag_data{};

    if (result == InputDriverResult::Success)
    {
        result = IsTagInRange(tag_data, 7);
    }
    if (result == InputDriverResult::Success)
    {
        if (tag_data.uuid != tag_uuid)
        {
            result = InputDriverResult::InvalidParameters;
        }
    }
    if (result == InputDriverResult::Success)
    {
        Joycon_MCUCommandResponse output{};
        result = SendStopPollingRequest(output);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitUntilNfcIs(Joycon_NFCStatus::Ready);
    }
    if (result == InputDriverResult::Success)
    {
        Joycon_MCUCommandResponse output{};
        result = SendStartPollingRequest(output, true);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitUntilNfcIs(Joycon_NFCStatus::WriteReady);
    }
    if (result == InputDriverResult::Success)
    {
        result = WriteAmiiboData(tag_uuid, data);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitUntilNfcIs(Joycon_NFCStatus::WriteDone);
    }
    if (result == InputDriverResult::Success)
    {
        Joycon_MCUCommandResponse output{};
        result = SendStopPollingRequest(output);
    }

    return result;
}

InputDriverResult Joycon_NfcProtocol::ReadMifare(std::span<const Joycon_MifareReadChunk> read_request, std::span<Joycon_MifareReadData> out_data)
{
    LOG_DEBUG(Input, "Read mifare");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};
    TagFoundData tag_data{};
    Joycon_MifareUUID tag_uuid{};

    if (result == InputDriverResult::Success)
    {
        result = IsTagInRange(tag_data, 7);
    }
    if (result == InputDriverResult::Success)
    {
        memcpy(tag_uuid.data(), tag_data.uuid.data(), sizeof(Joycon_MifareUUID));
        result = GetMifareData(tag_uuid, read_request, out_data);
    }
    if (result == InputDriverResult::Success)
    {
        Joycon_MCUCommandResponse output{};
        result = SendStopPollingRequest(output);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitUntilNfcIs(Joycon_NFCStatus::Ready);
    }
    if (result == InputDriverResult::Success)
    {
        Joycon_MCUCommandResponse output{};
        result = SendStartPollingRequest(output, true);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitUntilNfcIs(Joycon_NFCStatus::WriteReady);
    }
    return result;
}

InputDriverResult Joycon_NfcProtocol::WriteMifare(std::span<const Joycon_MifareWriteChunk> write_request)
{
    LOG_DEBUG(Input, "Write mifare");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};
    TagFoundData tag_data{};
    Joycon_MifareUUID tag_uuid{};

    if (result == InputDriverResult::Success)
    {
        result = IsTagInRange(tag_data, 7);
    }
    if (result == InputDriverResult::Success)
    {
        memcpy(tag_uuid.data(), tag_data.uuid.data(), sizeof(Joycon_MifareUUID));
        result = WriteMifareData(tag_uuid, write_request);
    }
    if (result == InputDriverResult::Success)
    {
        Joycon_MCUCommandResponse output{};
        result = SendStopPollingRequest(output);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitUntilNfcIs(Joycon_NFCStatus::Ready);
    }
    if (result == InputDriverResult::Success)
    {
        Joycon_MCUCommandResponse output{};
        result = SendStartPollingRequest(output, true);
    }
    if (result == InputDriverResult::Success)
    {
        result = WaitUntilNfcIs(Joycon_NFCStatus::WriteReady);
    }
    return result;
}

bool Joycon_NfcProtocol::HasAmiibo()
{
    if (m_updateCounter++ < JOYCON_AMIIBO_UPDATE_DELAY)
    {
        return true;
    }
    m_updateCounter = 0;

    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};
    TagFoundData tag_data{};

    if (result == InputDriverResult::Success)
    {
        result = IsTagInRange(tag_data, 7);
    }

    return result == InputDriverResult::Success;
}

InputDriverResult Joycon_NfcProtocol::WaitUntilNfcIs(Joycon_NFCStatus status)
{
    constexpr std::size_t JOYCON_NFC_STATUS_MAX_TRIES = 10;
    Joycon_MCUCommandResponse output{};
    std::size_t tries = 0;

    do
    {
        InputDriverResult result = SendNextPackageRequest(output, {});

        if (result != InputDriverResult::Success)
        {
            return result;
        }
        if (tries++ > JOYCON_NFC_STATUS_MAX_TRIES)
        {
            return InputDriverResult::Timeout;
        }
    } while (output.mcu_report != Joycon_MCUReport::NFCState ||
             (output.mcu_data[1] << 8) + output.mcu_data[0] != 0x0500 ||
             output.mcu_data[5] != 0x31 || output.mcu_data[6] != static_cast<uint8_t>(status));

    return InputDriverResult::Success;
}

InputDriverResult Joycon_NfcProtocol::IsTagInRange(TagFoundData & data, std::size_t timeout_limit)
{
    Joycon_MCUCommandResponse output{};
    std::size_t tries = 0;

    do
    {
        const InputDriverResult result = SendNextPackageRequest(output, {});
        if (result != InputDriverResult::Success)
        {
            return result;
        }
        if (tries++ > timeout_limit)
        {
            return InputDriverResult::Timeout;
        }
    } while (output.mcu_report != Joycon_MCUReport::NFCState ||
             (output.mcu_data[1] << 8) + output.mcu_data[0] != 0x0500 ||
             (output.mcu_data[6] != 0x09 && output.mcu_data[6] != 0x04));

    data.type = output.mcu_data[12];
    data.uuid_size = std::min(output.mcu_data[14], static_cast<uint8_t>(sizeof(Joycon_TagUUID)));
    memcpy(data.uuid.data(), output.mcu_data.data() + 15, data.uuid.size());

    return InputDriverResult::Success;
}

InputDriverResult Joycon_NfcProtocol::GetAmiiboData(std::vector<uint8_t> & ntag_data)
{
    constexpr std::size_t JOYCON_NFC_TRANSFER_MAX_TRIES = 60;
    Joycon_MCUCommandResponse output{};
    std::size_t tries = 0;

    uint8_t package_index = 0;
    std::size_t ntag_buffer_pos = 0;
    InputDriverResult result = SendReadAmiiboRequest(output, Joycon_NFCPages::Block135);

    if (result != InputDriverResult::Success)
    {
        return result;
    }

    while (tries++ < JOYCON_NFC_TRANSFER_MAX_TRIES)
    {
        result = SendNextPackageRequest(output, package_index);
        const Joycon_NFCStatus nfc_status = static_cast<Joycon_NFCStatus>(output.mcu_data[6]);

        if (result != InputDriverResult::Success)
        {
            return result;
        }

        if ((output.mcu_report == Joycon_MCUReport::NFCReadData ||
             output.mcu_report == Joycon_MCUReport::NFCState) &&
            nfc_status == Joycon_NFCStatus::TagLost)
        {
            return InputDriverResult::ErrorReadingData;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCReadData && output.mcu_data[1] == 0x07)
        {
            std::size_t payload_size = (output.mcu_data[4] << 8 | output.mcu_data[5]) & 0x7FF;
            const bool first_package = output.mcu_data[2] == 0x01;
            const std::size_t header_size = first_package ? 60 : 0;
            const std::size_t data_start = 6 + header_size;
            // The size comes from the controller
            if (payload_size < header_size || data_start + payload_size - header_size > output.mcu_data.size() ||
                payload_size - header_size > ntag_data.size() - ntag_buffer_pos)
            {
                LOG_ERROR(Input, "Amiibo package {} has an invalid size of {:#x} bytes", package_index, payload_size);
                return InputDriverResult::ErrorReadingData;
            }
            memcpy(ntag_data.data() + ntag_buffer_pos, output.mcu_data.data() + data_start, payload_size - header_size);
            if (first_package)
            {
                ntag_buffer_pos += payload_size - header_size;
            }
            package_index++;
            continue;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCState && nfc_status == Joycon_NFCStatus::LastPackage)
        {
            LOG_INFO(Input, "Finished reading amiibo");
            return InputDriverResult::Success;
        }
    }

    return InputDriverResult::Timeout;
}

InputDriverResult Joycon_NfcProtocol::WriteAmiiboData(const Joycon_TagUUID & tag_uuid, std::span<const uint8_t> data)
{
    constexpr std::size_t JOYCON_NFC_TRANSFER_MAX_TRIES = 60;
    const Joycon_NFCWritePackage nfc_data = MakeAmiiboWritePackage(tag_uuid, data);
    const std::vector<uint8_t> nfc_buffer_data = SerializeWritePackage(nfc_data);
    std::span<const uint8_t> buffer(nfc_buffer_data);
    Joycon_MCUCommandResponse output{};
    uint8_t block_id = 1;
    uint8_t package_index = 0;
    std::size_t tries = 0;
    std::size_t current_position = 0;

    LOG_INFO(Input, "Writing amiibo data");

    InputDriverResult result = SendWriteAmiiboRequest(output, tag_uuid);

    if (result != InputDriverResult::Success)
    {
        return result;
    }

    while (tries++ < JOYCON_NFC_TRANSFER_MAX_TRIES)
    {
        result = SendNextPackageRequest(output, package_index);
        const Joycon_NFCStatus nfc_status = static_cast<Joycon_NFCStatus>(output.mcu_data[6]);

        if (result != InputDriverResult::Success)
        {
            return result;
        }

        if ((output.mcu_report == Joycon_MCUReport::NFCReadData ||
             output.mcu_report == Joycon_MCUReport::NFCState) &&
            nfc_status == Joycon_NFCStatus::TagLost)
        {
            return InputDriverResult::ErrorReadingData;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCReadData && output.mcu_data[1] == 0x07)
        {
            package_index++;
            continue;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCState && nfc_status == Joycon_NFCStatus::LastPackage)
        {
            LOG_INFO(Input, "Finished reading amiibo");
            break;
        }
    }

    while (current_position < buffer.size() && tries++ < JOYCON_NFC_TRANSFER_MAX_TRIES)
    {
        const std::size_t next_position = std::min(current_position + sizeof(Joycon_NFCRequestState::raw_data), buffer.size());
        const std::size_t block_size = next_position - current_position;
        const bool is_last_packet = block_size < sizeof(Joycon_NFCRequestState::raw_data);

        SendWriteDataAmiiboRequest(output, block_id, is_last_packet, buffer.subspan(current_position, block_size));

        const Joycon_NFCStatus nfc_status = static_cast<Joycon_NFCStatus>(output.mcu_data[6]);

        if ((output.mcu_report == Joycon_MCUReport::NFCReadData ||
             output.mcu_report == Joycon_MCUReport::NFCState) &&
            nfc_status == Joycon_NFCStatus::TagLost)
        {
            return InputDriverResult::ErrorReadingData;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCState &&
            (output.mcu_data[1] << 8) + output.mcu_data[0] == 0x0500 &&
            output.mcu_data[3] == block_id)
        {
            block_id++;
            current_position = next_position;
        }
    }

    return result;
}

InputDriverResult Joycon_NfcProtocol::GetMifareData(const Joycon_MifareUUID & tag_uuid, std::span<const Joycon_MifareReadChunk> read_request, std::span<Joycon_MifareReadData> out_data)
{
    constexpr std::size_t JOYCON_NFC_TRANSFER_MAX_TRIES = 60;
    const Joycon_MifareReadPackage nfc_data = MakeMifareReadPackage(tag_uuid, read_request);
    const std::vector<uint8_t> nfc_buffer_data = SerializeMifareReadPackage(nfc_data);
    std::span<const uint8_t> buffer(nfc_buffer_data);
    InputDriverResult result = InputDriverResult::Success;
    Joycon_MCUCommandResponse output{};
    uint8_t block_id = 1;
    uint8_t package_index = 0;
    std::size_t tries = 0;
    std::size_t current_position = 0;

    LOG_INFO(Input, "Reading Mifare data");

    while (current_position < buffer.size() && tries++ < JOYCON_NFC_TRANSFER_MAX_TRIES)
    {
        const std::size_t next_position = std::min(current_position + sizeof(Joycon_NFCRequestState::raw_data), buffer.size());
        const std::size_t block_size = next_position - current_position;
        const bool is_last_packet = block_size < sizeof(Joycon_NFCRequestState::raw_data);

        SendReadDataMifareRequest(output, block_id, is_last_packet, buffer.subspan(current_position, block_size));

        const Joycon_NFCStatus nfc_status = static_cast<Joycon_NFCStatus>(output.mcu_data[6]);

        if (output.mcu_report == Joycon_MCUReport::NFCState && nfc_status == Joycon_NFCStatus::TagLost)
        {
            return InputDriverResult::ErrorReadingData;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCState &&
            (output.mcu_data[1] << 8) + output.mcu_data[0] == 0x0500 &&
            output.mcu_data[3] == block_id)
        {
            block_id++;
            current_position = next_position;
        }
    }

    if (result != InputDriverResult::Success)
    {
        return result;
    }

    while (tries++ < JOYCON_NFC_TRANSFER_MAX_TRIES)
    {
        result = SendNextPackageRequest(output, package_index);
        const Joycon_NFCStatus nfc_status = static_cast<Joycon_NFCStatus>(output.mcu_data[6]);

        if (result != InputDriverResult::Success)
        {
            return result;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCState && nfc_status == Joycon_NFCStatus::TagLost)
        {
            return InputDriverResult::ErrorReadingData;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCState && output.mcu_data[1] == 0x10)
        {
            constexpr std::size_t JOYCON_MIFARE_READ_ENTRY_SIZE = 0x10 + 1;
            constexpr std::size_t JOYCON_MIFARE_READ_DATA_START = 11;
            constexpr std::size_t JOYCON_MIFARE_READ_ENTRIES_MAX =
                (sizeof(Joycon_MCUCommandResponse::mcu_data) - JOYCON_MIFARE_READ_DATA_START) / JOYCON_MIFARE_READ_ENTRY_SIZE;
            const std::size_t number_of_elements = output.mcu_data[10];
            if (number_of_elements > out_data.size() || number_of_elements > JOYCON_MIFARE_READ_ENTRIES_MAX)
            {
                LOG_ERROR(Input, "Mifare answer holds too many elements ({})", number_of_elements);
                return InputDriverResult::ErrorReadingData;
            }
            for (std::size_t i = 0; i < number_of_elements; i++)
            {
                out_data[i].sector = output.mcu_data[JOYCON_MIFARE_READ_DATA_START + (i * JOYCON_MIFARE_READ_ENTRY_SIZE)];
                memcpy(out_data[i].data.data(), output.mcu_data.data() + JOYCON_MIFARE_READ_DATA_START + 1 + (i * JOYCON_MIFARE_READ_ENTRY_SIZE), sizeof(Joycon_MifareReadData::data));
            }
            package_index++;
            continue;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCState && nfc_status == Joycon_NFCStatus::MifareDone)
        {
            LOG_INFO(Input, "Finished reading mifare");
            break;
        }
    }

    return result;
}

InputDriverResult Joycon_NfcProtocol::WriteMifareData(const Joycon_MifareUUID & tag_uuid, std::span<const Joycon_MifareWriteChunk> write_request)
{
    constexpr std::size_t JOYCON_NFC_TRANSFER_MAX_TRIES = 60;
    const Joycon_MifareWritePackage nfc_data = MakeMifareWritePackage(tag_uuid, write_request);
    const std::vector<uint8_t> nfc_buffer_data = SerializeMifareWritePackage(nfc_data);
    std::span<const uint8_t> buffer(nfc_buffer_data);
    InputDriverResult result = InputDriverResult::Success;
    Joycon_MCUCommandResponse output{};
    uint8_t block_id = 1;
    uint8_t package_index = 0;
    std::size_t tries = 0;
    std::size_t current_position = 0;

    LOG_INFO(Input, "Writing Mifare data");

    while (current_position < buffer.size() && tries++ < JOYCON_NFC_TRANSFER_MAX_TRIES)
    {
        const std::size_t next_position = std::min(current_position + sizeof(Joycon_NFCRequestState::raw_data), buffer.size());
        const std::size_t block_size = next_position - current_position;
        const bool is_last_packet = block_size < sizeof(Joycon_NFCRequestState::raw_data);

        SendReadDataMifareRequest(output, block_id, is_last_packet, buffer.subspan(current_position, block_size));

        const Joycon_NFCStatus nfc_status = static_cast<Joycon_NFCStatus>(output.mcu_data[6]);

        if (output.mcu_report == Joycon_MCUReport::NFCState && nfc_status == Joycon_NFCStatus::TagLost)
        {
            return InputDriverResult::ErrorReadingData;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCState &&
            (output.mcu_data[1] << 8) + output.mcu_data[0] == 0x0500 &&
            output.mcu_data[3] == block_id)
        {
            block_id++;
            current_position = next_position;
        }
    }

    if (result != InputDriverResult::Success)
    {
        return result;
    }

    while (tries++ < JOYCON_NFC_TRANSFER_MAX_TRIES)
    {
        result = SendNextPackageRequest(output, package_index);
        const Joycon_NFCStatus nfc_status = static_cast<Joycon_NFCStatus>(output.mcu_data[6]);

        if (result != InputDriverResult::Success)
        {
            return result;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCState && nfc_status == Joycon_NFCStatus::TagLost)
        {
            return InputDriverResult::ErrorReadingData;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCState && output.mcu_data[1] == 0x10)
        {
            package_index++;
            continue;
        }

        if (output.mcu_report == Joycon_MCUReport::NFCState && nfc_status == Joycon_NFCStatus::MifareDone)
        {
            LOG_INFO(Input, "Finished writing mifare");
            break;
        }
    }

    return result;
}

InputDriverResult Joycon_NfcProtocol::SendStartPollingRequest(Joycon_MCUCommandResponse & output, bool is_second_attempt)
{
    Joycon_NFCRequestState request{
        .command_argument = Joycon_NFCCommand::StartPolling,
        .block_id = {},
        .packet_id = {},
        .packet_flag = Joycon_MCUPacketFlag::LastCommandPacket,
        .data_length = sizeof(Joycon_NFCPollingCommandData),
        .nfc_polling =
            {
                .enable_mifare = 0x00,
                .unknown_1 = static_cast<uint8_t>(is_second_attempt ? 0xe8 : 0x00),
                .unknown_2 = static_cast<uint8_t>(is_second_attempt ? 0x03 : 0x00),
                .unknown_3 = 0x2c,
                .unknown_4 = 0x01,
            },
        .crc = {},
    };

    std::array<uint8_t, sizeof(Joycon_NFCRequestState)> request_data{};
    memcpy(request_data.data(), &request, sizeof(Joycon_NFCRequestState));
    request_data[36] = CalculateMCU_CRC8(request_data.data(), 36);
    return SendMCUData(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUSubCommand::ReadDeviceMode, request_data, output);
}

InputDriverResult Joycon_NfcProtocol::SendStopPollingRequest(Joycon_MCUCommandResponse & output)
{
    Joycon_NFCRequestState request{
        .command_argument = Joycon_NFCCommand::StopPolling,
        .block_id = {},
        .packet_id = {},
        .packet_flag = Joycon_MCUPacketFlag::LastCommandPacket,
        .data_length = {},
        .raw_data = {},
        .crc = {},
    };

    std::array<uint8_t, sizeof(Joycon_NFCRequestState)> request_data{};
    memcpy(request_data.data(), &request, sizeof(Joycon_NFCRequestState));
    request_data[36] = CalculateMCU_CRC8(request_data.data(), 36);
    return SendMCUData(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUSubCommand::ReadDeviceMode, request_data, output);
}

InputDriverResult Joycon_NfcProtocol::SendNextPackageRequest(Joycon_MCUCommandResponse & output, uint8_t packet_id)
{
    Joycon_NFCRequestState request{
        .command_argument = Joycon_NFCCommand::StartWaitingReceive,
        .block_id = {},
        .packet_id = packet_id,
        .packet_flag = Joycon_MCUPacketFlag::LastCommandPacket,
        .data_length = {},
        .raw_data = {},
        .crc = {},
    };

    std::vector<uint8_t> request_data(sizeof(Joycon_NFCRequestState));
    memcpy(request_data.data(), &request, sizeof(Joycon_NFCRequestState));
    request_data[36] = CalculateMCU_CRC8(request_data.data(), 36);
    return SendMCUData(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUSubCommand::ReadDeviceMode, request_data, output);
}

InputDriverResult Joycon_NfcProtocol::SendReadAmiiboRequest(Joycon_MCUCommandResponse & output, Joycon_NFCPages ntag_pages)
{
    Joycon_NFCRequestState request{
        .command_argument = Joycon_NFCCommand::ReadNtag,
        .block_id = {},
        .packet_id = {},
        .packet_flag = Joycon_MCUPacketFlag::LastCommandPacket,
        .data_length = sizeof(Joycon_NFCReadCommandData),
        .nfc_read =
            {
                .unknown = 0xd0,
                .uuid_length = sizeof(Joycon_NFCReadCommandData::uid),
                .uid = {},
                .tag_type = Joycon_NFCTagType::Ntag215,
                .read_block = GetReadBlockCommand(ntag_pages),
            },
        .crc = {},
    };

    std::array<uint8_t, sizeof(Joycon_NFCRequestState)> request_data{};
    memcpy(request_data.data(), &request, sizeof(Joycon_NFCRequestState));
    request_data[36] = CalculateMCU_CRC8(request_data.data(), 36);
    return SendMCUData(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUSubCommand::ReadDeviceMode, request_data, output);
}

InputDriverResult Joycon_NfcProtocol::SendWriteAmiiboRequest(Joycon_MCUCommandResponse & output, const Joycon_TagUUID & tag_uuid)
{
    Joycon_NFCRequestState request{
        .command_argument = Joycon_NFCCommand::ReadNtag,
        .block_id = {},
        .packet_id = {},
        .packet_flag = Joycon_MCUPacketFlag::LastCommandPacket,
        .data_length = sizeof(Joycon_NFCReadCommandData),
        .nfc_read =
            {
                .unknown = 0xd0,
                .uuid_length = sizeof(Joycon_NFCReadCommandData::uid),
                .uid = tag_uuid,
                .tag_type = Joycon_NFCTagType::Ntag215,
                .read_block = GetReadBlockCommand(Joycon_NFCPages::Block3),
            },
        .crc = {},
    };

    std::array<uint8_t, sizeof(Joycon_NFCRequestState)> request_data{};
    memcpy(request_data.data(), &request, sizeof(Joycon_NFCRequestState));
    request_data[36] = CalculateMCU_CRC8(request_data.data(), 36);
    return SendMCUData(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUSubCommand::ReadDeviceMode, request_data, output);
}

InputDriverResult Joycon_NfcProtocol::SendWriteDataAmiiboRequest(Joycon_MCUCommandResponse & output, uint8_t block_id, bool is_last_packet, std::span<const uint8_t> data)
{
    const std::size_t data_size = std::min(data.size(), sizeof(Joycon_NFCRequestState::raw_data));
    Joycon_NFCRequestState request{
        .command_argument = Joycon_NFCCommand::WriteNtag,
        .block_id = block_id,
        .packet_id = {},
        .packet_flag = is_last_packet ? Joycon_MCUPacketFlag::LastCommandPacket : Joycon_MCUPacketFlag::MorePacketsRemaining,
        .data_length = static_cast<uint8_t>(data_size),
        .raw_data = {},
        .crc = {},
    };
    memcpy(request.raw_data.data(), data.data(), data_size);

    std::array<uint8_t, sizeof(Joycon_NFCRequestState)> request_data{};
    memcpy(request_data.data(), &request, sizeof(Joycon_NFCRequestState));
    request_data[36] = CalculateMCU_CRC8(request_data.data(), 36);
    return SendMCUData(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUSubCommand::ReadDeviceMode, request_data, output);
}

InputDriverResult Joycon_NfcProtocol::SendReadDataMifareRequest(Joycon_MCUCommandResponse & output, uint8_t block_id, bool is_last_packet, std::span<const uint8_t> data)
{
    const std::size_t data_size = std::min(data.size(), sizeof(Joycon_NFCRequestState::raw_data));
    Joycon_NFCRequestState request{
        .command_argument = Joycon_NFCCommand::Mifare,
        .block_id = block_id,
        .packet_id = {},
        .packet_flag = is_last_packet ? Joycon_MCUPacketFlag::LastCommandPacket : Joycon_MCUPacketFlag::MorePacketsRemaining,
        .data_length = static_cast<uint8_t>(data_size),
        .raw_data = {},
        .crc = {},
    };
    memcpy(request.raw_data.data(), data.data(), data_size);

    std::array<uint8_t, sizeof(Joycon_NFCRequestState)> request_data{};
    memcpy(request_data.data(), &request, sizeof(Joycon_NFCRequestState));
    request_data[36] = CalculateMCU_CRC8(request_data.data(), 36);
    return SendMCUData(Joycon_ReportMode::NFC_IR_MODE_60HZ, Joycon_MCUSubCommand::ReadDeviceMode, request_data, output);
}

std::vector<uint8_t> Joycon_NfcProtocol::SerializeWritePackage(const Joycon_NFCWritePackage & package) const
{
    const std::size_t header_size = sizeof(Joycon_NFCWriteCommandData) + sizeof(Joycon_NFCWritePackage::number_of_chunks);
    std::vector<uint8_t> serialized_data(header_size);
    std::size_t start_index = 0;

    memcpy(serialized_data.data(), &package, header_size);
    start_index += header_size;

    for (const Joycon_NFCDataChunk & data_chunk : package.data_chunks)
    {
        const std::size_t chunk_size = sizeof(Joycon_NFCDataChunk::nfc_page) + sizeof(Joycon_NFCDataChunk::data_size) + data_chunk.data_size;

        serialized_data.resize(start_index + chunk_size);
        memcpy(serialized_data.data() + start_index, &data_chunk, chunk_size);
        start_index += chunk_size;
    }

    return serialized_data;
}

std::vector<uint8_t> Joycon_NfcProtocol::SerializeMifareReadPackage(const Joycon_MifareReadPackage & package) const
{
    const std::size_t header_size = sizeof(Joycon_MifareCommandData);
    std::vector<uint8_t> serialized_data(header_size);
    std::size_t start_index = 0;

    memcpy(serialized_data.data(), &package, header_size);
    start_index += header_size;

    for (const Joycon_MifareReadChunk & data_chunk : package.data_chunks)
    {
        const std::size_t chunk_size = sizeof(Joycon_MifareReadChunk);
        if (data_chunk.command == Joycon_MifareCmd::None)
        {
            continue;
        }
        serialized_data.resize(start_index + chunk_size);
        memcpy(serialized_data.data() + start_index, &data_chunk, chunk_size);
        start_index += chunk_size;
    }

    return serialized_data;
}

std::vector<uint8_t> Joycon_NfcProtocol::SerializeMifareWritePackage(const Joycon_MifareWritePackage & package) const
{
    const std::size_t header_size = sizeof(Joycon_MifareCommandData);
    std::vector<uint8_t> serialized_data(header_size);
    std::size_t start_index = 0;

    memcpy(serialized_data.data(), &package, header_size);
    start_index += header_size;

    for (const Joycon_MifareWriteChunk & data_chunk : package.data_chunks)
    {
        const std::size_t chunk_size = sizeof(Joycon_MifareWriteChunk);
        if (data_chunk.command == Joycon_MifareCmd::None)
        {
            continue;
        }
        serialized_data.resize(start_index + chunk_size);
        memcpy(serialized_data.data() + start_index, &data_chunk, chunk_size);
        start_index += chunk_size;
    }

    return serialized_data;
}

Joycon_NFCWritePackage Joycon_NfcProtocol::MakeAmiiboWritePackage(const Joycon_TagUUID & tag_uuid, std::span<const uint8_t> data) const
{
    return {
        .command_data{
            .unknown = 0xd0,
            .uuid_length = sizeof(Joycon_NFCReadCommandData::uid),
            .uid = tag_uuid,
            .tag_type = Joycon_NFCTagType::Ntag215,
            .unknown2 = 0x00,
            .unknown3 = 0x01,
            .unknown4 = 0x04,
            .unknown5 = 0xff,
            .unknown6 = 0xff,
            .unknown7 = 0xff,
            .unknown8 = 0xff,
            .magic = data[16],
            .write_count = static_cast<uint16_t>((data[17] << 8) + data[18]),
            .amiibo_version = data[19],
        },
        .number_of_chunks = 3,
        .data_chunks =
            {
                MakeAmiiboChunk(0x05, 0x20, data),
                MakeAmiiboChunk(0x20, 0xf0, data),
                MakeAmiiboChunk(0x5c, 0x98, data),
            },
    };
}

Joycon_MifareReadPackage Joycon_NfcProtocol::MakeMifareReadPackage(const Joycon_MifareUUID & tag_uuid, std::span<const Joycon_MifareReadChunk> read_request) const
{
    Joycon_MifareReadPackage package{
        .command_data{
            .unknown1 = 0xd0,
            .unknown2 = 0x07,
            .number_of_short_bytes = static_cast<uint8_t>(((read_request.size() * sizeof(Joycon_MifareReadChunk)) + sizeof(Joycon_MifareUUID)) / 2),
            .uid = tag_uuid,
        },
        .data_chunks = {},
    };

    for (std::size_t i = 0; i < read_request.size() && i < package.data_chunks.size(); ++i)
    {
        package.data_chunks[i] = read_request[i];
    }

    return package;
}

Joycon_MifareWritePackage Joycon_NfcProtocol::MakeMifareWritePackage(const Joycon_MifareUUID & tag_uuid, std::span<const Joycon_MifareWriteChunk> read_request) const
{
    Joycon_MifareWritePackage package{
        .command_data{
            .unknown1 = 0xd0,
            .unknown2 = 0x07,
            .number_of_short_bytes = static_cast<uint8_t>(((read_request.size() * sizeof(Joycon_MifareReadChunk)) + sizeof(Joycon_MifareUUID) + 2) / 2),
            .uid = tag_uuid,
        },
        .data_chunks = {},
    };

    for (std::size_t i = 0; i < read_request.size() && i < package.data_chunks.size(); ++i)
    {
        package.data_chunks[i] = read_request[i];
    }

    return package;
}

Joycon_NFCDataChunk Joycon_NfcProtocol::MakeAmiiboChunk(uint8_t page, uint8_t size, std::span<const uint8_t> data) const
{
    constexpr uint8_t JOYCON_NFC_PAGE_SIZE = 4;

    if (static_cast<std::size_t>(page * JOYCON_NFC_PAGE_SIZE) + size >= data.size())
    {
        return {};
    }

    Joycon_NFCDataChunk chunk{
        .nfc_page = page,
        .data_size = size,
        .data = {},
    };
    std::memcpy(chunk.data.data(), data.data() + (page * JOYCON_NFC_PAGE_SIZE), size);
    return chunk;
}

Joycon_NFCReadBlockCommand Joycon_NfcProtocol::GetReadBlockCommand(Joycon_NFCPages pages) const
{
    switch (pages)
    {
    case Joycon_NFCPages::Block0:
        return {
            .block_count = 1,
        };
    case Joycon_NFCPages::Block3:
        return {
            .block_count = 1,
            .blocks =
                {
                    Joycon_NFCReadBlock{0x03, 0x03},
                },
        };
    case Joycon_NFCPages::Block45:
        return {
            .block_count = 1,
            .blocks =
                {
                    Joycon_NFCReadBlock{0x00, 0x2C},
                },
        };
    case Joycon_NFCPages::Block135:
        return {
            .block_count = 3,
            .blocks =
                {
                    Joycon_NFCReadBlock{0x00, 0x3b},
                    {0x3c, 0x77},
                    {0x78, 0x86},
                },
        };
    case Joycon_NFCPages::Block231:
        return {
            .block_count = 4,
            .blocks =
                {
                    Joycon_NFCReadBlock{0x00, 0x3b},
                    {0x3c, 0x77},
                    {0x78, 0x83},
                    {0xb4, 0xe6},
                },
        };
    default:
        return {};
    };
}

Joycon_TagUUID Joycon_NfcProtocol::GetTagUUID(std::span<const uint8_t> data) const
{
    if (data.size() < 10)
    {
        return {};
    }

    // crc byte 3 is omitted in this operation
    return {
        data[0],
        data[1],
        data[2],
        data[4],
        data[5],
        data[6],
        data[7],
    };
}

bool Joycon_NfcProtocol::IsEnabled() const
{
    return m_isEnabled;
}

bool Joycon_NfcProtocol::IsPolling() const
{
    return m_isPolling;
}
