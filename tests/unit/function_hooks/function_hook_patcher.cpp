// SPDX-License-Identifier: GPL-2.0-or-later
// The code the loader writes to hook a function, decoded again. No code is run.
#include "core/loader/function_hook_patcher.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{
using namespace Loader::FunctionHookPatcher;

constexpr uint32_t Nop = 0xD503201F;
constexpr uint32_t PushFrame = 0xA9BF7BFD; // stp x29, x30, [sp, #-16]!
constexpr uint32_t Function = 0x3008;
constexpr uint32_t Cave = 0x9000;
constexpr uint32_t ImageSize = 0xA000;

void Check(bool value, const char * message)
{
    if (!value)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

struct Image
{
    std::vector<uint8_t> bytes;

    uint32_t Read(uint32_t offset) const
    {
        uint32_t word{};
        std::memcpy(&word, bytes.data() + offset, sizeof(word));
        return word;
    }

    void Write(uint32_t offset, uint32_t word)
    {
        std::memcpy(bytes.data() + offset, &word, sizeof(word));
    }
};

Image ImageWithFunction(uint32_t offset, uint32_t first_instruction)
{
    Image image{std::vector<uint8_t>(ImageSize)};
    for (uint32_t i = 0; i < Function + 0x100; i += 4)
    {
        image.Write(i, Nop);
    }
    image.Write(offset, first_instruction);
    return image;
}

uint32_t Svc(uint32_t number)
{
    return 0xD4000001 | number << 5;
}

uint32_t Branch(uint32_t from, uint32_t to)
{
    return 0x14000000 | (((to - from) / 4) & 0x03FFFFFF);
}

uint32_t BranchTarget(uint32_t instruction, uint32_t at)
{
    Check((instruction & 0xFC000000) == 0x14000000, "a branch");
    const int32_t words = static_cast<int32_t>(instruction << 6) >> 6;
    return at + words * 4;
}

uint32_t AdrpPage(uint32_t instruction, uint32_t at)
{
    Check((instruction & 0x9F000000) == 0x90000000, "an adrp");
    const uint32_t immediate = ((instruction >> 5) & 0x7FFFF) << 2 | ((instruction >> 29) & 3);
    const int32_t pages = static_cast<int32_t>(immediate << 11) >> 11;
    return (at & ~0xFFFu) + pages * 0x1000;
}

uint32_t Adrp(uint32_t from, uint32_t page, uint32_t reg)
{
    const uint32_t pages = ((page >> 12) - (from >> 12)) & 0x1FFFFF;
    return 0x90000000 | (pages & 3) << 29 | (pages >> 2) << 5 | reg;
}

constexpr uint32_t MovedInstruction = Cave + 20;
constexpr uint32_t CaveEnd = Cave + 24;

Plan PlanFor(const Image & image)
{
    Plan plan;
    Check(plan.AddFunction(0, Function, image.bytes), "planned");
    return plan;
}

void HooksAFunction()
{
    Image image = ImageWithFunction(Function, PushFrame);
    const Image before = image;
    Plan plan = PlanFor(image);
    Check(plan.CaveBytes() == SiteBytes && plan.CountWritten(0) == 0, "planning writes nothing");
    plan.Apply(image.bytes, Cave);
    Check(plan.CountWritten(0) == 1, "written");
    Check(BranchTarget(image.Read(Function), Function) == Cave, "the function starts with a branch to the cave");
    Check(image.Read(Cave + 4) == Svc(FUNCTION_HOOK_SVC_FIRST), "the cave enters the emulator");
    Check(image.Read(MovedInstruction) == PushFrame, "then runs the replaced instruction");
    Check(BranchTarget(image.Read(CaveEnd), CaveEnd) == Function + 4, "then goes on after it");
    for (uint32_t i = 0; i < Cave; i += 4)
    {
        Check(i == Function || image.Read(i) == before.Read(i), "no other instruction changes");
    }
    std::puts("PASS: a function is hooked by its first instruction");
}

void HooksACall()
{
    constexpr uint32_t Call = 0x1000;
    for (const uint32_t link : {0u, 0x80000000u})
    {
        Image image = ImageWithFunction(Function, PushFrame);
        image.Write(Call, Branch(Call, Function) | link);
        Plan plan;
        Check(plan.AddCall(3, Call, Function, image.bytes), "planned");
        plan.Apply(image.bytes, Cave);
        Check(plan.CountWritten(3) == 1 && plan.CountWritten(0) == 0, "written");
        Check(image.Read(Call) == (Branch(Call, Cave) | link), "the call goes to the cave, and links as before");
        Check(image.Read(Cave + 4) == Svc(FUNCTION_HOOK_SVC_FIRST + 3), "the cave enters the emulator with the number of the hook");
        Check(BranchTarget(image.Read(MovedInstruction), MovedInstruction) == Function, "then goes to the function");
        Check(image.Read(Function) == PushFrame, "other calls of the function are not hooked");
    }
    const Image image = ImageWithFunction(Function, PushFrame);
    Check(!Plan{}.AddCall(0, Function, Function + 8, image.bytes), "only a bl or b is a call");
    std::puts("PASS: one call of a function is hooked");
}

void MovesRelativeInstructions()
{
    constexpr uint32_t Target = 0x1010;
    Image branch = ImageWithFunction(Function, Branch(Function, Target));
    PlanFor(branch).Apply(branch.bytes, Cave);
    Check(BranchTarget(branch.Read(MovedInstruction), MovedInstruction) == Target, "a moved branch keeps its target");

    for (const uint32_t page : {0x1000u, 0x3000u, 0x7000u, 0x9000u})
    {
        Image adrp = ImageWithFunction(Function, Adrp(Function, page, 8));
        PlanFor(adrp).Apply(adrp.bytes, Cave);
        Check(AdrpPage(adrp.Read(MovedInstruction), MovedInstruction) == page, "a moved adrp keeps its page");
        Check((adrp.Read(MovedInstruction) & 31) == 8, "a moved adrp keeps its register");
    }
    std::puts("PASS: b and adrp are encoded again for the cave");
}

void LeavesOutImmovableInstructions()
{
    constexpr uint32_t Immovable[] = {
        0x00000000, // udf
        0x10000080, // adr x0
        0x58000080, // ldr x0, literal
        0x1C000080, // ldr s0, literal
        0xD8000080, // prfm literal
        0x94000010, // bl
        0x54000080, // b.eq
        0xB4000080, // cbz x0
        0x35000080, // cbnz w0
        0x36000080, // tbz w0
        0x37000080, // tbnz w0
        0xD4000001, // svc #0
        0xD4200000, // brk #0
        0xD53BD040, // mrs x0, tpidr_el0
        0xD5033BBF, // dmb ish
        0xC85F7C00, // ldxr x0
        0x08207C02, // casp w0
    };
    for (const uint32_t instruction : Immovable)
    {
        const Image image = ImageWithFunction(Function, instruction);
        if (Plan{}.AddFunction(0, Function, image.bytes))
        {
            std::fprintf(stderr, "instruction %08x\n", instruction);
            Check(false, "left out");
        }
    }
    constexpr uint32_t Movable[] = {Nop, 0xD503245F /* bti c */, 0xD503233F /* paciasp */, 0xD65F03C0 /* ret */, 0xF9400000 /* ldr x0, [x0] */};
    for (const uint32_t instruction : Movable)
    {
        const Image image = ImageWithFunction(Function, instruction);
        Check(Plan{}.AddFunction(0, Function, image.bytes), "hooked");
    }
    std::puts("PASS: functions whose first instruction cannot move are left alone");
}

void LeavesOutModdedCode()
{
    for (const uint32_t changed : {0u, 4u, 8u, 12u})
    {
        Image image = ImageWithFunction(Function, PushFrame);
        Plan plan = PlanFor(image);
        image.Write(Function + changed, 0x52800020);
        const Image modded = image;
        plan.Apply(image.bytes, Cave);
        Check(plan.CountWritten(0) == 0 && image.bytes == modded.bytes, "a function a mod changed keeps the mod's code");
    }
    std::puts("PASS: a function changed by a mod is left alone");
}

void HooksNeighbours()
{
    for (const uint32_t distance : {4u, 8u, 12u, 16u})
    {
        Image image = ImageWithFunction(Function, PushFrame);
        Plan plan;
        Check(plan.AddFunction(0, Function + distance, image.bytes) && plan.AddFunction(1, Function, image.bytes), "planned");
        plan.Apply(image.bytes, Cave);
        Check(plan.CountWritten(0) == 1 && plan.CountWritten(1) == 1, "the hook of the next function is not a mod's change");
        Check(BranchTarget(image.Read(Function), Function) == Cave + SiteBytes, "the function before");
        Check(BranchTarget(image.Read(Function + distance), Function + distance) == Cave, "the function after");
    }
    std::puts("PASS: functions right after each other are both hooked");
}

void HooksAnAddressOnce()
{
    Image image = ImageWithFunction(Function, PushFrame);
    Plan plan = PlanFor(image);
    Check(!plan.AddFunction(1, Function, image.bytes), "another name for the same function is left out");
    Check(plan.AddFunction(2, Function + 0x40, image.bytes), "planned");
    plan.Apply(image.bytes, Cave);
    Check(image.Read(Cave + SiteBytes + 4) == Svc(FUNCTION_HOOK_SVC_FIRST + 2), "each hook has its own code");

    Image load_pass = ImageWithFunction(Function, PushFrame);
    plan.Apply(load_pass.bytes, Cave);
    Check(load_pass.bytes == image.bytes, "the load pass writes what the layout pass wrote");
    std::puts("PASS: an address is hooked once, and both passes agree");
}

void StaysInBounds()
{
    Image image = ImageWithFunction(Function, PushFrame);
    for (const uint32_t outside : {ImageSize - 4, Function + 2, 0xFFFFFFF0u})
    {
        Check(!Plan{}.AddFunction(0, outside, image.bytes), "functions outside the image");
        Check(!Plan{}.AddCall(0, outside, Function, image.bytes), "calls outside the image");
        Check(!Plan{}.AddCall(0, Function, outside, image.bytes), "calls to outside the image");
    }

    Plan plan = PlanFor(image);
    const Image before = image;
    for (const uint32_t cave : {ImageSize - 24, ImageSize, 0xF0000000u})
    {
        plan.Apply(image.bytes, cave);
        Check(plan.CountWritten(0) == 0 && image.bytes == before.bytes, "a cave outside the image writes nothing");
    }
    std::puts("PASS: nothing is read or written outside the module");
}
} // namespace

int main()
{
    HooksAFunction();
    HooksACall();
    MovesRelativeInstructions();
    LeavesOutImmovableInstructions();
    LeavesOutModdedCode();
    HooksNeighbours();
    HooksAnAddressOnce();
    StaysInBounds();
    return 0;
}
