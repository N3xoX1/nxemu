// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <mutex>
#include <set>
#include <string>
#include <utility>

#include "yuzu_common/logging/log.h"
#include "core/hle/service/nvdrv/devices/nvdevice.h"

namespace Service::Nvidia::Devices {

// Switch 2 NvRm uses ioctls Switch 1 never had. Echoing the input keeps the fields of in/out ioctls,
// which lets device setup continue.
inline NvResult EchoSwitch2Ioctl(std::string_view device, Ioctl command, std::span<const uint8_t> input,
                                 std::span<uint8_t> output, std::span<uint8_t> inline_output = {}) {
    static std::mutex logged_mutex;
    static std::set<std::pair<std::string, uint32_t>> logged;
    {
        std::scoped_lock lock{logged_mutex};
        if (logged.emplace(std::string{device}, command.raw).second) {
            LOG_WARNING(Service_NVDRV, "(STUBBED) Switch 2 {} ioctl={:08X} group={:01X} command={:02X}",
                        device, command.raw, command.group, command.cmd);
        }
    }
    std::ranges::fill(output, uint8_t{0});
    std::copy_n(input.begin(), std::min(input.size(), output.size()), output.begin());
    std::ranges::fill(inline_output, uint8_t{0});
    return NvResult::Success;
}

// A device node Switch 2 drivers open that Switch 1 never had, such as /dev/nvhost-tsg-gpu.
class switch2_stub_device final : public nvdevice {
public:
    explicit switch2_stub_device(Core::System& system_, std::string name_)
        : nvdevice{system_}, name{std::move(name_)} {}

    NvResult Ioctl1(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                    std::span<uint8_t> output) override {
        return EchoSwitch2Ioctl(name, command, input, output);
    }
    NvResult Ioctl2(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                    std::span<const uint8_t> inline_input, std::span<uint8_t> output) override {
        return EchoSwitch2Ioctl(name, command, input, output);
    }
    NvResult Ioctl3(DeviceFD fd, Ioctl command, std::span<const uint8_t> input, std::span<uint8_t> output,
                    std::span<uint8_t> inline_output) override {
        return EchoSwitch2Ioctl(name, command, input, output, inline_output);
    }

    void OnOpen(NvCore::SessionId session_id, DeviceFD fd) override {}
    void OnClose(DeviceFD fd) override {}

private:
    std::string name;
};

} // namespace Service::Nvidia::Devices
