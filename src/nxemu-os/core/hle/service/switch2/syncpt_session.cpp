// SPDX-License-Identifier: GPL-2.0-or-later

#include <fmt/format.h>
#include <nxemu-module-spec/video.h>

#include "yuzu_common/logging/log.h"
#include "core/core.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/switch2/switch2_ipc.h"
#include "core/hle/service/switch2/syncpt_session.h"

namespace Service::Switch2 {

namespace {

constexpr uint32_t HOST_SYNCPOINT_COUNT = 192;
constexpr uint32_t REPORTED_SYNCPOINT_COUNT = 32;

// The client names a syncpoint by its SyncCounterId, the bitwise NOT of the host1x syncpoint id.
uint32_t SyncpointFromCounterId(uint32_t counter_id) {
    return ~counter_id;
}

} // namespace

ISyncptSession::ISyncptSession(Core::System& system_)
    : ServiceFramework{system_, "nx2:syncpt"}, m_context{system_, "nx2:syncpt"} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, &ISyncptSession::Handshake, "Handshake"},
        {1, &ISyncptSession::GetCount, "GetCount"},
        {21, &ISyncptSession::StubReplyZeroed, "Unknown21"},
        {22, &ISyncptSession::GetSlotEvent, "GetSlotEvent"},
        {103, &ISyncptSession::QueryCounter, "QueryCounter"},
        {201, &ISyncptSession::RequestSlotEvent, "RequestSlotEvent"},
        {202, &ISyncptSession::CancelSlotEvent, "CancelSlotEvent"},
    };
    // clang-format on
    RegisterHandlersTipc(functions);
}

ISyncptSession::~ISyncptSession() {
    // An action may be running on the GPU thread right now; it signals only under this lock while alive.
    {
        std::scoped_lock lock{m_shared->mutex};
        m_shared->alive = false;
    }
    for (auto& [slot, request] : m_requests) {
        Cancel(request);
    }
    for (auto& [slot, event] : m_events) {
        m_context.CloseEvent(event);
    }
}

void ISyncptSession::Handshake(HLERequestContext& ctx) {
    TipcHandshake(ctx);
}

void ISyncptSession::GetCount(HLERequestContext& ctx) {
    TipcReplyWords(ctx, {REPORTED_SYNCPOINT_COUNT});
}

Kernel::KEvent* ISyncptSession::SlotEvent(uint32_t slot) {
    Kernel::KEvent*& event = m_events[slot];
    if (event == nullptr) {
        event = m_context.CreateEvent(fmt::format("nx2:syncpt:Slot{:x}", slot));
    }
    return event;
}

void ISyncptSession::GetSlotEvent(HLERequestContext& ctx) {
    const uint32_t slot = ctx.CommandBuffer()[2];
    IPC::ResponseBuilder rb{ctx, 2, 1, 0};
    rb.Push(ResultSuccess);
    rb.PushCopyObjects(SlotEvent(slot)->GetReadableEvent());
}

void ISyncptSession::QueryCounter(HLERequestContext& ctx) {
    const uint32_t syncpoint = SyncpointFromCounterId(ctx.CommandBuffer()[2]);
    const uint64_t value = syncpoint < HOST_SYNCPOINT_COUNT ? system.GetVideo().GuestSyncpointValue(syncpoint) : 0;
    TipcReplyWords(ctx, {static_cast<uint32_t>(value), static_cast<uint32_t>(value >> 32), 0});
}

void ISyncptSession::OnSyncpointReached(uint32_t /*slot*/, void* user_data) {
    SlotRequest& request = *static_cast<SlotRequest*>(user_data);
    std::scoped_lock lock{request.shared->mutex};
    if (!request.shared->alive) {
        return;
    }
    request.pending = false;
    request.event->Signal();
}

// 201(slot, counter id, uint64_t value, mode)
void ISyncptSession::RequestSlotEvent(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    const uint32_t slot = words[2];
    const uint32_t syncpoint = SyncpointFromCounterId(words[3]);
    const uint64_t value = MakeU64(words[4], words[5]);

    Kernel::KEvent* event = SlotEvent(slot);
    if (syncpoint >= HOST_SYNCPOINT_COUNT) {
        LOG_WARNING(Service, "nx2:syncpt 201 syncpoint {} out of range, signalling", syncpoint);
        event->Signal();
        TipcReplyWords(ctx, {});
        return;
    }

    SlotRequest& request = m_requests[slot];
    Cancel(request);
    // Different client objects reuse a slot, so a new request must not see an earlier completion.
    event->Clear();
    request.shared = m_shared;
    request.event = event;
    request.syncpoint = syncpoint;
    request.pending = true;
    request.action_handle = system.GetVideo().SyncpointRegisterGuestAction(syncpoint, static_cast<uint32_t>(value), &ISyncptSession::OnSyncpointReached, slot, &request);
    TipcReplyWords(ctx, {});
}

void ISyncptSession::CancelSlotEvent(HLERequestContext& ctx) {
    const uint32_t slot = ctx.CommandBuffer()[2];
    if (auto it = m_requests.find(slot); it != m_requests.end()) {
        Cancel(it->second);
    }
    // The SDK's cancel always waits on the slot's event afterwards and rechecks the counter itself.
    SlotEvent(slot)->Signal();
    TipcReplyWords(ctx, {});
}

void ISyncptSession::Cancel(SlotRequest& request) {
    request.pending = false;
    if (request.action_handle != 0) {
        system.GetVideo().DeregisterGuestAction(request.syncpoint, request.action_handle);
        request.action_handle = 0;
    }
}

} // namespace Service::Switch2
