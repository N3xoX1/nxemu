// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/math_util.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/nvnflinger/ui/fence.h"
#include "core/hle/service/service.h"
#include "core/hle/service/vi/shared_buffer_manager.h"

namespace Service::VI {
struct DisplayMode;

class Container;
class IApplicationDisplayService;

class ISystemDisplayService final : public ServiceFramework<ISystemDisplayService> {
public:
    explicit ISystemDisplayService(Core::System& system_, std::shared_ptr<Container> container,
                                   std::shared_ptr<IApplicationDisplayService> application_service);
    ~ISystemDisplayService() override;

    void Serialize(SaveState::Archive& ar);

private:
    Result GetLayerZ(Out<int64_t> out_z_value, uint64_t layer_id);
    Result SetLayerZ(uint64_t layer_id, int64_t z_value);
    Result SetLayerVisibility(bool visible, uint64_t layer_id);
    Result CreateStrayLayer(Out<uint64_t> out_layer_id, Out<uint64_t> out_size,
                            OutBuffer<BufferAttr_HipcMapAlias> out_native_window, uint32_t flags,
                            uint64_t display_id);
    Result ListDisplayModes(Out<uint64_t> out_count, uint64_t display_id,
                            OutArray<DisplayMode, BufferAttr_HipcMapAlias> out_display_modes);
    Result GetDisplayMode(Out<DisplayMode> out_display_mode, uint64_t display_id);

    Result GetSharedBufferMemoryHandleId(
        Out<int32_t> out_nvmap_handle, Out<uint64_t> out_size,
        OutLargeData<SharedMemoryPoolLayout, BufferAttr_HipcMapAlias> out_pool_layout,
        uint64_t buffer_id, ClientAppletResourceUserId aruid);
    Result OpenSharedLayer(uint64_t layer_id);
    Result ConnectSharedLayer(uint64_t layer_id);
    Result GetSharedFrameBufferAcquirableEvent(OutCopyHandle<Kernel::KReadableEvent> out_event,
                                               uint64_t layer_id);
    Result AcquireSharedFrameBuffer(Out<android::Fence> out_fence,
                                    Out<std::array<int32_t, 4>> out_slots, Out<int64_t> out_target_slot,
                                    uint64_t layer_id);
    Result PresentSharedFrameBuffer(android::Fence fence, Common::Rectangle<int32_t> crop_region,
                                    uint32_t window_transform, int32_t swap_interval, uint64_t layer_id,
                                    int64_t surface_id);
    Result CancelSharedFrameBuffer(uint64_t layer_id, int64_t slot);

private:
    const std::shared_ptr<Container> m_container;
    const std::shared_ptr<IApplicationDisplayService> m_application_service;
};

} // namespace Service::VI
