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

class Joycon_NfcProtocol final : private JoyconCommonProtocol
{
public:
    explicit Joycon_NfcProtocol(std::shared_ptr<JoyconHandle> handle);

    DriverResult EnableNfc();

    DriverResult DisableNfc();

    DriverResult StartNFCPollingMode();

    DriverResult StopNFCPollingMode();

    DriverResult GetTagInfo(Joycon_TagInfo & tag_info);

    DriverResult ReadAmiibo(std::vector<u8> & data);

    DriverResult WriteAmiibo(std::span<const u8> data);

    DriverResult ReadMifare(std::span<const Joycon_MifareReadChunk> read_request, std::span<Joycon_MifareReadData> out_data);

    DriverResult WriteMifare(std::span<const Joycon_MifareWriteChunk> write_request);

    bool HasAmiibo();

    bool IsEnabled() const;

    bool IsPolling() const;

private:
    // Number of times the function will be delayed until it outputs valid data
    static constexpr std::size_t AMIIBO_UPDATE_DELAY = 15;

    struct TagFoundData
    {
        u8 type;
        u8 uuid_size;
        Joycon_TagUUID uuid;
    };

    DriverResult WaitUntilNfcIs(Joycon_NFCStatus status);

    DriverResult IsTagInRange(TagFoundData & data, std::size_t timeout_limit = 1);

    DriverResult GetAmiiboData(std::vector<u8> & data);

    DriverResult WriteAmiiboData(const Joycon_TagUUID & tag_uuid, std::span<const u8> data);

    DriverResult GetMifareData(const Joycon_MifareUUID & tag_uuid, std::span<const Joycon_MifareReadChunk> read_request, std::span<Joycon_MifareReadData> out_data);

    DriverResult WriteMifareData(const Joycon_MifareUUID & tag_uuid, std::span<const Joycon_MifareWriteChunk> write_request);

    DriverResult SendStartPollingRequest(Joycon_MCUCommandResponse & output, bool is_second_attempt = false);

    DriverResult SendStopPollingRequest(Joycon_MCUCommandResponse & output);

    DriverResult SendNextPackageRequest(Joycon_MCUCommandResponse & output, u8 packet_id);

    DriverResult SendReadAmiiboRequest(Joycon_MCUCommandResponse & output, Joycon_NFCPages ntag_pages);

    DriverResult SendWriteAmiiboRequest(Joycon_MCUCommandResponse & output, const Joycon_TagUUID & tag_uuid);

    DriverResult SendWriteDataAmiiboRequest(Joycon_MCUCommandResponse & output, u8 block_id, bool is_last_packet, std::span<const u8> data);

    DriverResult SendReadDataMifareRequest(Joycon_MCUCommandResponse & output, u8 block_id, bool is_last_packet, std::span<const u8> data);

    std::vector<u8> SerializeWritePackage(const Joycon_NFCWritePackage & package) const;

    std::vector<u8> SerializeMifareReadPackage(const Joycon_MifareReadPackage & package) const;

    std::vector<u8> SerializeMifareWritePackage(const Joycon_MifareWritePackage & package) const;

    Joycon_NFCWritePackage MakeAmiiboWritePackage(const Joycon_TagUUID & tag_uuid, std::span<const u8> data) const;

    Joycon_NFCDataChunk MakeAmiiboChunk(u8 page, u8 size, std::span<const u8> data) const;

    Joycon_MifareReadPackage MakeMifareReadPackage(const Joycon_MifareUUID & tag_uuid, std::span<const Joycon_MifareReadChunk> read_request) const;

    Joycon_MifareWritePackage MakeMifareWritePackage(const Joycon_MifareUUID & tag_uuid, std::span<const Joycon_MifareWriteChunk> read_request) const;

    Joycon_NFCReadBlockCommand GetReadBlockCommand(Joycon_NFCPages pages) const;

    Joycon_TagUUID GetTagUUID(std::span<const u8> data) const;

    bool is_enabled{};
    bool is_polling{};
    std::size_t update_counter{};
};
