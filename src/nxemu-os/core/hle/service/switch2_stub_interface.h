// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <mutex>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "yuzu_common/logging/log.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/service.h"

namespace Service {

class ISwitch2StubInterface final : public ServiceFramework<ISwitch2StubInterface> {
public:
    ISwitch2StubInterface(Core::System& system_, const char* name) : ServiceFramework{system_, name} {}

    // ServiceFramework keeps the name pointer, so names live for the whole run.
    static const char* InternName(std::string name) {
        static std::mutex mutex;
        static std::deque<std::string> names;
        std::scoped_lock lock{mutex};
        for (const std::string& interned : names) {
            if (interned == name) {
                return interned.c_str();
            }
        }
        return names.emplace_back(std::move(name)).c_str();
    }
};

inline void ReturnSwitch2StubInterface(Core::System& system, HLERequestContext& ctx, std::string_view owner) {
    const char* name = ISwitch2StubInterface::InternName(fmt::format("{}{}::{}", SWITCH2_STUB_PREFIX, owner, ctx.GetCommand()));
    LOG_WARNING(Service, "(STUBBED) {}::{} returns stub interface {}", owner, ctx.GetCommand(), name);
    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<ISwitch2StubInterface>(system, name);
}

} // namespace Service
