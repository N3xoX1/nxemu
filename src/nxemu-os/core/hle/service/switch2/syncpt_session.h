// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <mutex>

#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/service.h"

namespace Kernel {
class KEvent;
}

namespace Service::Switch2 {

// nn::syncpt, handed out by gsv 202. Slot events back NVN's NvOsEventPool; a slot request signals its
// event once a guest syncpoint reaches a value.
class ISyncptSession final : public ServiceFramework<ISyncptSession> {
public:
    explicit ISyncptSession(Core::System& system_);
    ~ISyncptSession() override;

private:
    struct SharedState {
        std::mutex mutex;
        bool alive{true};
    };

    struct SlotRequest {
        std::shared_ptr<SharedState> shared;
        Kernel::KEvent* event{};
        uint32_t syncpoint{};
        std::atomic<bool> pending{};
        uint32_t action_handle{};
    };

    void Handshake(HLERequestContext& ctx);
    void GetCount(HLERequestContext& ctx);
    void GetSlotEvent(HLERequestContext& ctx);
    void QueryCounter(HLERequestContext& ctx);
    void RequestSlotEvent(HLERequestContext& ctx);
    void CancelSlotEvent(HLERequestContext& ctx);

    Kernel::KEvent* SlotEvent(uint32_t slot);
    void Cancel(SlotRequest& request);
    static void OnSyncpointReached(uint32_t slot, void* user_data);

    KernelHelpers::ServiceContext m_context;
    std::map<uint32_t, Kernel::KEvent*> m_events;
    std::map<uint32_t, SlotRequest> m_requests;
    std::shared_ptr<SharedState> m_shared = std::make_shared<SharedState>();
};

} // namespace Service::Switch2
