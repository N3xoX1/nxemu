// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <initializer_list>
#include <memory>
#include <span>
#include <string_view>

#include "core/core.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/server_manager.h"

namespace Service::Switch2 {

// Unlike PushIpcInterface this works from a domain too, for callers that expect a raw session handle.
template <class T>
Kernel::KClientSession* CreateRawSession(Core::System& system, HLERequestContext& ctx, std::shared_ptr<T> iface) {
    Kernel::KernelCore& kernel = system.Kernel();
    ASSERT(Kernel::GetCurrentProcess(kernel).GetResourceLimit()->Reserve(Kernel::LimitableResource::SessionCountMax, 1));

    Kernel::KSession* session = Kernel::KSession::Create(kernel);
    session->Initialize(nullptr, 0);
    Kernel::KSession::Register(kernel, session);

    ServerManager& server = ctx.GetManager()->GetServerManager();
    auto manager = std::make_shared<SessionRequestManager>(kernel, server);
    manager->SetSessionHandler(std::move(iface));
    server.RegisterSession(&session->GetServerSession(), manager);
    return &session->GetClientSession();
}

template <class T>
void ReturnRawSession(Core::System& system, HLERequestContext& ctx, std::shared_ptr<T> iface) {
    Kernel::KClientSession* client = CreateRawSession(system, ctx, std::move(iface));
    IPC::ResponseBuilder rb{ctx, 2, 1, 0};
    rb.Push(ResultSuccess);
    rb.PushCopyObjects(*client);
}

// TIPC replies carry a one-word result followed directly by the data, unlike the two-word CMIF result
// ResponseBuilder::Push(Result) writes.
inline void TipcReplyWords(HLERequestContext& ctx, std::span<const uint32_t> words) {
    IPC::ResponseBuilder rb{ctx, static_cast<uint32_t>(2 + words.size())};
    rb.PushRaw<uint32_t>(ResultSuccess.raw);
    for (const uint32_t word : words) {
        rb.Push<uint32_t>(word);
    }
}

inline void TipcReplyWords(HLERequestContext& ctx, std::initializer_list<uint32_t> words) {
    TipcReplyWords(ctx, std::span<const uint32_t>{words.begin(), words.size()});
}

inline void TipcReplyResult(HLERequestContext& ctx, Result result) {
    IPC::ResponseBuilder rb{ctx, 2};
    rb.PushRaw<uint32_t>(result.raw);
}

// Newer SDKs open the Switch 2 sessions with TIPC 0(uint64_t token) and abort unless the reply echoes it.
inline void TipcHandshake(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    TipcReplyWords(ctx, {words[2], words[3]});
}

// The parser does not skip TIPC handle words, so handlers that receive handles read raw data from here.
inline size_t TipcDataOffset(const uint32_t* cmd_buf) {
    constexpr uint32_t HAS_SPECIAL_HEADER = 0x80000000;
    constexpr uint32_t SEND_PID = 1;
    constexpr size_t HEADER_WORDS = 2;
    constexpr size_t SPECIAL_HEADER_WORDS = 1;
    constexpr size_t PID_WORDS = 2;

    if ((cmd_buf[1] & HAS_SPECIAL_HEADER) == 0) {
        return HEADER_WORDS;
    }
    const uint32_t special_header = cmd_buf[2];
    const size_t copy_handles = (special_header >> 1) & 0xF;
    const size_t move_handles = (special_header >> 5) & 0xF;
    return HEADER_WORDS + SPECIAL_HEADER_WORDS + ((special_header & SEND_PID) ? PID_WORDS : 0) + copy_handles + move_handles;
}

inline uint64_t MakeU64(uint32_t low, uint32_t high) {
    return uint64_t{low} | (uint64_t{high} << 32);
}

} // namespace Service::Switch2
