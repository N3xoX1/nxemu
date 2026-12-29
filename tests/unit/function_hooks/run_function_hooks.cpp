// SPDX-License-Identifier: GPL-2.0-or-later
// The code the loader writes to hook a function, run by the JIT.
#include "core/loader/function_hook_patcher.h"
#include "core/loader/function_hooks.h"
#include "dynarmic/interface/A64/a64.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace
{
using namespace Loader;
using Dynarmic::A64::VAddr;

constexpr uint32_t EndSvc = 0;
constexpr uint32_t CallWithLink = 0x100;
constexpr uint32_t TailCall = 0x140;
constexpr uint32_t Function = 0x200;
constexpr uint32_t Cave = 0x400;
constexpr uint32_t ImageSize = 0x800;
constexpr uint64_t FirstArgument = 0x1122334455667700;
constexpr uint64_t HookResult = 0xFFFFFFFFFFFFFFFF;
constexpr uint32_t HookIndex = 1;

void Check(bool value, const char * message)
{
    if (!value)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

uint32_t Branch(uint32_t opcode, uint32_t from, uint32_t to)
{
    return opcode | (((to - from) / 4) & 0x03FFFFFF);
}

struct Game final : Dynarmic::A64::UserCallbacks
{
    std::vector<uint8_t> image = std::vector<uint8_t>(ImageSize);
    const FunctionHooks * hooks{};
    Dynarmic::A64::Jit * jit{};

    void Write(uint32_t offset, uint32_t word)
    {
        std::memcpy(image.data() + offset, &word, sizeof(word));
    }

    std::optional<uint32_t> MemoryReadCode(VAddr address) override
    {
        Check(address + sizeof(uint32_t) <= image.size(), "runs inside the module");
        uint32_t word{};
        std::memcpy(&word, image.data() + address, sizeof(word));
        return word;
    }

    void CallSVC(uint32_t number) override
    {
        if (number == EndSvc)
        {
            jit->HaltExecution(CpuHaltReason::SupervisorCall);
            return;
        }
        uint64_t arguments[8];
        for (size_t i = 0; i < 8; i++)
        {
            arguments[i] = jit->GetRegister(i);
        }
        hooks->Call(number - FUNCTION_HOOK_SVC_FIRST, arguments);
        for (size_t i = 0; i < 8; i++)
        {
            jit->SetRegister(i, arguments[i]);
        }
    }

    void InterpreterFallback(VAddr, size_t) override { Check(false, "no interpreter fallback"); }
    void ExceptionRaised(VAddr, Dynarmic::A64::Exception) override { Check(false, "no exception"); }
    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 1000000; }
    uint64_t GetCNTPCT() override { return 0; }
    uint8_t MemoryRead8(VAddr) override { std::abort(); }
    uint16_t MemoryRead16(VAddr) override { std::abort(); }
    uint32_t MemoryRead32(VAddr) override { std::abort(); }
    uint64_t MemoryRead64(VAddr) override { std::abort(); }
    Dynarmic::A64::Vector MemoryRead128(VAddr) override { std::abort(); }
    void MemoryWrite8(VAddr, uint8_t) override { std::abort(); }
    void MemoryWrite16(VAddr, uint16_t) override { std::abort(); }
    void MemoryWrite32(VAddr, uint32_t) override { std::abort(); }
    void MemoryWrite64(VAddr, uint64_t) override { std::abort(); }
    void MemoryWrite128(VAddr, Dynarmic::A64::Vector) override { std::abort(); }
};

struct HookCalls
{
    uint32_t count{};
    bool handles{};
};

bool OnCall(const uint64_t * arguments, uint64_t * result, void * userData)
{
    HookCalls & calls = *static_cast<HookCalls *>(userData);
    calls.count++;
    for (uint64_t i = 0; i < 8; i++)
    {
        Check(arguments[i] == FirstArgument + i, "the hook gets the arguments of the call");
    }
    *result = HookResult;
    return calls.handles;
}

bool NeverCalled(const uint64_t *, uint64_t *, void *)
{
    Check(false, "only the hook of the function runs");
    return false;
}

enum class Hooked
{
    Function,
    CallWithLink,
    TailCall,
};

void Run(Hooked hooked, uint32_t from, bool handles, const char * name)
{
    Game game;
    // The function: x19 = 1, x0 = x7, return
    game.Write(Function, 0xD2800033);
    game.Write(Function + 4, 0xAA0703E0);
    game.Write(Function + 8, 0xD65F03C0);
    // Callers, which end on return
    game.Write(CallWithLink, Branch(0x94000000, CallWithLink, Function));
    game.Write(CallWithLink + 4, 0xD4000001);
    game.Write(0x120, Branch(0x94000000, 0x120, TailCall));
    game.Write(0x124, 0xD4000001);
    game.Write(TailCall, Branch(0x14000000, TailCall, Function));

    HookCalls calls{.handles = handles};
    FunctionHooks hooks;
    hooks.HookFunction("another", NeverCalled, nullptr);
    hooks.HookFunction("function", OnCall, &calls);

    FunctionHookPatcher::Plan plan;
    const bool added = hooked == Hooked::Function ? plan.AddFunction(HookIndex, Function, game.image)
                                                  : plan.AddCall(HookIndex, hooked == Hooked::TailCall ? TailCall : CallWithLink, Function, game.image);
    plan.Apply(game.image, Cave);
    Check(added && plan.CountWritten(HookIndex) == 1, "hooked");

    Dynarmic::A64::UserConfig config{};
    config.callbacks = &game;
    Dynarmic::A64::Jit jit{config};
    game.jit = &jit;
    game.hooks = &hooks;
    for (size_t i = 0; i < 8; i++)
    {
        jit.SetRegister(i, FirstArgument + i);
    }
    jit.SetRegister(19, 0);
    jit.SetPC(from);
    jit.Run();

    const bool function_ran = jit.GetRegister(19) == 1;
    Check(jit.GetPC() == from + 8, "returns to the caller");
    Check(calls.count == 1, "the hook runs once");
    Check(function_ran != handles, "the function runs only if the hook leaves it the call");
    Check(jit.GetRegister(0) == (handles ? HookResult : FirstArgument + 7), "the caller gets the result");
    for (size_t i = 1; i < 7; i++)
    {
        Check(jit.GetRegister(i) == FirstArgument + i, "the other arguments are unchanged");
    }
    std::printf("PASS: %s, %s\n", name, handles ? "handled by the hook" : "left to the function");
}

void LimitsTheList()
{
    FunctionHooks hooks;
    HookCalls calls{.handles = true};
    hooks.HookFunction("function", OnCall, &calls);
    hooks.HookFunction("function", NeverCalled, nullptr);
    Check(hooks.Count() == 1, "a function has one hook");
    for (uint32_t i = 0; i < FunctionHookPatcher::MaxHooks + 1; i++)
    {
        hooks.HookFunction(std::to_string(i).c_str(), NeverCalled, nullptr);
    }
    Check(hooks.Count() == FunctionHookPatcher::MaxHooks, "there is an SVC for each hook");
    Check(hooks.HasNameStartingWith("func") && !hooks.HasNameStartingWith("unction"), "names are searched by how they start");
    Check(hooks.Find("function") == 0u && !hooks.Find("func").has_value(), "and found by the whole name");

    uint64_t arguments[8];
    for (uint64_t i = 0; i < 8; i++)
    {
        arguments[i] = FirstArgument + i;
    }
    hooks.Call(FunctionHookPatcher::MaxHooks, arguments);
    Check(arguments[0] == FirstArgument && arguments[7] == 0, "an SVC without a hook leaves the call to the function");
    hooks.Clear();
    Check(hooks.Count() == 0, "a new game starts without hooks");
    std::puts("PASS: the list of hooks");
}
} // namespace

int main()
{
    for (const bool handles : {false, true})
    {
        Run(Hooked::Function, CallWithLink, handles, "a hooked function");
        Run(Hooked::Function, 0x120, handles, "a hooked function reached by a tail call");
        Run(Hooked::CallWithLink, CallWithLink, handles, "a hooked bl");
        Run(Hooked::TailCall, 0x120, handles, "a hooked b");
    }
    LimitsTheList();
    return 0;
}
