// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/service/cmif_types.h"
#include "core/hle/service/service.h"
#include "core/save_state/archive.h"

namespace Kernel {
class KReadableEvent;
}

namespace Service::Nvnflinger {

class HosBinderDriverServer;
class SurfaceFlinger;

class IHOSBinderDriver final : public ServiceFramework<IHOSBinderDriver> {
public:
    explicit IHOSBinderDriver(Core::System& system_, std::shared_ptr<HosBinderDriverServer> server,
                              std::shared_ptr<SurfaceFlinger> surface_flinger);
    ~IHOSBinderDriver() override;

    std::shared_ptr<SurfaceFlinger> GetSurfaceFlinger() {
        return m_surface_flinger;
    }

    std::shared_ptr<HosBinderDriverServer> GetServer() {
        return m_server;
    }

    // The queues are saved with the layers of vi.
    void Serialize(SaveState::Archive&) {}

private:
    Result TransactParcel(int32_t binder_id, uint32_t transaction_id,
                          InBuffer<BufferAttr_HipcMapAlias> parcel_data,
                          OutBuffer<BufferAttr_HipcMapAlias> parcel_reply, uint32_t flags);
    Result AdjustRefcount(int32_t binder_id, int32_t addval, int32_t type);
    Result GetNativeHandle(int32_t binder_id, uint32_t type_id,
                           OutCopyHandle<Kernel::KReadableEvent> out_handle);
    Result TransactParcelAuto(int32_t binder_id, uint32_t transaction_id,
                              InBuffer<BufferAttr_HipcAutoSelect> parcel_data,
                              OutBuffer<BufferAttr_HipcAutoSelect> parcel_reply, uint32_t flags);

private:
    const std::shared_ptr<HosBinderDriverServer> m_server;
    const std::shared_ptr<SurfaceFlinger> m_surface_flinger;
};

} // namespace Service::Nvnflinger
