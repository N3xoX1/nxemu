// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/service/nvdrv/devices/nvhost_nvdec.h"
#include "core/core.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/devices/ioctl_serialization.h"
#include "core/save_state/archive.h"
#include "module_common/log.h"
#include "module_common/assert_format.h"

namespace Service::Nvidia::Devices
{

nvhost_nvdec::nvhost_nvdec(Core::System & system_, NvCore::Container & core_) :
    nvhost_nvdec_common{system_, core_, NvCore::ChannelType::NvDec}
{
}
nvhost_nvdec::~nvhost_nvdec() = default;

NvResult nvhost_nvdec::Ioctl1(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                              std::span<uint8_t> output)
{
    switch (command.group)
    {
    case 0x0:
        switch (command.cmd)
        {
        case 0x1:
        {
            auto & host1x_file = core.Host1xDeviceFile();
            if (!host1x_file.fd_to_id.contains(fd))
            {
                host1x_file.fd_to_id[fd] = host1x_file.nvdec_next_id++;
            }
            return WrapFixedVariable(this, &nvhost_nvdec::Submit, input, output, fd);
        }
        case 0x2:
            return WrapFixed(this, &nvhost_nvdec::GetSyncpoint, input, output);
        case 0x3:
            return WrapFixed(this, &nvhost_nvdec::GetWaitbase, input, output);
        case 0x7:
            return WrapFixed(this, &nvhost_nvdec::SetSubmitTimeout, input, output);
        case 0x9:
            return WrapFixedVariable(this, &nvhost_nvdec::MapBuffer, input, output, fd);
        case 0xa:
            return WrapFixedVariable(this, &nvhost_nvdec::UnmapBuffer, input, output);
        default:
            break;
        }
        break;
    case 'H':
        switch (command.cmd)
        {
        case 0x1:
            return WrapFixed(this, &nvhost_nvdec::SetNVMAPfd, input, output);
        default:
            break;
        }
        break;
    }

    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

NvResult nvhost_nvdec::Ioctl2(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                              std::span<const uint8_t> inline_input, std::span<uint8_t> output)
{
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

NvResult nvhost_nvdec::Ioctl3(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                              std::span<uint8_t> output, std::span<uint8_t> inline_output)
{
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

void nvhost_nvdec::OnOpen(NvCore::SessionId session_id, DeviceFD fd)
{
    LOG_INFO(Service_NVDRV, "NVDEC video stream started");
    system.SetNVDECActive(true);
    sessions[fd] = core.GetSessionReference(session_id);
}

void nvhost_nvdec::OnClose(DeviceFD fd)
{
    LOG_INFO(Service_NVDRV, "NVDEC video stream ended");
    auto & host1x_file = core.Host1xDeviceFile();
    const auto iter = host1x_file.fd_to_id.find(fd);
    if (iter != host1x_file.fd_to_id.end())
    {
        system.GetVideo().ClearCdmaInstance(iter->second);
    }
    auto it = sessions.find(fd);
    if (it != sessions.end())
    {
        sessions.erase(it);
    }
    // A game may open more than one stream for a video; it plays until the last one closes
    system.SetNVDECActive(!sessions.empty());
}

void nvhost_nvdec::Serialize(SaveState::Archive& ar) {
    SerializeCommon(ar);
    if (ar.IsLoading()) {
        system.SetNVDECActive(!sessions.empty());
    }
}

} // namespace Service::Nvidia::Devices
