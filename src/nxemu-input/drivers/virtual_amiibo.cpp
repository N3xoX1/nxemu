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

constexpr PadIdentifier VIRTUAL_AMIIBO_IDENTIFIER = {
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
    m_pollingMode = polling_mode_;

    switch (m_pollingMode)
    {
    case InputPollingMode::NFC:
        m_state = State::Initialized;
        return InputDriverResult::Success;
    default:
        if (m_state == State::TagNearby)
        {
            CloseAmiibo();
        }
        m_state = State::Disabled;
        return InputDriverResult::NotSupported;
    }
}

InputNfcState VirtualAmiibo::SupportsNfc([[maybe_unused]] const PadIdentifier & identifier_) const
{
    return InputNfcState::Success;
}
InputNfcState VirtualAmiibo::StartNfcPolling([[maybe_unused]] const PadIdentifier & identifier_)
{
    if (m_state != State::Initialized)
    {
        return InputNfcState::WrongDeviceState;
    }
    m_state = State::WaitingForAmiibo;
    return InputNfcState::Success;
}

InputNfcState VirtualAmiibo::StopNfcPolling([[maybe_unused]] const PadIdentifier & identifier_)
{
    if (m_state == State::Disabled)
    {
        return InputNfcState::WrongDeviceState;
    }
    if (m_state == State::TagNearby)
    {
        CloseAmiibo();
    }
    m_state = State::Initialized;
    return InputNfcState::Success;
}

InputNfcState VirtualAmiibo::ReadAmiiboData([[maybe_unused]] const PadIdentifier & identifier_, std::vector<u8> & out_data)
{
    if (m_state != State::TagNearby)
    {
        return InputNfcState::WrongDeviceState;
    }

    if (m_status.tag_type != 1U << 1)
    {
        return InputNfcState::InvalidTagType;
    }

    out_data.resize(m_nfcData.size());
    memcpy(out_data.data(), m_nfcData.data(), m_nfcData.size());
    return InputNfcState::Success;
}

InputNfcState VirtualAmiibo::WriteNfcData([[maybe_unused]] const PadIdentifier & identifier_, const std::vector<u8> & data)
{
    const Common::FS::IOFile nfc_file{m_filePath, Common::FS::FileAccessMode::ReadWrite, Common::FS::FileType::BinaryFile};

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

    m_nfcData = data;

    return InputNfcState::Success;
}

InputNfcState VirtualAmiibo::ReadMifareData([[maybe_unused]] const PadIdentifier & identifier_, const InputMifareRequest & request, InputMifareRequest & out_data)
{
    if (m_state != State::TagNearby)
    {
        return InputNfcState::WrongDeviceState;
    }

    if (m_status.tag_type != 1U << 6)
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

        if (m_nfcData.size() < sector_index + sizeof(InputMifareData::data))
        {
            return InputNfcState::WriteFailed;
        }

        // Ignore the sector key as we don't support it
        memcpy(out_data.data[i].data, m_nfcData.data() + sector_index, sizeof(InputMifareData::data));
    }

    return InputNfcState::Success;
}

InputNfcState VirtualAmiibo::WriteMifareData([[maybe_unused]] const PadIdentifier & identifier_, const InputMifareRequest & request)
{
    if (m_state != State::TagNearby)
    {
        return InputNfcState::WrongDeviceState;
    }

    if (m_status.tag_type != 1U << 6)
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

        if (m_nfcData.size() < sector_index + sizeof(InputMifareData::data))
        {
            return InputNfcState::WriteFailed;
        }

        // Ignore the sector key as we don't support it
        memcpy(m_nfcData.data() + sector_index, request.data[i].data, sizeof(InputMifareData::data));
    }

    return InputNfcState::Success;
}

VirtualAmiibo::State VirtualAmiibo::GetCurrentState() const
{
    return m_state;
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
    case AMIIBO_SIZE:
    case AMIIBO_SIZE_WITHOUT_PASSWORD:
    case AMIIBO_SIZE_WITH_SIGNATURE:
        data.resize(AMIIBO_SIZE);
        if (nfc_file.Read(data) < AMIIBO_SIZE_WITHOUT_PASSWORD)
        {
            return Info::NotAnAmiibo;
        }
        break;
    case MIFARE_SIZE:
        data.resize(MIFARE_SIZE);
        if (nfc_file.Read(data) < MIFARE_SIZE)
        {
            return Info::NotAnAmiibo;
        }
        break;
    default:
        return Info::NotAnAmiibo;
    }

    m_filePath = filename;
    return LoadAmiibo(data);
}

VirtualAmiibo::Info VirtualAmiibo::LoadAmiibo(std::span<u8> data)
{
    if (m_state != State::WaitingForAmiibo)
    {
        return Info::WrongDeviceState;
    }

    switch (data.size_bytes())
    {
    case AMIIBO_SIZE:
    case AMIIBO_SIZE_WITHOUT_PASSWORD:
    case AMIIBO_SIZE_WITH_SIGNATURE:
        m_nfcData.assign(AMIIBO_SIZE, 0);
        m_status.tag_type = 1U << 1;
        m_status.uuid_length = 7;
        break;
    case MIFARE_SIZE:
        m_nfcData.resize(MIFARE_SIZE);
        m_status.tag_type = 1U << 6;
        m_status.uuid_length = 4;
        break;
    default:
        return Info::NotAnAmiibo;
    }

    memset(m_status.uuid, 0, sizeof(m_status.uuid));
    m_status.protocol = 1;
    m_state = State::TagNearby;
    m_status.state = InputNfcState::NewAmiibo;
    memcpy(m_nfcData.data(), data.data(), std::min(m_nfcData.size(), data.size_bytes()));
    memcpy(m_status.uuid, m_nfcData.data(), m_status.uuid_length);
    SetNfc(VIRTUAL_AMIIBO_IDENTIFIER, m_status);
    return Info::Success;
}

VirtualAmiibo::Info VirtualAmiibo::ReloadAmiibo()
{
    if (m_state == State::TagNearby)
    {
        SetNfc(VIRTUAL_AMIIBO_IDENTIFIER, m_status);
        return Info::Success;
    }

    return LoadAmiibo(m_filePath);
}

VirtualAmiibo::Info VirtualAmiibo::CloseAmiibo()
{
    if (m_state != State::TagNearby)
    {
        return Info::Success;
    }

    m_state = State::WaitingForAmiibo;
    m_status.state = InputNfcState::AmiiboRemoved;
    SetNfc(VIRTUAL_AMIIBO_IDENTIFIER, m_status);
    m_status.tag_type = 0;
    return Info::Success;
}

std::string VirtualAmiibo::GetLastFilePath() const
{
    return m_filePath;
}
