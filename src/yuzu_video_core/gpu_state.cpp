// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/gpu_state.h"

#include <exception>
#include <memory>
#include <mutex>
#include <vector>

#include "common/state_archive.h"
#include "yuzu_video_core/capture/gpu_capture_state.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dma_pusher.h"
#include "yuzu_video_core/engines/fermi_2d.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/kepler_memory.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/maxwell_dma.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/renderer_base.h"
#include "yuzu_video_core/texture_cache/cpu_read_textures.h"

namespace Tegra
{

namespace
{

void SerializeChannel(GPU & gpu, MemoryManagerRegistry & address_spaces, std::shared_ptr<Control::ChannelState> channel, Common::StateArchive & ar)
{
    int32_t id = channel ? channel->bind_id : 0;
    bool is_initialized = channel && channel->initialized;
    uint32_t address_space = channel ? address_spaces.IdOf(channel->memory_manager.get()) : 0;
    uint64_t program_id = channel ? channel->program_id : 0;
    ar(id, is_initialized, address_space, program_id);
    if (ar.IsLoading())
    {
        channel = gpu.RemakeChannel(id);
        channel->memory_manager = address_spaces.GetMemoryManager(address_space);
    }
    if (!is_initialized)
    {
        return;
    }

    std::vector<uint8_t> registers;
    if (ar.IsSaving())
    {
        VideoCapture::StateAccess::SaveChannel(*channel, registers);
    }
    ar(registers);
    if (ar.IsLoading())
    {
        if (!channel->memory_manager)
        {
            throw Common::StateError("The state is damaged: a GPU channel has no address space");
        }
        gpu.InitChannel(*channel, program_id);
        gpu.BindChannel(*channel);
        if (!VideoCapture::StateAccess::LoadChannel(*channel, registers))
        {
            throw Common::StateError("The state was made by another version of the GPU emulation");
        }
    }
    channel->dma_pusher->SerializeHeldWrites(ar);
}

void Serialize(GPU & gpu, MemoryManagerRegistry & address_spaces, Common::StateArchive & ar)
{
    if (ar.IsSaving())
    {
        gpu.FlushAllToGuest();
    }
    Host1x::Host1x & host1x = gpu.Host1x();
    ar.Section("syncpoints", 1, [&](uint32_t) { ar(host1x.GetSyncpointManager()); });
    ar.Section("device memory", 1, [&](uint32_t) {
        std::scoped_lock lock{host1x.MemoryMutex()};
        ar(host1x.MemoryManager(), host1x.Allocator(), host1x.GMMU());
    });
    ar.Section("address spaces", 1, [&](uint32_t) {
        address_spaces.Serialize(ar, host1x.MemoryManager(), gpu.Renderer().ReadRasterizer());
    });
    ar.Section("channels", 1, [&](uint32_t) {
        std::vector<std::shared_ptr<Control::ChannelState>> channels = gpu.ChannelStates();
        channels.resize(ar.Count(channels.size()));
        for (const std::shared_ptr<Control::ChannelState> & channel : channels)
        {
            SerializeChannel(gpu, address_spaces, ar.IsSaving() ? channel : nullptr, ar);
        }
    });
    ar.Section("textures the CPU reads", 1, [&](uint32_t) {
        VideoCommon::CpuReadTextures not_followed;
        VideoCommon::CpuReadTextures * const textures = gpu.CpuReadTextures();
        ar(textures ? *textures : not_followed);
    });
    ar.Section("video decoders", 1, [&](uint32_t) { gpu.SerializeVideoDecoders(ar); });
}

} // namespace

void SerializeGpuState(GPU & gpu, MemoryManagerRegistry & address_spaces, Common::StateArchive & ar)
{
    // An exception may not leave the GPU thread.
    std::exception_ptr error;
    gpu.RunOnGpuThread([&] {
        try
        {
            Serialize(gpu, address_spaces, ar);
        }
        catch (...)
        {
            error = std::current_exception();
        }
    });
    if (error)
    {
        std::rethrow_exception(error);
    }
}

} // namespace Tegra
