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
    DriverResult SetPollingMode(const PadIdentifier & identifier_, const PollingMode polling_mode_) override;

    NfcState SupportsNfc(const PadIdentifier & identifier_) const override;
    NfcState StartNfcPolling(const PadIdentifier & identifier_) override;
    NfcState StopNfcPolling(const PadIdentifier & identifier_) override;
    NfcState ReadAmiiboData(const PadIdentifier & identifier_, std::vector<u8> & out_data) override;
    NfcState WriteNfcData(const PadIdentifier & identifier_, const std::vector<u8> & data) override;
    NfcState ReadMifareData(const PadIdentifier & identifier_, const MifareRequest & data, MifareRequest & out_data) override;
    NfcState WriteMifareData(const PadIdentifier & identifier_, const MifareRequest & data) override;

    State GetCurrentState() const;

    Info LoadAmiibo(const std::string & amiibo_file);
    Info LoadAmiibo(std::span<u8> data);
    Info ReloadAmiibo();
    Info CloseAmiibo();

    std::string GetLastFilePath() const;

private:
    static constexpr std::size_t AmiiboSize = 0x21C;
    static constexpr std::size_t AmiiboSizeWithoutPassword = AmiiboSize - 0x8;
    static constexpr std::size_t AmiiboSizeWithSignature = AmiiboSize + 0x20;
    static constexpr std::size_t MifareSize = 0x400;

    std::string file_path{};
    State state{State::Disabled};
    std::vector<u8> nfc_data;
    NfcStatus status;
    PollingMode polling_mode{PollingMode::Passive};
};
