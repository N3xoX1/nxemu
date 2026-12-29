// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/loader/function_hook_patcher.h"
#include <algorithm>
#include <cstring>
#include <optional>

namespace Loader::FunctionHookPatcher
{
namespace
{
constexpr uint32_t InstructionBytes = sizeof(uint32_t);

// x16 is free for the code between a call and its function to change.
constexpr uint32_t SaveX7 = 0xAA0703F0;             // mov x16, x7
constexpr uint32_t RestoreX7 = 0xAA1003E7;          // mov x7, x16
constexpr uint32_t SkipReturnUnlessHandled = 0xB4000047; // cbz x7, .+8
constexpr uint32_t Return = 0xD65F03C0;
static_assert(HandledRegister == 7);

struct InstructionClass
{
    uint32_t mask;
    uint32_t value;
};

constexpr InstructionClass Branch{0xFC000000, 0x14000000};
constexpr InstructionClass BranchWithLink{0xFC000000, 0x94000000};
constexpr InstructionClass Adrp{0x9F000000, 0x90000000};
constexpr InstructionClass Hint{0xFFFFF01F, 0xD503201F};

constexpr InstructionClass Immovable[] = {
    {0xFFFF0000, 0x00000000}, // udf
    {0x9F000000, 0x10000000}, // adr
    {0x3B000000, 0x18000000}, // ldr, prfm (literal)
    {0xFC000000, 0x94000000}, // bl
    {0xFF000000, 0x54000000}, // b.cond
    {0x7E000000, 0x34000000}, // cbz, cbnz
    {0x7E000000, 0x36000000}, // tbz, tbnz
    // Native code execution rewrites these in the module's .text only
    {0xFF000000, 0xD4000000}, // svc, brk
    {0xFFC00000, 0xD5000000}, // mrs, msr, barriers
    {0x3F800000, 0x08000000}, // ldxr, stxr, cas
};

bool Matches(uint32_t instruction, const InstructionClass & instruction_class)
{
    return (instruction & instruction_class.mask) == instruction_class.value;
}

int64_t SignExtend(uint32_t value, uint32_t bits)
{
    const int64_t sign = int64_t{1} << (bits - 1);
    return (static_cast<int64_t>(value) ^ sign) - sign;
}

bool FitsSigned(int64_t value, uint32_t bits)
{
    const int64_t limit = int64_t{1} << (bits - 1);
    return value >= -limit && value < limit;
}

std::optional<uint32_t> EncodeBranch(int64_t from, int64_t to, const InstructionClass & kind = Branch)
{
    const int64_t words = (to - from) / InstructionBytes;
    if (!FitsSigned(words, 26))
    {
        return std::nullopt;
    }
    return kind.value | (static_cast<uint32_t>(words) & 0x03FFFFFF);
}

std::optional<uint32_t> MoveBranch(uint32_t instruction, int64_t from, int64_t to)
{
    const int64_t target = from + SignExtend(instruction & 0x03FFFFFF, 26) * InstructionBytes;
    return EncodeBranch(to, target);
}

std::optional<uint32_t> MoveAdrp(uint32_t instruction, int64_t from, int64_t to)
{
    const uint32_t immediate = ((instruction >> 5) & 0x7FFFF) << 2 | ((instruction >> 29) & 3);
    const int64_t pages = SignExtend(immediate, 21) + (from >> 12) - (to >> 12);
    if (!FitsSigned(pages, 21))
    {
        return std::nullopt;
    }
    const uint32_t moved = static_cast<uint32_t>(pages) & 0x1FFFFF;
    return (instruction & 0x9F00001F) | (moved & 3) << 29 | (moved >> 2) << 5;
}

std::optional<uint32_t> MoveInstruction(uint32_t instruction, int64_t from, int64_t to)
{
    if (Matches(instruction, Branch))
    {
        return MoveBranch(instruction, from, to);
    }
    if (Matches(instruction, Adrp))
    {
        return MoveAdrp(instruction, from, to);
    }
    return instruction;
}

bool CanMove(uint32_t instruction)
{
    const auto matches = [instruction](const InstructionClass & immovable) { return Matches(instruction, immovable); };
    return Matches(instruction, Hint) || std::ranges::none_of(Immovable, matches);
}

uint32_t EncodeSvc(uint32_t number)
{
    return 0xD4000001 | number << 5;
}

using FunctionStart = decltype(Site::function_start);

template <typename T>
std::optional<T> Read(std::span<const uint8_t> image, uint32_t offset)
{
    T value{};
    if (offset % InstructionBytes != 0 || offset > image.size() || image.size() - offset < sizeof(value))
    {
        return std::nullopt;
    }
    std::memcpy(&value, image.data() + offset, sizeof(value));
    return value;
}

bool IsChanged(const Site & site, std::span<const uint8_t> image)
{
    return Read<uint32_t>(image, site.patched) != site.original ||
           Read<FunctionStart>(image, site.function) != site.function_start;
}

bool WriteSite(const Site & site, std::span<uint8_t> image, uint32_t cave)
{
    const uint32_t moved_at = cave + 5 * InstructionBytes;
    const uint32_t last = cave + 6 * InstructionBytes;
    const bool hooks_call = site.patched != site.function;
    const bool links = hooks_call && Matches(site.original, BranchWithLink);

    const std::optional<uint32_t> enter = EncodeBranch(site.patched, cave, links ? BranchWithLink : Branch);
    const std::optional<uint32_t> moved = hooks_call ? EncodeBranch(moved_at, site.function) : MoveInstruction(site.original, site.function, moved_at);
    const std::optional<uint32_t> leave = EncodeBranch(last, site.function + InstructionBytes);
    if (!enter || !moved || !leave || cave > image.size() || image.size() - cave < SiteBytes)
    {
        return false;
    }
    const std::array<uint32_t, 7> instructions{
        SaveX7,
        EncodeSvc(FUNCTION_HOOK_SVC_FIRST + site.hook),
        SkipReturnUnlessHandled,
        Return,
        RestoreX7,
        *moved,
        *leave,
    };
    static_assert(sizeof(instructions) == SiteBytes);
    std::memcpy(image.data() + cave, instructions.data(), sizeof(instructions));
    std::memcpy(image.data() + site.patched, &*enter, sizeof(*enter));
    return true;
}
} // namespace

bool Plan::AddFunction(uint32_t hook, uint32_t function, std::span<const uint8_t> unpatched_image)
{
    const std::optional<FunctionStart> start = Read<FunctionStart>(unpatched_image, function);
    const bool already_hooked = std::ranges::find(sites, function, &Site::patched) != sites.end();
    if (!start || already_hooked || !CanMove(start->front()))
    {
        return false;
    }
    sites.push_back({hook, function, function, start->front(), *start});
    return true;
}

bool Plan::AddCall(uint32_t hook, uint32_t call, uint32_t function, std::span<const uint8_t> unpatched_image)
{
    const std::optional<uint32_t> original = Read<uint32_t>(unpatched_image, call);
    const std::optional<FunctionStart> start = Read<FunctionStart>(unpatched_image, function);
    if (!original || !start || !(Matches(*original, Branch) || Matches(*original, BranchWithLink)))
    {
        return false;
    }
    sites.push_back({hook, function, call, *original, *start});
    return true;
}

void Plan::Apply(std::span<uint8_t> image, uint32_t cave)
{
    // All are checked before any is written: a hook changes the instructions checked for a function right before it.
    for (Site & site : sites)
    {
        site.written = !IsChanged(site, image);
    }
    for (Site & site : sites)
    {
        site.written = site.written && WriteSite(site, image, cave);
        cave += SiteBytes;
    }
}

uint32_t Plan::CaveBytes() const
{
    return static_cast<uint32_t>(sites.size()) * SiteBytes;
}

uint32_t Plan::CountWritten(uint32_t hook) const
{
    return static_cast<uint32_t>(std::ranges::count_if(sites, [hook](const Site & site) { return site.written && site.hook == hook; }));
}
} // namespace Loader::FunctionHookPatcher
