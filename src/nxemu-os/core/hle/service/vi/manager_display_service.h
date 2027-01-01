// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/service/cmif_types.h"
#include "core/hle/service/service.h"

namespace Kernel {
class KProcess;
}

namespace Service::VI {

class Container;
class IApplicationDisplayService;

class IManagerDisplayService final : public ServiceFramework<IManagerDisplayService> {
public:
    explicit IManagerDisplayService(Core::System& system_, std::shared_ptr<Container> container,
                                    std::shared_ptr<IApplicationDisplayService> application_service);
    ~IManagerDisplayService() override;

    Result CreateSharedLayerSession(Kernel::KProcess* owner_process, uint64_t* out_buffer_id,
                                    uint64_t* out_layer_handle, uint64_t display_id, bool enable_blending);
    void DestroySharedLayerSession(Kernel::KProcess* owner_process);

    Result SetLayerBlending(bool enabled, uint64_t layer_id);

public:
    Result GetDisplayResolution(Out<int64_t> out_width, Out<int64_t> out_height, uint64_t display_id);
    Result CreateManagedLayer(Out<uint64_t> out_layer_id, uint32_t flags, uint64_t display_id,
                              AppletResourceUserId aruid);
    Result DestroyManagedLayer(uint64_t layer_id);
    Result CreateStrayLayer(Out<uint64_t> out_layer_id, Out<uint64_t> out_size,
                            OutBuffer<BufferAttr_HipcMapAlias> out_native_window, uint32_t flags,
                            uint64_t display_id);
    Result AddToLayerStack(uint32_t stack_id, uint64_t layer_id);
    Result SetLayerVisibility(bool visible, uint64_t layer_id);

    void Serialize(SaveState::Archive& ar);

private:
    const std::shared_ptr<Container> m_container;
    const std::shared_ptr<IApplicationDisplayService> m_application_service;
};

} // namespace Service::VI
