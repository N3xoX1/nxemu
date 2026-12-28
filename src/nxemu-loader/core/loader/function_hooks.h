// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <nxemu-module-spec/base.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Loader
{
class FunctionHooks final : public IFunctionHooks
{
public:
    void Clear();

    // IFunctionHooks
    void HookFunction(const char * name, FunctionHook hook, void * userData) override;

    [[nodiscard]] uint32_t Count() const;
    [[nodiscard]] const std::string & Name(uint32_t index) const;
    [[nodiscard]] std::optional<uint32_t> Find(std::string_view name) const;
    [[nodiscard]] bool HasNameStartingWith(std::string_view prefix) const;

    void Call(uint32_t index, uint64_t * arguments) const;

private:
    struct Entry
    {
        std::string name;
        FunctionHook hook;
        void * user_data;
    };

    std::vector<Entry> entries;
};
} // namespace Loader
