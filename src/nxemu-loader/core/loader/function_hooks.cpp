// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/loader/function_hooks.h"
#include "core/loader/function_hook_patcher.h"
#include <algorithm>
#include <yuzu_common/logging/log.h>

namespace Loader
{
void FunctionHooks::Clear()
{
    entries.clear();
}

void FunctionHooks::HookFunction(const char * name, FunctionHook hook, void * userData)
{
    if (Find(name).has_value())
    {
        LOG_ERROR(Loader, "{} is already hooked", name);
        return;
    }
    if (entries.size() == FunctionHookPatcher::MaxHooks)
    {
        LOG_ERROR(Loader, "Too many hooked functions, leaving out {}", name);
        return;
    }
    entries.push_back({name, hook, userData});
}

uint32_t FunctionHooks::Count() const
{
    return static_cast<uint32_t>(entries.size());
}

const std::string & FunctionHooks::Name(uint32_t index) const
{
    return entries[index].name;
}

std::optional<uint32_t> FunctionHooks::Find(std::string_view name) const
{
    const std::vector<Entry>::const_iterator found = std::ranges::find(entries, name, &Entry::name);
    if (found == entries.end())
    {
        return std::nullopt;
    }
    return static_cast<uint32_t>(found - entries.begin());
}

bool FunctionHooks::HasNameStartingWith(std::string_view prefix) const
{
    return std::ranges::any_of(entries, [prefix](const Entry & entry) { return entry.name.starts_with(prefix); });
}

void FunctionHooks::Call(uint32_t index, uint64_t * arguments) const
{
    uint64_t result = 0;
    const bool handled = index < entries.size() && entries[index].hook(arguments, &result, entries[index].user_data);
    if (handled)
    {
        arguments[0] = result;
    }
    arguments[FunctionHookPatcher::HandledRegister] = handled ? 1 : 0;
}
} // namespace Loader
