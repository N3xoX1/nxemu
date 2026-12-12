// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <span>
#include <string>
#include <vector>

#include "input_engine.h"
#include "yuzu_common/common_types.h"

namespace Common::FS
{
class IOFile;
}

class VirtualAmiibo final : public InputEngine
{
public:
    enum class State
    {
        Disabled,
        Initialized,
        WaitingForAmiibo,
        TagNearby,
    };

    enum class Info
    {
        Success,
        UnableToLoad,
        NotAnAmiibo,
        WrongDeviceState,
        Unknown,
    };

    explicit VirtualAmiibo(std::string input_engine_);
    ~VirtualAmiibo() override;

    // Sets polling mode to a controller
    InputDriverResult SetPollingMode(const PadIdentifier & identifier_, const InputPollingMode polling_mode_) override;

    InputNfcState SupportsNfc(const PadIdentifier & identifier_) const override;
    InputNfcState StartNfcPolling(const PadIdentifier & identifier_) override;
    InputNfcState StopNfcPolling(const PadIdentifier & identifier_) override;
    InputNfcState ReadAmiiboData(const PadIdentifier & identifier_, std::vector<u8> & out_data) override;
    InputNfcState WriteNfcData(const PadIdentifier & identifier_, const std::vector<u8> & data) override;
    InputNfcState ReadMifareData(const PadIdentifier & identifier_, const InputMifareRequest & data, InputMifareRequest & out_data) override;
    InputNfcState WriteMifareData(const PadIdentifier & identifier_, const InputMifareRequest & data) override;

    State GetCurrentState() const;

    Info LoadAmiibo(const std::string & amiibo_file);
    Info LoadAmiibo(std::span<u8> data);
    Info ReloadAmiibo();
    Info CloseAmiibo();

    std::string GetLastFilePath() const;

private:
    static constexpr std::size_t AMIIBO_SIZE = 0x21C;
    static constexpr std::size_t AMIIBO_SIZE_WITHOUT_PASSWORD = AMIIBO_SIZE - 0x8;
    static constexpr std::size_t AMIIBO_SIZE_WITH_SIGNATURE = AMIIBO_SIZE + 0x20;
    static constexpr std::size_t MIFARE_SIZE = 0x400;

    std::string m_filePath{};
    State m_state{State::Disabled};
    std::vector<u8> m_nfcData;
    InputNfcStatus m_status{.state = InputNfcState::Unknown};
    InputPollingMode m_pollingMode{InputPollingMode::Passive};
};
