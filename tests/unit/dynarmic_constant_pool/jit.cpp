// SPDX-License-Identifier: GPL-2.0-or-later
// The x64 JIT's constant pool holds every 64-bit immediate an XMM register takes, and before this
// test's fix it was never emptied: once the code of a session had used 131072 distinct constants,
// the JIT stopped on "Constant pool full", whatever was cleared meanwhile. Each block here
// broadcasts its own immediate (MOVZ, MOVK, DUP V0.2D, X0), so every block adds one constant.
// The JIT must clear its cache before the pool is full, and blocks compiled again afterwards must
// still load the right constants.

#include "dynarmic/interface/A64/a64.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>

namespace {

void Require(bool ok, const char* message, std::uint64_t block = 0) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s (block %llu)\n", message,
                     static_cast<unsigned long long>(block));
        std::exit(1);
    }
}

// Block b starts at b * 16: MOVZ X0, #lo; MOVK X0, #hi, LSL #16; DUP V0.2D, X0; SVC #0
constexpr std::uint64_t BlockValue(std::uint64_t block) {
    return (block & 0xffff) | (((block >> 16) | 0x4000) << 16);
}

struct Env final : Dynarmic::A64::UserCallbacks {
    Dynarmic::A64::Jit* jit{};

    std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A64::VAddr vaddr) override {
        const std::uint64_t block = vaddr / 16;
        const std::uint64_t value = BlockValue(block);
        switch ((vaddr / 4) % 4) {
        case 0:
            return 0xD2800000U | static_cast<std::uint32_t>((value & 0xffff) << 5);
        case 1:
            return 0xF2A00000U | static_cast<std::uint32_t>(((value >> 16) & 0xffff) << 5);
        case 2:
            return 0x4E080C00U;  // DUP V0.2D, X0
        default:
            return 0xD4000001U;  // SVC #0
        }
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(CpuHaltReason::SupervisorCall); }
    void InterpreterFallback(Dynarmic::A64::VAddr, size_t) override { Require(false, "interpreter fallback"); }
    void ExceptionRaised(Dynarmic::A64::VAddr, Dynarmic::A64::Exception) override { Require(false, "exception"); }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000; }
    std::uint64_t GetCNTPCT() override { return 0; }
    std::uint8_t MemoryRead8(Dynarmic::A64::VAddr) override { std::abort(); }
    std::uint16_t MemoryRead16(Dynarmic::A64::VAddr) override { std::abort(); }
    std::uint32_t MemoryRead32(Dynarmic::A64::VAddr) override { std::abort(); }
    std::uint64_t MemoryRead64(Dynarmic::A64::VAddr) override { std::abort(); }
    Dynarmic::A64::Vector MemoryRead128(Dynarmic::A64::VAddr) override { std::abort(); }
    void MemoryWrite8(Dynarmic::A64::VAddr, std::uint8_t) override { std::abort(); }
    void MemoryWrite16(Dynarmic::A64::VAddr, std::uint16_t) override { std::abort(); }
    void MemoryWrite32(Dynarmic::A64::VAddr, std::uint32_t) override { std::abort(); }
    void MemoryWrite64(Dynarmic::A64::VAddr, std::uint64_t) override { std::abort(); }
    void MemoryWrite128(Dynarmic::A64::VAddr, Dynarmic::A64::Vector) override { std::abort(); }
};

void RunBlock(Dynarmic::A64::Jit& jit, std::uint64_t block) {
    jit.SetVector(0, {0, 0});
    jit.SetPC(block * 16);
    jit.Run();
    const Dynarmic::A64::Vector v = jit.GetVector(0);
    const std::uint64_t expected = BlockValue(block);
    Require(v[0] == expected && v[1] == expected, "V0 holds the block's constant", block);
}

}  // namespace

int main() {
    // Two and a half times the pool (2 MiB of 16-byte constants)
    constexpr std::uint64_t blocks = 320000;
    Env env;
    Dynarmic::A64::UserConfig config{};
    config.callbacks = &env;
    config.optimizations = Dynarmic::all_safe_optimizations;
    Dynarmic::A64::Jit jit(config);
    env.jit = &jit;
    for (std::uint64_t block = 0; block < blocks; ++block) {
        RunBlock(jit, block);
    }
    // Blocks compiled before the clears are compiled again, with new pool slots
    for (std::uint64_t block = 0; block < blocks; block += 997) {
        RunBlock(jit, block);
    }
    std::printf("constant pool: %llu blocks with distinct constants ran\n",
                static_cast<unsigned long long>(blocks));
    return 0;
}
