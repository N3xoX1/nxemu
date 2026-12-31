// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <set>
#include <thread>

#include <nxemu-module-spec/cpu.h>

#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/service.h"
#include "core/hle/service/switch2/native_objects.h"

namespace Core::Timing {
struct EventType;
}

namespace Kernel {
class KEvent;
}

namespace Service::Switch2 {

// The Switch 2 graphics-system server (gsv), reached through ISelfController 2000. It hands out the
// syncpt, gpu, vi2 and nvsrv sessions the SDK's graphics stack uses.
class IGraphicsSystemSession final : public ServiceFramework<IGraphicsSystemSession> {
public:
    explicit IGraphicsSystemSession(Core::System& system_);
    ~IGraphicsSystemSession() override;

private:
    void Stub(HLERequestContext& ctx);
    void CheckPermission(HLERequestContext& ctx);
    void QueryGrantedFeatures(HLERequestContext& ctx);
    void GetSessionFlag(HLERequestContext& ctx);
    void AttachGpuAddressSpace(HLERequestContext& ctx);
    void RegisterClientHandle(HLERequestContext& ctx);
    void SetFeatureVersion(HLERequestContext& ctx);
    void OpenSyncptSession(HLERequestContext& ctx);
    void AttachSyncptMemory(HLERequestContext& ctx);
    void OpenVi2Session(HLERequestContext& ctx);
    void OpenGpuSession(HLERequestContext& ctx);
    void OpenGpuTimeSession(HLERequestContext& ctx);
    void OpenNvsrvSession(HLERequestContext& ctx);
    void CalculateRequirements(HLERequestContext& ctx);
    void CreateNativeMemory(HLERequestContext& ctx);
    void DestroyNativeMemory(HLERequestContext& ctx);
    void BindNativeMemory(HLERequestContext& ctx);
    void BindNativeGpuMemory(HLERequestContext& ctx);
    void CreateNativeImage(HLERequestContext& ctx);
    void DestroyNativeImage(HLERequestContext& ctx);
    void QueryNativeImage(HLERequestContext& ctx);
    void CalculateNativeImageSize(HLERequestContext& ctx);
    void OpenVideoDecoderSession(HLERequestContext& ctx);
    void CreateDecoderImages(HLERequestContext& ctx);
    void DescribeDecoderImage(HLERequestContext& ctx);
    void CalculateDecoderImageSize(HLERequestContext& ctx);
    void BindMemory(uint32_t id, uint64_t address, uint64_t size);

    void UpdateSyncptValues(std::array<uint64_t, 0x40>* changed_ids);
    void PollSyncpts();

    KernelHelpers::ServiceContext m_context;
    std::set<uint32_t> m_address_spaces;
    bool m_client_handle_registered{};

    std::array<Kernel::KEvent*, 2> m_syncpt_events{};
    IMemory* m_syncpt_memory{};
    uint64_t m_syncpt_rw{};
    uint64_t m_syncpt_ro{};
    uint32_t m_syncpt_count{};
    std::array<uint32_t, 0x200> m_syncpt_polled_values{};
    std::jthread m_syncpt_poll;

    std::shared_ptr<NativeObjects> m_native_objects;
};

} // namespace Service::Switch2
