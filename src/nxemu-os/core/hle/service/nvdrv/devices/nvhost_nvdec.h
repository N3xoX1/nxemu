// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include "core/hle/service/nvdrv/devices/nvhost_nvdec_common.h"

namespace Service::Nvidia::Devices {

class nvhost_nvdec final : public nvhost_nvdec_common {
public:
    explicit nvhost_nvdec(Core::System& system_, NvCore::Container& core);
    ~nvhost_nvdec() override;

    NvResult Ioctl1(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                    std::span<uint8_t> output) override;
    NvResult Ioctl2(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                    std::span<const uint8_t> inline_input, std::span<uint8_t> output) override;
    NvResult Ioctl3(DeviceFD fd, Ioctl command, std::span<const uint8_t> input, std::span<uint8_t> output,
                    std::span<uint8_t> inline_output) override;

    void OnOpen(NvCore::SessionId session_id, DeviceFD fd) override;
    void OnClose(DeviceFD fd) override;
    void Serialize(SaveState::Archive& ar) override;
};

} // namespace Service::Nvidia::Devices
