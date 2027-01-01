// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <boost/container/small_vector.hpp>

#include "module_common/assert_format.h"
#include "module_common/log.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/frame_step.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/nvmap.h"
#include "core/hle/service/nvdrv/devices/nvdisp_disp0.h"
#include "core/hle/service/nvdrv/nvdata.h"
#include "core/perf_stats.h"
#include <nxemu-module-spec/video.h>
#ifdef __ANDROID__
#include "os_settings.h"
#include "core/hle/service/nvdrv/devices/frame_interval.h"
#include "core/save_state/archive.h"
#include <nxemu-video/video_settings_identifiers.h>

extern IModuleSettings* g_settings;
#endif

namespace Service::Nvidia::Devices {

namespace {

VideoBlendMode ConvertBlending(Service::Nvnflinger::LayerBlending blending) {
    switch (blending) {
    case Service::Nvnflinger::LayerBlending::None:
    default:
        return VideoBlendMode::Opaque;
    case Service::Nvnflinger::LayerBlending::Premultiplied:
        return VideoBlendMode::Premultiplied;
    case Service::Nvnflinger::LayerBlending::Coverage:
        return VideoBlendMode::Coverage;
    }
}

} // namespace

nvdisp_disp0::nvdisp_disp0(Core::System& system_, NvCore::Container& core)
    : nvdevice{system_}, container{core}, nvmap{core.GetNvMapFile()} {}
nvdisp_disp0::~nvdisp_disp0() = default;

NvResult nvdisp_disp0::Ioctl1(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                              std::span<uint8_t> output) {
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

NvResult nvdisp_disp0::Ioctl2(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                              std::span<const uint8_t> inline_input, std::span<uint8_t> output) {
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

NvResult nvdisp_disp0::Ioctl3(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                              std::span<uint8_t> output, std::span<uint8_t> inline_output) {
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

void nvdisp_disp0::OnOpen(NvCore::SessionId session_id, DeviceFD fd) {}
void nvdisp_disp0::OnClose(DeviceFD fd) {}

void nvdisp_disp0::Composite(std::span<const Nvnflinger::HwcLayer> sorted_layers,
                            uint32_t swap_interval, float compose_speed_scale, bool early) {
    uint32_t frame_interval_ns = 0;
#ifdef __ANDROID__
    // Match VI's requested cadence and speed controls, including video playback.
    float speed_scale = osSettings.use_speed_limit
                            ? (osSettings.speed_limit / 100.f) * compose_speed_scale
                            : 0.f;
    if (system.GetNVDECActive() &&
        osSettings.use_video_framerate) {
        speed_scale = 1.f;
    }
    frame_interval_ns = Common::Android::FrameIntervalNs(swap_interval, speed_scale);
#endif
    std::vector<VideoFramebufferConfig> output_layers;
    std::vector<VideoNvFence> output_fences;
    output_layers.reserve(sorted_layers.size());
    output_fences.reserve(sorted_layers.size());

    for (auto& layer : sorted_layers) {
        output_layers.emplace_back(VideoFramebufferConfig{
            .address = nvmap.GetHandleAddress(layer.buffer_handle),
            .offset = layer.offset,
            .width = layer.width,
            .height = layer.height,
            .stride = layer.stride,
            .pixelFormat = static_cast<VideoPixelFormat>(layer.format),
            .transformFlags = static_cast<VideoTransformFlags>(layer.transform),
            .cropLeft = layer.crop_rect.left,
            .cropTop = layer.crop_rect.top,
            .cropRight = layer.crop_rect.right,
            .cropBottom = layer.crop_rect.bottom,
            .blending = ConvertBlending(layer.blending),
            .frameIntervalNs = frame_interval_ns,
        });

        // The count comes from the guest's queued buffer
        const size_t num_fences =
            std::min<size_t>(layer.acquire_fence.num_fences, layer.acquire_fence.fences.size());
        for (size_t i = 0; i < num_fences; i++) {
            const auto& fence = layer.acquire_fence.fences[i];
            if (fence.id < 0) {
                continue;
            }
            if (static_cast<uint32_t>(fence.id) >= MaxSyncPoints) {
                LOG_WARNING(Service_NVDRV, "Ignoring invalid display acquire fence id={} value={}",
                            fence.id, fence.value);
                continue;
            }

            output_fences.emplace_back(VideoNvFence{
                .id = fence.id,
                .value = fence.value,
            });
        }
    }

    system.GetVideo().RequestComposite(output_layers.data(), (uint32_t)output_layers.size(), output_fences.data(), (uint32_t)output_fences.size());
    // The game gets its next time step at the refresh, as if the frame had been shown then
    if (!early) {
        system.FrameStep().OnPresent(system.ApplicationMemory(), system.GetNVDECActive());
    }
    system.GetPerfStats().EndSystemFrame();
    system.GetPerfStats().BeginSystemFrame();
}

void nvdisp_disp0::OnEarlyFrameAcquired() {
    system.FrameStep().OnPresent(system.ApplicationMemory(), system.GetNVDECActive());
}

void nvdisp_disp0::WaitForComposite() {
    system.GetVideo().WaitForComposite();
}

void nvdisp_disp0::CancelPendingComposite() {
    system.GetVideo().CancelPendingComposite();
}

Kernel::KEvent* nvdisp_disp0::QueryEvent(uint32_t event_id) {
    LOG_CRITICAL(Service_NVDRV, "Unknown DISP Event {}", event_id);
    return nullptr;
}

void nvdisp_disp0::Serialize(SaveState::Archive& ar) {
    // Nothing: what is shown belongs to nvnflinger.
}

} // namespace Service::Nvidia::Devices
