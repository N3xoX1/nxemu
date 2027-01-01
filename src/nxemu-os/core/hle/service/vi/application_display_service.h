// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <map>
#include <set>

#include "core/hle/service/cmif_types.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/os/event.h"
#include "core/hle/service/service.h"
#include "core/hle/service/vi/vi_types.h"

namespace Kernel {
class KReadableEvent;
}

namespace Service::Nvnflinger {
class IHOSBinderDriver;
}

namespace Service::VI {

class Container;
class IManagerDisplayService;
class ISystemDisplayService;

class IApplicationDisplayService final : public ServiceFramework<IApplicationDisplayService> {
public:
    IApplicationDisplayService(Core::System& system_, std::shared_ptr<Container> container);
    ~IApplicationDisplayService() override;

    std::shared_ptr<Container> GetContainer() const {
        return m_container;
    }

public:
    Result GetRelayService(Out<SharedPointer<Nvnflinger::IHOSBinderDriver>> out_relay_service);
    Result GetSystemDisplayService(
        Out<SharedPointer<ISystemDisplayService>> out_system_display_service);
    Result GetManagerDisplayService(
        Out<SharedPointer<IManagerDisplayService>> out_manager_display_service);
    Result GetIndirectDisplayTransactionService(
        Out<SharedPointer<Nvnflinger::IHOSBinderDriver>> out_indirect_display_transaction_service);
    Result OpenDisplay(Out<uint64_t> out_display_id, DisplayName display_name);
    Result OpenDefaultDisplay(Out<uint64_t> out_display_id);
    Result CloseDisplay(uint64_t display_id);
    Result SetDisplayEnabled(uint32_t state, uint64_t display_id);
    Result GetDisplayResolution(Out<int64_t> out_width, Out<int64_t> out_height, uint64_t display_id);
    Result SetLayerScalingMode(NintendoScaleMode scale_mode, uint64_t layer_id);
    Result ListDisplays(Out<uint64_t> out_count,
                        OutArray<DisplayInfo, BufferAttr_HipcMapAlias> out_displays);
    Result OpenLayer(Out<uint64_t> out_size, OutBuffer<BufferAttr_HipcMapAlias> out_native_window,
                     DisplayName display_name, uint64_t layer_id, ClientAppletResourceUserId aruid);
    Result CloseLayer(uint64_t layer_id);
    Result CreateStrayLayer(Out<uint64_t> out_layer_id, Out<uint64_t> out_size,
                            OutBuffer<BufferAttr_HipcMapAlias> out_native_window, uint32_t flags,
                            uint64_t display_id);
    Result DestroyStrayLayer(uint64_t layer_id);
    Result GetDisplayVsyncEvent(OutCopyHandle<Kernel::KReadableEvent> out_vsync_event,
                                uint64_t display_id);
    Result ConvertScalingMode(Out<ConvertedScaleMode> out_scaling_mode, NintendoScaleMode mode);
    Result Cmd2103(Out<std::array<uint8_t, 0x18>> out_unknown);
    Result GetIndirectLayerImageMap(
        Out<uint64_t> out_size, Out<uint64_t> out_stride,
        OutBuffer<BufferAttr_HipcMapTransferAllowsNonSecure | BufferAttr_HipcMapAlias> out_buffer,
        int64_t width, int64_t height, uint64_t indirect_layer_consumer_handle,
        ClientAppletResourceUserId aruid);
    Result GetIndirectLayerImageRequiredMemoryInfo(Out<int64_t> out_size, Out<int64_t> out_alignment,
                                                   int64_t width, int64_t height);

    void Serialize(SaveState::Archive& ar);

private:
    const std::shared_ptr<Container> m_container;

    KernelHelpers::ServiceContext m_context;
    std::mutex m_lock{};
    std::set<uint64_t> m_open_layer_ids{};
    std::set<uint64_t> m_stray_layer_ids{};
    std::map<uint64_t, Event> m_display_vsync_events{};
    bool m_vsync_event_fetched{false};
};

} // namespace Service::VI
