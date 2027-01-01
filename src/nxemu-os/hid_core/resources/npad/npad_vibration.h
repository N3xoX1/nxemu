// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <mutex>

#include <cstdint>
#include "core/hle/result.h"

namespace Service::Set {
class ISystemSettingsServer;
}

namespace SaveState {
class Archive;
}

namespace Service::HID {

class NpadVibration final {
public:
    explicit NpadVibration();
    ~NpadVibration();

    Result Activate();
    Result Deactivate();

    Result SetSettingsService(std::shared_ptr<Service::Set::ISystemSettingsServer> settings);
    Result SetVibrationMasterVolume(float master_volume);
    Result GetVibrationVolume(float& out_volume) const;
    Result GetVibrationMasterVolume(float& out_volume) const;

    Result BeginPermitVibrationSession(uint64_t aruid);
    Result EndPermitVibrationSession();

    uint64_t GetSessionAruid() const;

    void Serialize(SaveState::Archive& ar);

private:
    float volume{};
    uint64_t session_aruid{};
    mutable std::mutex mutex;

    std::shared_ptr<Service::Set::ISystemSettingsServer> m_set_sys;
};

} // namespace Service::HID
