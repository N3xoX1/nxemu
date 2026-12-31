// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>

#include <fmt/format.h>
#include <nxemu-module-spec/video.h>

#include "yuzu_common/nvdata.h"
#include "yuzu_common/logging/log.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/frame_step.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_hardware_timer.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_synchronization_object.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc_results.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/sm/sm.h"
#include "core/hle/service/switch2/native_image_layout.h"
#include "core/hle/service/switch2/switch2_ipc.h"
#include "core/hle/service/switch2/vi2_session.h"
#include "core/perf_stats.h"
#include "os_settings.h"

namespace Service::Switch2 {

namespace {

constexpr uint32_t HOST_SYNCPOINT_COUNT = 192;
constexpr uint32_t DISPLAY_REFRESH_RATE = 60;
constexpr std::chrono::nanoseconds VSYNC_INTERVAL{std::chrono::nanoseconds{std::chrono::seconds{1}} / DISPLAY_REFRESH_RATE};

// Every buffer slot: presents finish with their image before they reply, so none is ever held.
constexpr uint32_t ALL_BUFFER_SLOTS = 0x7fff;

} // namespace

IVi2Session::IVi2Session(Core::System& system_, std::shared_ptr<NativeObjects> native_objects)
    : ServiceFramework{system_, "nx2:vi2"}, m_context{system_, "nx2:vi2"},
      m_native_objects{std::move(native_objects)},
      m_nvdrv{system_.ServiceManager().GetService<Nvidia::NVDRV>("nvdrv", true)->GetModule()},
      m_fence_event{m_context.CreateEvent("nx2:vi2:PresentFence")} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, &IVi2Session::Handshake, "Handshake"},
        {1, &IVi2Session::ReturnOne, "Unknown1"},
        {3, &IVi2Session::ReturnOne, "GetDisplayCount"},
        {5, &IVi2Session::GetTimestampRecorderCount, "GetTimestampRecorderCount"},
        {11, &IVi2Session::ReturnNewEvent, "Unknown11"},
        {13, &IVi2Session::StubReplyZeroed, "Unknown13"},
        {31, &IVi2Session::AcquireNativeEvent, "AcquireNativeEvent"},
        {32, &IVi2Session::DuplicateNativeEvent, "DuplicateNativeEvent"},
        {51, &IVi2Session::StubReplyZeroed, "Unknown51"},
        {53, &IVi2Session::GetRecordedTimestamps, "GetRecordedTimestamps"},
        {101, &IVi2Session::StubReplyZeroed, "Unknown101"},
        {102, &IVi2Session::StubReplyZeroed, "Unknown102"},
        {103, &IVi2Session::QueryDisplayRefreshRate, "QueryDisplayRefreshRate"},
        {104, &IVi2Session::QueryDisplayHdrStatus, "QueryDisplayHdrStatus"},
        {105, &IVi2Session::QueryDisplayHdrPaperWhite, "QueryDisplayHdrPaperWhite"},
        {106, &IVi2Session::GetBufferMaxResolution, "GetBufferMaxResolution"},
        {107, &IVi2Session::StubReplyZeroed, "Unknown107"},
        {108, &IVi2Session::StubReplyZeroed, "Unknown108"},
        {111, &IVi2Session::StubReplyZeroed, "Unknown111"},
        {112, &IVi2Session::StubReplyZeroed, "Unknown112"},
        {113, &IVi2Session::StubReplyZeroed, "Unknown113"},
        {201, &IVi2Session::StubReplyZeroed, "Unknown201"},
        {202, &IVi2Session::StubReplyZeroed, "Unknown202"},
        {212, &IVi2Session::GetLayerBufferBits, "GetLayerBufferBits"},
        {228, &IVi2Session::CancelClientBuffer, "CancelClientBuffer"},
        {229, &IVi2Session::PresentClientBuffer, "PresentClientBuffer"},
        {230, &IVi2Session::StubReplyZeroed, "Unknown230"},
        {231, &IVi2Session::StubReplyZeroed, "Unknown231"},
        {232, &IVi2Session::StubReplyZeroed, "Unknown232"},
        {251, &IVi2Session::StubReplyZeroed, "Unknown251"},
        {252, &IVi2Session::StubReplyZeroed, "Unknown252"},
        {261, &IVi2Session::BindVsyncEvent, "BindDisplayVsyncEvent"},
        {262, &IVi2Session::UnbindNativeEvent, "UnbindDisplayVsyncEvent"},
        {263, &IVi2Session::BindChangeEvent, "BindDisplayRefreshRateEvent"},
        {264, &IVi2Session::UnbindNativeEvent, "UnbindDisplayRefreshRateEvent"},
        {265, &IVi2Session::BindChangeEvent, "BindDisplayHdrStatusEvent"},
        {266, &IVi2Session::UnbindNativeEvent, "UnbindDisplayHdrStatusEvent"},
        {267, &IVi2Session::BindChangeEvent, "BindDisplayHdrPaperWhiteEvent"},
        {268, &IVi2Session::UnbindNativeEvent, "UnbindDisplayHdrPaperWhiteEvent"},
        {269, &IVi2Session::BindChangeEvent, "BindDisplayBufferMaxResolutionEvent"},
        {270, &IVi2Session::UnbindNativeEvent, "UnbindDisplayBufferMaxResolutionEvent"},
        {271, &IVi2Session::BindChangeEvent, "BindDisplayModeCapabilityEvent"},
        {272, &IVi2Session::UnbindNativeEvent, "UnbindDisplayModeCapabilityEvent"},
        {301, &IVi2Session::StubReplyZeroed, "Unknown301"},
        {302, &IVi2Session::StubReplyZeroed, "Unknown302"},
        {351, &IVi2Session::StubReplyZeroed, "Unknown351"},
        {352, &IVi2Session::StubReplyZeroed, "Unknown352"},
        {353, &IVi2Session::StubReplyZeroed, "Unknown353"},
        {354, &IVi2Session::StubReplyZeroed, "Unknown354"},
        {355, &IVi2Session::StubReplyZeroed, "Unknown355"},
        {356, &IVi2Session::StubReplyZeroed, "Unknown356"},
        {358, &IVi2Session::StubReplyZeroed, "Unknown358"},
        {359, &IVi2Session::StubReplyZeroed, "Unknown359"},
    };
    // clang-format on
    RegisterHandlersTipc(functions);
}

IVi2Session::~IVi2Session() {
    if (m_vsync_timer) {
        system.CoreTiming().UnscheduleEvent(m_vsync_timer);
    }
    for (Kernel::KEvent* event : m_native_events) {
        if (event != nullptr) {
            m_context.CloseEvent(event);
        }
    }
    for (Kernel::KEvent* event : m_other_events) {
        m_context.CloseEvent(event);
    }
    m_context.CloseEvent(m_fence_event);
}

void IVi2Session::Handshake(HLERequestContext& ctx) {
    TipcHandshake(ctx);
}

void IVi2Session::ReturnOne(HLERequestContext& ctx) {
    TipcReplyWords(ctx, {1});
}

// nn::vi's LayerHistory creates exactly this many recorders.
void IVi2Session::GetTimestampRecorderCount(HLERequestContext& ctx) {
    TipcReplyWords(ctx, {TIMESTAMP_RECORDER_COUNT});
}

// 53(out buffer, uint32_t recorder, uint64_t checkpoint bits, uint64_t max count): one uint64_t tick per checkpoint bit, then
// the uint64_t byte count written and a "still pending" flag.
void IVi2Session::GetRecordedTimestamps(HLERequestContext& ctx) {
    constexpr uint64_t CHECKPOINT_MASK = 0x1f;
    const uint32_t* words = ctx.CommandBuffer();
    const uint32_t recorder = words[5];
    const uint64_t checkpoints = MakeU64(words[6], words[7]) & CHECKPOINT_MASK;
    const uint64_t max_count = MakeU64(words[8], words[9]);
    if (recorder >= m_recorded_ticks.size() || !m_recorded_ticks[recorder]) {
        TipcReplyWords(ctx, {0, 0, 1});
        return;
    }
    const uint64_t count = std::min<uint64_t>(std::popcount(checkpoints), max_count);
    const std::vector<uint64_t> ticks(count, *m_recorded_ticks[recorder]);
    const size_t size = std::min(ticks.size() * sizeof(uint64_t), ctx.GetWriteBufferSize(0));
    if (size != 0) {
        ctx.WriteBufferB(ticks.data(), size, 0);
    }
    TipcReplyWords(ctx, {static_cast<uint32_t>(size), 0, 0});
}

void IVi2Session::ReturnNewEvent(HLERequestContext& ctx) {
    Kernel::KEvent* event = m_context.CreateEvent(fmt::format("nx2:vi2:Event{}", m_other_events.size()));
    m_other_events.push_back(event);
    IPC::ResponseBuilder rb{ctx, 2, 1, 0};
    rb.Push(ResultSuccess);
    rb.PushCopyObjects(event->GetReadableEvent());
}

// A slot fires on every vblank until it is bound to something else.
void IVi2Session::ReplyNativeEvent(HLERequestContext& ctx, uint32_t index) {
    if (m_native_events[index] == nullptr) {
        m_native_events[index] = m_context.CreateEvent(fmt::format("nx2:vi2:NativeEvent{}", index));
        SetVsyncBound(index, true);
    }
    if (!m_vsync_timer) {
        m_vsync_timer = Core::Timing::CreateEvent("nx2:vi2:Vsync", [this](int64_t, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
            std::scoped_lock lock{m_vsync_mutex};
            for (uint32_t i = 0; i < NATIVE_EVENT_COUNT; ++i) {
                if ((m_vsync_bound >> i) & 1) {
                    m_native_events[i]->Signal();
                }
            }
            return std::nullopt;
        });
        system.CoreTiming().ScheduleLoopingEvent(VSYNC_INTERVAL, VSYNC_INTERVAL, m_vsync_timer);
    }
    IPC::ResponseBuilder rb{ctx, 2, 1, 0};
    rb.Push(ResultSuccess);
    rb.PushCopyObjects(m_native_events[index]->GetReadableEvent());
}

void IVi2Session::AcquireNativeEvent(HLERequestContext& ctx) {
    const uint32_t index = ctx.CommandBuffer()[2];
    if (index >= m_native_events.size()) {
        TipcReplyResult(ctx, ResultUnknown);
        return;
    }
    ReplyNativeEvent(ctx, index);
}

// 32(copy handle, uint32_t index): the client hands back its handle for an acquired slot.
void IVi2Session::DuplicateNativeEvent(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    const uint32_t index = words[TipcDataOffset(words)];
    if (index >= m_native_events.size()) {
        TipcReplyResult(ctx, ResultUnknown);
        return;
    }
    ReplyNativeEvent(ctx, index);
}

void IVi2Session::SetVsyncBound(uint32_t index, bool bound) {
    std::scoped_lock lock{m_vsync_mutex};
    const uint32_t bit = 1U << index;
    m_vsync_bound = bound ? (m_vsync_bound | bit) : (m_vsync_bound & ~bit);
}

// The bind commands all take (uint64_t display name, uint32_t index).
void IVi2Session::BindVsyncEvent(HLERequestContext& ctx) {
    const uint32_t index = ctx.CommandBuffer()[4];
    if (index < m_native_events.size() && m_native_events[index] != nullptr) {
        SetVsyncBound(index, true);
    }
    TipcReplyWords(ctx, {});
}

// Display properties never change here; signal once so the game reads the current state.
void IVi2Session::BindChangeEvent(HLERequestContext& ctx) {
    const uint32_t index = ctx.CommandBuffer()[4];
    if (index < m_native_events.size() && m_native_events[index] != nullptr) {
        SetVsyncBound(index, false);
        m_native_events[index]->Signal();
    }
    TipcReplyWords(ctx, {});
}

void IVi2Session::UnbindNativeEvent(HLERequestContext& ctx) {
    const uint32_t index = ctx.CommandBuffer()[4];
    if (index < m_native_events.size() && m_native_events[index] != nullptr) {
        SetVsyncBound(index, false);
    }
    TipcReplyWords(ctx, {});
}

// uint32_t rate in Hz, then a bool; nn::vi only accepts -1, 60 and 120.
void IVi2Session::QueryDisplayRefreshRate(HLERequestContext& ctx) {
    TipcReplyWords(ctx, {DISPLAY_REFRESH_RATE, 0});
}

// uint64_t output format, uint16_t peak luminance in nits.
void IVi2Session::QueryDisplayHdrStatus(HLERequestContext& ctx) {
    constexpr uint32_t OUTPUT_FORMAT_SDR = 1;
    constexpr uint32_t SDR_PEAK_NITS = 100;
    TipcReplyWords(ctx, {OUTPUT_FORMAT_SDR, 0, SDR_PEAK_NITS});
}

void IVi2Session::QueryDisplayHdrPaperWhite(HLERequestContext& ctx) {
    constexpr uint32_t REFERENCE_WHITE_NITS = 203;
    TipcReplyWords(ctx, {REFERENCE_WHITE_NITS});
}

// Games pick their output size from the mode: 2 is 1920x1080, 4 is 2560x1440 and up.
void IVi2Session::GetBufferMaxResolution(HLERequestContext& ctx) {
    constexpr uint32_t MODE_1080P = 2;
    constexpr uint32_t MODE_1440P = 4;
    const bool docked = osSettings.use_docked_mode == DockedMode::Docked;
    TipcReplyWords(ctx, {docked ? MODE_1440P : MODE_1080P, 0});
}

void IVi2Session::GetLayerBufferBits(HLERequestContext& ctx) {
    TipcReplyWords(ctx, {ALL_BUFFER_SLOTS, 0});
}

void IVi2Session::CancelClientBuffer(HLERequestContext& ctx) {
    TipcReplyWords(ctx, {ALL_BUFFER_SLOTS, 0, 0, 0, 0, 0});
}

// 229(uint64_t token, uint32_t slot, uint32_t image at word 5, ...): uint64_t free buffer slots, then the buffer's release
// fence, zero because the image is free as soon as this replies.
void IVi2Session::PresentClientBuffer(HLERequestContext& ctx) {
    constexpr uint32_t RECORDER_MASK = 0xf;
    const uint32_t* words = ctx.CommandBuffer();
    const uint32_t image_id = words[5];
    const uint32_t shown_size = words[7];
    const uint32_t flags = words[8];
    const uint32_t timing = words[12];
    const uint32_t recorder = words[18] & RECORDER_MASK;
    const uint32_t syncpoint = ~words[22];
    const uint32_t value = words[24];

    WaitForFence(syncpoint, value);
    Composite(image_id, syncpoint, value, shown_size, flags);
    PacePresent(timing);
    if (recorder != 0 && recorder <= m_recorded_ticks.size()) {
        m_recorded_ticks[recorder - 1] = system.CoreTiming().GetClockTicks();
    }
    TipcReplyWords(ctx, {ALL_BUFFER_SLOTS, 0, 0, 0, 0, 0});
}

// The game may reuse the frame's memory once the present returns. This runs on a guest core, so it waits in
// the guest kernel to let that core's other threads run.
void IVi2Session::WaitForFence(uint32_t syncpoint, uint32_t value) {
    constexpr int64_t FENCE_TIMEOUT_NS = 4'000'000'000;
    IVideo& video = system.GetVideo();
    const auto reached = [&] { return static_cast<int32_t>(video.GuestSyncpointValue(syncpoint) - value) >= 0; };
    if (syncpoint >= HOST_SYNCPOINT_COUNT || reached()) {
        return;
    }
    m_fence_event->Clear();
    const HostActionCallback on_reached = [](uint32_t, void* event) { static_cast<Kernel::KEvent*>(event)->Signal(); };
    const uint32_t handle = video.SyncpointRegisterGuestAction(syncpoint, value, on_reached, 0, m_fence_event);
    Kernel::KSynchronizationObject* object = &m_fence_event->GetReadableEvent();
    int32_t index = -1;
    Kernel::KSynchronizationObject::Wait(kernel, &index, &object, 1, kernel.HardwareTimer().GetTick() + FENCE_TIMEOUT_NS);
    if (handle != 0) {
        video.DeregisterGuestAction(syncpoint, handle);
    }
    if (!reached()) {
        LOG_WARNING(Service, "nx2:vi2 present fence ({}, {}) not reached, now {}", syncpoint, value, video.GuestSyncpointValue(syncpoint));
    }
}

void IVi2Session::Composite(uint32_t image_id, uint32_t syncpoint, uint32_t value, uint32_t shown_size, uint32_t flags) {
    constexpr uint32_t FLAG_FLIP_V = 1U << 18;
    constexpr uint32_t HANDHELD_WIDTH = 1920;
    constexpr uint32_t HANDHELD_HEIGHT = 1080;

    const std::optional<NativeObjects::ImageLocation> location = [&] {
        std::scoped_lock lock{m_native_objects->mutex};
        return m_native_objects->Locate(image_id);
    }();
    if (!location || location->address == 0) {
        LOG_WARNING(Service, "nx2:vi2 present: unknown image {}", image_id);
        return;
    }
    const uint64_t address = location->address + location->offset;
    Nvidia::NvCore::Switch2GpuMemory& gpu_memory = m_nvdrv->GetContainer().GetSwitch2GpuMemory();
    std::optional<DAddr> device_address = gpu_memory.DeviceAddressOfGpu(address);
    if (!device_address) {
        device_address = gpu_memory.DeviceAddressOfCpu(address);
    }
    if (!device_address) {
        LOG_WARNING(Service, "nx2:vi2 present: image {} at {:#x} is not mapped to the GPU", image_id, address);
        return;
    }

    const NativeImageLayout layout = CalculateNativeImageLayout(location->preference.data());
    const auto format = static_cast<NativeImageFormat>(location->preference[6]);
    // The present names the area the game drew, from the image's top-left corner.
    uint32_t crop_width = layout.width;
    uint32_t crop_height = layout.height;
    const uint32_t shown_width = (shown_size & 0xFFFF) + 1;
    const uint32_t shown_height = (shown_size >> 16) + 1;
    if (shown_size != 0 && shown_width <= layout.width && shown_height <= layout.height) {
        crop_width = shown_width;
        crop_height = shown_height;
    }
    if (osSettings.use_docked_mode != DockedMode::Docked) {
        crop_width = std::min(crop_width, HANDHELD_WIDTH);
        crop_height = std::min(crop_height, HANDHELD_HEIGHT);
    }

    android::PixelFormat pixel_format = android::PixelFormat::Rgba8888;
    if (format == NativeImageFormat::Rgba16Float) {
        pixel_format = android::PixelFormat::RgbaFp16;
    } else if (format == NativeImageFormat::Rgb10A2) {
        pixel_format = android::PixelFormat::Rgba1010102;
    }
    const uint32_t bytes_per_pixel = format == NativeImageFormat::Rgba16Float ? 8 : 4;
    const auto transform = (flags & FLAG_FLIP_V) != 0 ? android::BufferTransformFlags::FlipV : android::BufferTransformFlags::Unset;
    VideoFramebufferConfig layer{
        .address = *device_address,
        .offset = 0,
        .width = layout.width,
        .height = layout.height,
        .stride = static_cast<uint32_t>(layout.pitch / bytes_per_pixel),
        .pixelFormat = static_cast<uint32_t>(pixel_format),
        .transformFlags = static_cast<uint32_t>(transform),
        .cropLeft = 0,
        .cropTop = 0,
        .cropRight = static_cast<int32_t>(crop_width),
        .cropBottom = static_cast<int32_t>(crop_height),
        .blending = static_cast<uint32_t>(Tegra::BlendMode::Opaque),
        .blockHeightLog2 = layout.block_height_log2,
    };
    VideoNvFence fence{static_cast<int32_t>(syncpoint), value};
    system.GetVideo().RequestComposite(&layer, 1, &fence, syncpoint < HOST_SYNCPOINT_COUNT ? 1 : 0);
    system.FrameStep().OnPresent(system.ApplicationMemory(), system.GetNVDECActive());
    system.GetPerfStats().EndSystemFrame();
    system.GetPerfStats().BeginSystemFrame();
}

// timing is the swap interval in vblanks above the refresh rate in Hz. A present returns at its vblank.
void IVi2Session::PacePresent(uint32_t timing) {
    constexpr uint32_t MAX_SWAP_INTERVAL = 4;
    if (!osSettings.use_speed_limit || osSettings.speed_limit == 0) {
        m_next_present = {};
        return;
    }
    const uint32_t swap_interval = std::clamp<uint32_t>(timing >> 16, 1, MAX_SWAP_INTERVAL);
    const std::chrono::nanoseconds interval = VSYNC_INTERVAL * swap_interval * 100 / osSettings.speed_limit;
    const std::chrono::nanoseconds now = system.CoreTiming().GetGlobalTimeNs();
    m_next_present += interval;
    // Too far from the schedule: a late frame is shown at once and a new schedule starts from
    // it, while one far ahead (a setting change) waits at most one interval.
    if (m_next_present + interval < now) {
        m_next_present = now;
    } else if (m_next_present > now + interval) {
        m_next_present = now + interval;
    }
    if (m_next_present > now) {
        static_cast<void>(Kernel::GetCurrentThread(kernel).Sleep(kernel.HardwareTimer().GetTick() + (m_next_present - now).count()));
    }
}

} // namespace Service::Switch2
