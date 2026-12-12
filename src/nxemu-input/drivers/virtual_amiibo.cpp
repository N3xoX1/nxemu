// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>

#include "drivers/virtual_amiibo.h"
#include "yuzu_common/fs/file.h"
#include "yuzu_common/fs/fs.h"
#include "yuzu_common/fs/path_util.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/settings.h"

constexpr PadIdentifier identifier = {
    .guid = Common::UUID{},
    .port = 0,
    .pad = 0,
};

VirtualAmiibo::VirtualAmiibo(std::string input_engine_) :
    InputEngine(std::move(input_engine_))
{
}

VirtualAmiibo::~VirtualAmiibo() = default;

InputDriverResult VirtualAmiibo::SetPollingMode([[maybe_unused]] const PadIdentifier & identifier_, const InputPollingMode polling_mode_)
{
    polling_mode = polling_mode_;

    switch (polling_mode)
    {
    case InputPollingMode::NFC:
        state = State::Initialized;
        return InputDriverResult::Success;
    default:
        if (state == State::TagNearby)
        {
            CloseAmiibo();
        }
        state = State::Disabled;
        return InputDriverResult::NotSupported;
    }
}

InputNfcState VirtualAmiibo::SupportsNfc([[maybe_unused]] const PadIdentifier & identifier_) const
{
    return InputNfcState::Success;
}
InputNfcState VirtualAmiibo::StartNfcPolling([[maybe_unused]] const PadIdentifier & identifier_)
{
    if (state != State::Initialized)
    {
        return InputNfcState::WrongDeviceState;
    }
    state = State::WaitingForAmiibo;
    return InputNfcState::Success;
}

InputNfcState VirtualAmiibo::StopNfcPolling([[maybe_unused]] const PadIdentifier & identifier_)
{
    if (state == State::Disabled)
    {
        return InputNfcState::WrongDeviceState;
    }
    if (state == State::TagNearby)
    {
        CloseAmiibo();
    }
    state = State::Initialized;
    return InputNfcState::Success;
}

InputNfcState VirtualAmiibo::ReadAmiiboData([[maybe_unused]] const PadIdentifier & identifier_, std::vector<u8> & out_data)
{
    if (state != State::TagNearby)
    {
        return InputNfcState::WrongDeviceState;
    }

    if (status.tag_type != 1U << 1)
    {
        return InputNfcState::InvalidTagType;
    }

    out_data.resize(nfc_data.size());
    memcpy(out_data.data(), nfc_data.data(), nfc_data.size());
    return InputNfcState::Success;
}

InputNfcState VirtualAmiibo::WriteNfcData([[maybe_unused]] const PadIdentifier & identifier_, const std::vector<u8> & data)
{
    const Common::FS::IOFile nfc_file{file_path, Common::FS::FileAccessMode::ReadWrite, Common::FS::FileType::BinaryFile};

    if (!nfc_file.IsOpen())
    {
        LOG_ERROR(Core, "Amiibo is already on use");
        return InputNfcState::WriteFailed;
    }

    if (!nfc_file.Write(data))
    {
        LOG_ERROR(Service_NFP, "Error writing to file");
        return InputNfcState::WriteFailed;
    }

    nfc_data = data;

    return InputNfcState::Success;
}

InputNfcState VirtualAmiibo::ReadMifareData([[maybe_unused]] const PadIdentifier & identifier_, const InputMifareRequest & request, InputMifareRequest & out_data)
{
    if (state != State::TagNearby)
    {
        return InputNfcState::WrongDeviceState;
    }

    if (status.tag_type != 1U << 6)
    {
        return InputNfcState::InvalidTagType;
    }

    for (std::size_t i = 0; i < INPUT_MIFARE_BLOCKS; i++)
    {
        if (request.data[i].command == 0)
        {
            continue;
        }
        out_data.data[i].command = request.data[i].command;
        out_data.data[i].sector = request.data[i].sector;

        const std::size_t sector_index = request.data[i].sector * sizeof(InputMifareData::data);

        if (nfc_data.size() < sector_index + sizeof(InputMifareData::data))
        {
            return InputNfcState::WriteFailed;
        }

        // Ignore the sector key as we don't support it
        memcpy(out_data.data[i].data, nfc_data.data() + sector_index, sizeof(InputMifareData::data));
    }

    return InputNfcState::Success;
}

InputNfcState VirtualAmiibo::WriteMifareData([[maybe_unused]] const PadIdentifier & identifier_, const InputMifareRequest & request)
{
    if (state != State::TagNearby)
    {
        return InputNfcState::WrongDeviceState;
    }

    if (status.tag_type != 1U << 6)
    {
        return InputNfcState::InvalidTagType;
    }

    for (std::size_t i = 0; i < INPUT_MIFARE_BLOCKS; i++)
    {
        if (request.data[i].command == 0)
        {
            continue;
        }

        const std::size_t sector_index = request.data[i].sector * sizeof(InputMifareData::data);

        if (nfc_data.size() < sector_index + sizeof(InputMifareData::data))
        {
            return InputNfcState::WriteFailed;
        }

        // Ignore the sector key as we don't support it
        memcpy(nfc_data.data() + sector_index, request.data[i].data, sizeof(InputMifareData::data));
    }

    return InputNfcState::Success;
}

VirtualAmiibo::State VirtualAmiibo::GetCurrentState() const
{
    return state;
}

VirtualAmiibo::Info VirtualAmiibo::LoadAmiibo(const std::string & filename)
{
    const Common::FS::IOFile nfc_file{filename, Common::FS::FileAccessMode::Read, Common::FS::FileType::BinaryFile};
    std::vector<u8> data{};

    if (!nfc_file.IsOpen())
    {
        return Info::UnableToLoad;
    }

    switch (nfc_file.GetSize())
    {
    case AmiiboSize:
    case AmiiboSizeWithoutPassword:
    case AmiiboSizeWithSignature:
        data.resize(AmiiboSize);
        if (nfc_file.Read(data) < AmiiboSizeWithoutPassword)
        {
            return Info::NotAnAmiibo;
        }
        break;
    case MifareSize:
        data.resize(MifareSize);
        if (nfc_file.Read(data) < MifareSize)
        {
            return Info::NotAnAmiibo;
        }
        break;
    default:
        return Info::NotAnAmiibo;
    }

    file_path = filename;
    return LoadAmiibo(data);
}

VirtualAmiibo::Info VirtualAmiibo::LoadAmiibo(std::span<u8> data)
{
    if (state != State::WaitingForAmiibo)
    {
        return Info::WrongDeviceState;
    }

    switch (data.size_bytes())
    {
    case AmiiboSize:
    case AmiiboSizeWithoutPassword:
    case AmiiboSizeWithSignature:
        nfc_data.assign(AmiiboSize, 0);
        status.tag_type = 1U << 1;
        status.uuid_length = 7;
        break;
    case MifareSize:
        nfc_data.resize(MifareSize);
        status.tag_type = 1U << 6;
        status.uuid_length = 4;
        break;
    default:
        return Info::NotAnAmiibo;
    }

    memset(status.uuid, 0, sizeof(status.uuid));
    status.protocol = 1;
    state = State::TagNearby;
    status.state = InputNfcState::NewAmiibo;
    memcpy(nfc_data.data(), data.data(), std::min(nfc_data.size(), data.size_bytes()));
    memcpy(status.uuid, nfc_data.data(), status.uuid_length);
    SetNfc(identifier, status);
    return Info::Success;
}

VirtualAmiibo::Info VirtualAmiibo::ReloadAmiibo()
{
    if (state == State::TagNearby)
    {
        SetNfc(identifier, status);
        return Info::Success;
    }

    return LoadAmiibo(file_path);
}

VirtualAmiibo::Info VirtualAmiibo::CloseAmiibo()
{
    if (state != State::TagNearby)
    {
        return Info::Success;
    }

    state = State::WaitingForAmiibo;
    status.state = InputNfcState::AmiiboRemoved;
    SetNfc(identifier, status);
    status.tag_type = 0;
    return Info::Success;
}

std::string VirtualAmiibo::GetLastFilePath() const
{
    return file_path;
}
