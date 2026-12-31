// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/service.h"
#include "core/hle/service/switch2/native_objects.h"

namespace Core::Timing {
struct EventType;
}

namespace Kernel {
class KEvent;
}

namespace Service::Nvidia {
class Module;
}

namespace Service::Switch2 {

// nn::vi2::sdk, handed out by gsv 305.
class IVi2Session final : public ServiceFramework<IVi2Session> {
public:
    IVi2Session(Core::System& system_, std::shared_ptr<NativeObjects> native_objects);
    ~IVi2Session() override;

private:
    static constexpr uint32_t NATIVE_EVENT_COUNT = 16;
    static constexpr uint32_t TIMESTAMP_RECORDER_COUNT = 7;

    void Handshake(HLERequestContext& ctx);
    void ReturnOne(HLERequestContext& ctx);
    void GetTimestampRecorderCount(HLERequestContext& ctx);
    void GetRecordedTimestamps(HLERequestContext& ctx);
    void ReturnNewEvent(HLERequestContext& ctx);
    void AcquireNativeEvent(HLERequestContext& ctx);
    void DuplicateNativeEvent(HLERequestContext& ctx);
    void ReplyNativeEvent(HLERequestContext& ctx, uint32_t index);
    void BindVsyncEvent(HLERequestContext& ctx);
    void BindChangeEvent(HLERequestContext& ctx);
    void UnbindNativeEvent(HLERequestContext& ctx);
    void SetVsyncBound(uint32_t index, bool bound);
    void QueryDisplayRefreshRate(HLERequestContext& ctx);
    void QueryDisplayHdrStatus(HLERequestContext& ctx);
    void QueryDisplayHdrPaperWhite(HLERequestContext& ctx);
    void GetBufferMaxResolution(HLERequestContext& ctx);
    void GetLayerBufferBits(HLERequestContext& ctx);
    void CancelClientBuffer(HLERequestContext& ctx);
    void PresentClientBuffer(HLERequestContext& ctx);

    void WaitForFence(uint32_t syncpoint, uint32_t value);
    void Composite(uint32_t image_id, uint32_t syncpoint, uint32_t value, uint32_t shown_size, uint32_t flags);
    void PacePresent(uint32_t timing);

    KernelHelpers::ServiceContext m_context;
    std::shared_ptr<NativeObjects> m_native_objects;
    std::shared_ptr<Nvidia::Module> m_nvdrv;

    std::mutex m_vsync_mutex;
    uint32_t m_vsync_bound{};
    std::array<Kernel::KEvent*, NATIVE_EVENT_COUNT> m_native_events{};
    std::shared_ptr<Core::Timing::EventType> m_vsync_timer;

    std::vector<Kernel::KEvent*> m_other_events;
    Kernel::KEvent* m_fence_event{};
    std::chrono::nanoseconds m_next_present{};
    std::array<std::optional<uint64_t>, TIMESTAMP_RECORDER_COUNT> m_recorded_ticks{};
};

} // namespace Service::Switch2
