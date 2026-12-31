// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <span>
#include <string>
#include <vector>

#include <cstdint>
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/nvdata.h"

namespace Core {
class System;
}

namespace Kernel {
class KEvent;
}

namespace SaveState {
class Archive;
}

namespace Service::Nvidia::Devices {

class nvhost_gpu;

struct SyncpointWaitParams {
    uint32_t id;
    uint32_t threshold;
    uint32_t timeout_ms;
};

/// Represents an abstract nvidia device node. It is to be subclassed by concrete device nodes to
/// implement the ioctl interface.
class nvdevice {
public:
    explicit nvdevice(Core::System& system_) : system{system_} {}
    virtual ~nvdevice() = default;

    // Only nvhost-ctrl recognizes these commands; other devices may reuse their numbers.
    virtual std::optional<SyncpointWaitParams> GetSyncpointWait(
        Ioctl command, std::span<const uint8_t> input) const {
        return std::nullopt;
    }

    // Checked channel access without RTTI (disabled by the Windows build).
    virtual nvhost_gpu* AsGpuChannel() {
        return nullptr;
    }

    /**
     * Handles an ioctl1 request.
     * @param command The ioctl command id.
     * @param input A buffer containing the input data for the ioctl.
     * @param output A buffer where the output data will be written to.
     * @returns The result code of the ioctl.
     */
    virtual NvResult Ioctl1(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                            std::span<uint8_t> output) = 0;

    /**
     * Handles an ioctl2 request.
     * @param command The ioctl command id.
     * @param input A buffer containing the input data for the ioctl.
     * @param inline_input A buffer containing the input data for the ioctl which has been inlined.
     * @param output A buffer where the output data will be written to.
     * @returns The result code of the ioctl.
     */
    virtual NvResult Ioctl2(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                            std::span<const uint8_t> inline_input, std::span<uint8_t> output) = 0;

    /**
     * Handles an ioctl3 request.
     * @param command The ioctl command id.
     * @param input A buffer containing the input data for the ioctl.
     * @param output A buffer where the output data will be written to.
     * @param inline_output A buffer where the inlined output data will be written to.
     * @returns The result code of the ioctl.
     */
    virtual NvResult Ioctl3(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                            std::span<uint8_t> output, std::span<uint8_t> inline_output) = 0;

    /**
     * Called once a device is opened
     * @param fd The device fd
     */
    virtual void OnOpen(NvCore::SessionId session_id, DeviceFD fd) = 0;

    /**
     * Called once a device is closed
     * @param fd The device fd
     */
    virtual void OnClose(DeviceFD fd) = 0;

    virtual Kernel::KEvent* QueryEvent(uint32_t event_id) {
        return nullptr;
    }

    /**
     * Saves or loads what the ioctls changed. The device was just made when it is loaded, and OnOpen
     * is not called.
     */
    virtual void Serialize(SaveState::Archive& ar) = 0;

    /// The path that the device was opened with
    const std::string& Name() const {
        return name;
    }
    void SetName(const std::string& name_) {
        name = name_;
    }

protected:
    Core::System& system;

private:
    std::string name;
};

} // namespace Service::Nvidia::Devices
