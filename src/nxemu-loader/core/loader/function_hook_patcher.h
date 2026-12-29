// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <nxemu-module-spec/operating_system.h>
#include <span>
#include <vector>

// Offsets are from the start of the module.
namespace Loader::FunctionHookPatcher
{
constexpr uint32_t MaxHooks = FUNCTION_HOOK_SVC_LAST - FUNCTION_HOOK_SVC_FIRST + 1;
constexpr uint32_t SiteBytes = 7 * sizeof(uint32_t);
constexpr uint32_t HandledRegister = 7;

struct Site
{
    uint32_t hook{};
    uint32_t function{};
    uint32_t patched{};
    uint32_t original{};
    std::array<uint32_t, 4> function_start{};
    bool written{};
};

class Plan
{
public:
    bool AddFunction(uint32_t hook, uint32_t function, std::span<const uint8_t> unpatched_image);
    bool AddCall(uint32_t hook, uint32_t call, uint32_t function, std::span<const uint8_t> unpatched_image);

    void Apply(std::span<uint8_t> image, uint32_t cave);

    [[nodiscard]] uint32_t CaveBytes() const;
    [[nodiscard]] uint32_t CountWritten(uint32_t hook) const;

private:
    std::vector<Site> sites;
};
} // namespace Loader::FunctionHookPatcher
