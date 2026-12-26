// SPDX-License-Identifier: GPL-2.0-or-later
// Guest pointer authentication on host threads whose keys differ, as each emulated core's thread has on Android.
#include <cerrno>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sys/auxv.h>
#include <thread>

#include "nce/host_pointer_auth.h"

namespace
{
constexpr unsigned long HwcapPaca = 1UL << 30;
constexpr uint64_t Pointer = 0x0000007f12345670ULL;
constexpr uint64_t Modifier = 0x00000000deadbeefULL;

enum class Instruction
{
    Pacia,
    Pacib,
    Pacda,
    Pacdb,
    Autia,
};

thread_local sigjmp_buf t_fault_return;

void ReturnFromFault(int)
{
    siglongjmp(t_fault_return, 1);
}

void Check(bool value, const char * message)
{
    if (!value)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

// An authentication failure raises SIGILL with FEAT_FPAC and corrupts the pointer without it.
bool Execute(Instruction instruction, uint64_t value, uint64_t & result)
{
    if (sigsetjmp(t_fault_return, 1) != 0)
    {
        return false;
    }
    register uint64_t x16 asm("x16") = value;
    register uint64_t x17 asm("x17") = Modifier;
    switch (instruction)
    {
    case Instruction::Pacia: asm volatile(".inst 0xDAC10230" : "+r"(x16) : "r"(x17)); break; // PACIA X16, X17
    case Instruction::Pacib: asm volatile(".inst 0xDAC10630" : "+r"(x16) : "r"(x17)); break; // PACIB X16, X17
    case Instruction::Pacda: asm volatile(".inst 0xDAC10A30" : "+r"(x16) : "r"(x17)); break; // PACDA X16, X17
    case Instruction::Pacdb: asm volatile(".inst 0xDAC10E30" : "+r"(x16) : "r"(x17)); break; // PACDB X16, X17
    case Instruction::Autia: asm volatile(".inst 0xDAC11230" : "+r"(x16) : "r"(x17)); break; // AUTIA X16, X17
    }
    result = x16;
    return true;
}

void BecomeCoreThreadWithOwnKey()
{
    Check(prctl(PR_PAC_RESET_KEYS, PR_PAC_APIAKEY, 0, 0, 0) == 0, "PR_PAC_RESET_KEYS");
    Check(Core::DisableHostPointerAuthKeys(), "DisableHostPointerAuthKeys");
}

void Sign(uint64_t & signed_pointer)
{
    BecomeCoreThreadWithOwnKey();
    Check(Execute(Instruction::Pacia, Pointer, signed_pointer), "PACIA");
}

void Authenticate(uint64_t signed_pointer)
{
    BecomeCoreThreadWithOwnKey();
    uint64_t pointer = 0;
    Check(Execute(Instruction::Autia, signed_pointer, pointer), "AUTIA on another core's thread raised SIGILL");
    Check(pointer == Pointer, "AUTIA on another core's thread corrupted the pointer");
}

void SignOnOneThreadAuthenticateOnAnother()
{
    uint64_t signed_pointer = 0;
    std::thread signer(Sign, std::ref(signed_pointer));
    signer.join();
    std::thread authenticator(Authenticate, signed_pointer);
    authenticator.join();
}

void CheckSigningLeavesPointerUnchanged()
{
    const Instruction instructions[] = {Instruction::Pacia, Instruction::Pacib, Instruction::Pacda, Instruction::Pacdb};
    for (Instruction instruction : instructions)
    {
        uint64_t result = 0;
        Check(Execute(instruction, Pointer, result) && result == Pointer, "PAC changed the pointer with the keys disabled");
    }
}

void RunCoreThreadThatSigns()
{
    BecomeCoreThreadWithOwnKey();
    CheckSigningLeavesPointerUnchanged();
}

void RunCoreThreadThatCreatesThread()
{
    BecomeCoreThreadWithOwnKey();
    std::thread child(CheckSigningLeavesPointerUnchanged);
    child.join();
}

void RunOnThread(void (*body)())
{
    std::thread thread(body);
    thread.join();
}
} // namespace

int main()
{
    if ((getauxval(AT_HWCAP) & HwcapPaca) == 0)
    {
        std::printf("SKIP: the host has no address authentication\n");
        return 0;
    }
    if (prctl(PR_PAC_GET_ENABLED_KEYS, 0, 0, 0, 0) < 0)
    {
        std::printf("SKIP: the kernel has no PR_PAC_SET_ENABLED_KEYS (errno %d)\n", errno);
        return 0;
    }
    std::signal(SIGILL, ReturnFromFault);

    SignOnOneThreadAuthenticateOnAnother();
    RunOnThread(RunCoreThreadThatSigns);
    RunOnThread(RunCoreThreadThatCreatesThread);
    std::printf("PASS\n");
    return 0;
}
