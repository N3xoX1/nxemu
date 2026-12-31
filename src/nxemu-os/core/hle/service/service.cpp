// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <set>
#include <utility>
#include <fmt/format.h>
#include "yuzu_common/assert_format.h"
#include "yuzu_common/logging/log.h"
#include "common/scope_exit.h"
#include <cstdint>
#include "core/core.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/global_scheduler_context.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/service.h"
#include "core/hle/service/switch2_stub_interface.h"
#include "core/hle/service/sm/sm.h"

namespace Service {

/**
 * Creates a function string for logging, complete with the name (or header code, depending
 * on what's passed in) the port name, and all the cmd_buff arguments.
 */
[[maybe_unused]] static std::string MakeFunctionString(std::string_view name,
                                                       std::string_view port_name,
                                                       const uint32_t* cmd_buff) {
    // Number of params == bits 0-5 + bits 6-11
    int num_params = (cmd_buff[0] & 0x3F) + ((cmd_buff[0] >> 6) & 0x3F);

    std::string function_string = fmt::format("function '{}': port={}", name, port_name);
    for (int i = 1; i <= num_params; ++i) {
        function_string += fmt::format(", cmd_buff[{}]=0x{:X}", i, cmd_buff[i]);
    }
    return function_string;
}

ServiceFrameworkBase::ServiceFrameworkBase(Core::System& system_, const char* service_name_,
                                           uint32_t max_sessions_, InvokerFn* handler_invoker_)
    : SessionRequestHandler(system_.Kernel(), service_name_), system{system_},
      service_name{service_name_}, max_sessions{max_sessions_}, handler_invoker{handler_invoker_} {}

ServiceFrameworkBase::~ServiceFrameworkBase() {
    // Wait for other threads to release access before destroying
    const auto guard = LockService();
}

namespace {

// Callers read the reply words they expect without checking how many were written, so a stub
// reply carries enough zeroed words to cover them.
constexpr uint32_t STUB_ZEROED_WORDS = 32;

void PushStubZeroes(IPC::ResponseBuilder& rb) {
    for (uint32_t i = 0; i < STUB_ZEROED_WORDS; ++i) {
        rb.Push<uint32_t>(0);
    }
}

} // namespace

bool ServiceFrameworkBase::StubsCallsFrom(HLERequestContext& ctx) const {
    if (std::string_view{service_name}.starts_with(SWITCH2_STUB_PREFIX)) {
        return true;
    }
    const Kernel::KProcess* caller = ctx.GetThread().GetOwnerKProcess();
    return caller != nullptr && caller->IsSwitch2();
}

void ServiceFrameworkBase::LogStubOnce(HLERequestContext& ctx, std::string_view details) const {
    static std::mutex logged_mutex;
    static std::set<std::pair<std::string, uint32_t>> logged;
    std::scoped_lock lock{logged_mutex};
    if (logged.emplace(service_name, ctx.GetCommand()).second) {
        LOG_WARNING(Service, "(STUBBED) {}::{} {}", service_name, ctx.GetCommand(), details);
    }
}

void ServiceFrameworkBase::StubReplyZeroed(HLERequestContext& ctx) {
    LogStubOnce(ctx);
    IPC::ResponseBuilder rb{ctx, 2 + STUB_ZEROED_WORDS};
    rb.Push(ResultSuccess);
    PushStubZeroes(rb);
}

void ServiceFrameworkBase::StubReplyEvent(HLERequestContext& ctx) {
    LogStubOnce(ctx);
    if (stub_event == nullptr) {
        stub_context = std::make_unique<KernelHelpers::ServiceContext>(system, service_name);
        stub_event = stub_context->CreateEvent(fmt::format("{}:StubEvent", service_name));
    }
    IPC::ResponseBuilder rb{ctx, 2 + STUB_ZEROED_WORDS, 1, 0};
    rb.Push(ResultSuccess);
    PushStubZeroes(rb);
    rb.PushCopyObjects(stub_event->GetReadableEvent());
}

void ServiceFrameworkBase::StubReplyInterface(HLERequestContext& ctx) {
    LogStubOnce(ctx);
    ReturnSwitch2StubInterface(system, ctx, service_name);
}

void ServiceFrameworkBase::RegisterHandlersBase(const FunctionInfoBase* functions, std::size_t n) {
    handlers.reserve(handlers.size() + n);
    for (std::size_t i = 0; i < n; ++i) {
        // Usually this array is sorted by id already, so hint to insert at the end
        handlers.emplace_hint(handlers.cend(), functions[i].expected_header, functions[i]);
    }
}

void ServiceFrameworkBase::RegisterHandlersBaseTipc(const FunctionInfoBase* functions,
                                                    std::size_t n) {
    handlers_tipc.reserve(handlers_tipc.size() + n);
    for (std::size_t i = 0; i < n; ++i) {
        // Usually this array is sorted by id already, so hint to insert at the end
        handlers_tipc.emplace_hint(handlers_tipc.cend(), functions[i].expected_header,
                                   functions[i]);
    }
}

void ServiceFrameworkBase::ReportUnimplementedFunction(HLERequestContext& ctx, const FunctionInfoBase* info)
{
    auto cmd_buf = ctx.CommandBuffer();
    std::string function_name = info == nullptr ? fmt::format("{}", ctx.GetCommand()) : info->name;

    fmt::memory_buffer buf;
    fmt::format_to(std::back_inserter(buf), "function '{}': port='{}' cmd_buf={{[0]=0x{:X}", function_name, service_name, cmd_buf[0]);
    for (int i = 1; i <= 8; ++i)
    {
        fmt::format_to(std::back_inserter(buf), ", [{}]=0x{:X}", i, cmd_buf[i]);
    }
    buf.push_back('}');

    if (!StubsCallsFrom(ctx))
    {
        UNIMPLEMENTED_MSG("Unknown / unimplemented {}", fmt::to_string(buf));
        return;
    }

    LogStubOnce(ctx, fmt::to_string(buf));
    IPC::ResponseBuilder rb{ctx, 2 + STUB_ZEROED_WORDS};
    rb.Push(ResultSuccess);
    PushStubZeroes(rb);
}

void ServiceFrameworkBase::InvokeRequest(HLERequestContext& ctx)
{
    auto itr = handlers.find(ctx.GetCommand());
    const FunctionInfoBase* info = itr == handlers.end() ? nullptr : &itr->second;
    if (info == nullptr || info->handler_callback == nullptr)
    {
        return ReportUnimplementedFunction(ctx, info);
    }

    LOG_TRACE(Service, "{}", MakeFunctionString(info->name, GetServiceName(), ctx.CommandBuffer()));
    handler_invoker(this, info->handler_callback, ctx);
}

void ServiceFrameworkBase::InvokeRequestTipc(HLERequestContext& ctx)
{
    boost::container::flat_map<uint32_t, FunctionInfoBase>::iterator itr;

    itr = handlers_tipc.find(ctx.GetCommand());

    const FunctionInfoBase* info = itr == handlers_tipc.end() ? nullptr : &itr->second;
    if (info == nullptr || info->handler_callback == nullptr)
    {
        return ReportUnimplementedFunction(ctx, info);
    }

    LOG_TRACE(Service, "{}", MakeFunctionString(info->name, GetServiceName(), ctx.CommandBuffer()));
    handler_invoker(this, info->handler_callback, ctx);
}

Result ServiceFrameworkBase::HandleSyncRequest(Kernel::KServerSession& session,
                                               HLERequestContext& ctx) {
    const auto guard = LockService();

    ctx.SetCompletionTime(0);
    const auto work = system.Kernel().GlobalSchedulerContext().BeginHle();
    const auto finish_work = [&] {
        ctx.SetCompletionTime(std::max(ctx.GetCompletionTime(),
            system.Kernel().GlobalSchedulerContext().EndHle(work)));
    };
    auto complete_work = SCOPE_GUARD
    {
        finish_work();
    };
    Result result = ResultSuccess;

    switch (ctx.GetCommandType())
    {
    case IPC::CommandType::Close:
    case IPC::CommandType::TIPC_Close:
        result = IPC::ResultSessionClosed;
        break;
    case IPC::CommandType::ControlWithContext:
    case IPC::CommandType::Control: {
        system.ServiceManager().InvokeControlRequest(ctx);
        break;
    }
    case IPC::CommandType::RequestWithContext:
    case IPC::CommandType::Request: {
        InvokeRequest(ctx);
        break;
    }
    default:
        if (ctx.IsTipc()) {
            InvokeRequestTipc(ctx);
            break;
        }

        UNIMPLEMENTED_MSG("command_type={}", ctx.GetCommandType());
        break;
    }

    finish_work();
    complete_work.Cancel();
    return result;
}

} // namespace Service
