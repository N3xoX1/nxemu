// SPDX-License-Identifier: GPL-2.0-or-later
// Compile and execute real AArch64 blocks with every GPR and SIMD register live.
#include "dynarmic/interface/A64/a64.h"
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace Dynarmic;
using namespace Dynarmic::A64;
using Clock = std::chrono::steady_clock;
void Require(bool ok, const char *message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}
struct Environment final : UserCallbacks {
    Jit *jit{};
    size_t rounds{1}, compilations{}, svc_calls{};
    bool indirect{};
    std::uint32_t increment{1};
    std::vector<std::uint32_t> program; // Replaces the generated blocks when not empty
    Clock::time_point start;
    std::chrono::nanoseconds compilation_time{};
    std::optional<std::uint32_t> MemoryReadCode(VAddr address) override {
        if (indirect) {
            switch (address) {
            case 0x1000: return 0xd1000400; // sub x0,x0,#1
            case 0x1004: return 0xb4000040; // cbz x0,exit
            case 0x1008: return 0xd61f0020; // br x1
            case 0x100c: return 0xd4000001; // svc #0
            case 0x2000: return 0x910000e7 | (increment << 10); // add x7,x7,#imm
            case 0x2004: return 0xd61f0040; // br x2
            default: std::abort();
            }
        }
        if (!program.empty())
            return address / 4 < program.size() ? program[address / 4] : 0xd4000001; // SVC #0
        const auto index = (address & 4095) / 4;
        const auto operation = index % 63;
        const auto salt = (address >> 12) % 29;
        if (index == rounds * 63)
            return 0xeb01001f; // CMP X0, X1
        if (index == rounds * 63 + 1)
            return 0x9a820020; // CSEL X0, X1, X2, EQ
        if (index > rounds * 63 + 1)
            return 0xd4000001; // SVC #0
        if (operation < 31) {
            const auto d = operation;
            const auto n = (d + 1 + salt) % 31;
            const auto m = (d + 7) % 31;
            return static_cast<std::uint32_t>(0x8b000000 | (m << 16) | (n << 5) | d);
        }
        const auto d = operation - 31;
        const auto n = (d + 1 + salt) % 32;
        const auto m = (d + 7) % 32;
        return static_cast<std::uint32_t>(0x4ee08400 | (m << 16) | (n << 5) | d);
    }
    void OnCompilation(bool begin) override {
        if (begin) {
            start = Clock::now();
            ++compilations;
        } else
            compilation_time += Clock::now() - start;
    }
    void CallSVC(std::uint32_t) override {
        ++svc_calls;
        jit->HaltExecution(CpuHaltReason::SupervisorCall);
    }
    void InterpreterFallback(VAddr, size_t) override { Require(false, "interpreter fallback"); }
    void ExceptionRaised(VAddr, Exception) override { Require(false, "unexpected exception"); }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000; }
    std::uint64_t GetCNTPCT() override { return 0; }
    std::uint8_t MemoryRead8(VAddr) override { std::abort(); }
    std::uint16_t MemoryRead16(VAddr) override { std::abort(); }
    std::uint32_t MemoryRead32(VAddr) override { std::abort(); }
    std::uint64_t MemoryRead64(VAddr) override { std::abort(); }
    Vector MemoryRead128(VAddr) override { std::abort(); }
    void MemoryWrite8(VAddr, std::uint8_t) override { std::abort(); }
    void MemoryWrite16(VAddr, std::uint16_t) override { std::abort(); }
    void MemoryWrite32(VAddr, std::uint32_t) override { std::abort(); }
    void MemoryWrite64(VAddr, std::uint64_t) override { std::abort(); }
    void MemoryWrite128(VAddr, Vector) override { std::abort(); }
};

void Indirect(bool benchmark, OptimizationFlag flags) {
    Environment env;
    env.indirect = true;
    UserConfig config{};
    config.callbacks = &env;
    config.optimizations = flags;
    config.notify_compilation = true;
    config.code_cache_size = 128 * 1024 * 1024;
    Jit jit(config);
    env.jit = &jit;
    auto run = [&](size_t count) {
        jit.SetPC(0x1000);
        jit.SetRegister(0, count);
        jit.SetRegister(1, 0x2000);
        jit.SetRegister(2, 0x1000);
        jit.SetRegister(7, 0);
        jit.ClearHalt(CpuHaltReason::SupervisorCall);
        jit.Run();
        Require(jit.GetRegister(7) == (count - 1) * env.increment, "indirect dispatch target");
    };
    run(100);
    const auto initial = env.compilations;
    if (benchmark) {
        const auto start = Clock::now();
        for (size_t i = 0; i < 100; ++i) run(50000);
        const auto ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
        std::printf("indirect_loop_ns,%.3f\n", ns / 5000000);
    }
    jit.InvalidateCacheRange(0x4000, 0x1000);
    run(100);
    Require(env.compilations == initial, "unrelated invalidation");
    env.increment = 2;
    jit.InvalidateCacheRange(0x2001, 1);
    run(100);
    Require(env.compilations == initial + 1, "partial target invalidation");
    jit.SetFpcr(0x400000);
    run(100);
    Require(env.compilations > initial + 1, "different FPCR mode");
    jit.SetFpcr(0);
    env.increment = 3;
    jit.ClearCache();
    run(100);
}

void Run(size_t blocks, size_t rounds, OptimizationFlag optimizations) {
    Environment env;
    env.rounds = rounds;
    UserConfig config{};
    config.callbacks = &env;
    config.optimizations = optimizations;
    config.notify_compilation = true;
#if defined(__aarch64__) || defined(_M_ARM64)
    config.code_cache_size = 128 * 1024 * 1024;
#else
    config.code_cache_size = 256 * 1024 * 1024;
#endif
    Jit jit(config);
    env.jit = &jit;
    auto pass = [&](bool warm) {
        const auto begin = Clock::now();
        for (size_t block = 0; block < blocks; ++block) {
            std::array<std::uint64_t, 31> expected;
            std::array<Vector, 32> vectors;
            for (size_t i = 0; i < expected.size(); ++i)
                expected[i] = (block + i + 1) * 0x123456789abcdefULL;
            for (size_t i = 0; i < vectors.size(); ++i)
                vectors[i] = {i + block, ~std::uint64_t(i + block)};
            jit.SetRegisters(expected);
            jit.SetVectors(vectors);
            for (size_t round = 0; round < rounds; ++round) {
                for (size_t d = 0; d < expected.size(); ++d)
                    expected[d] = expected[(d + 1 + block % 29) % 31] + expected[(d + 7) % 31];
                for (size_t d = 0; d < vectors.size(); ++d)
                    for (size_t lane = 0; lane < 2; ++lane)
                        vectors[d][lane] =
                            vectors[(d + 1 + block % 29) % 32][lane] + vectors[(d + 7) % 32][lane];
            }
            expected[0] = expected[0] == expected[1] ? expected[1] : expected[2];
            jit.ClearHalt(CpuHaltReason::SupervisorCall);
            jit.SetPC(block * 4096);
            jit.Run();
            Require(jit.GetRegisters() == expected, "GPR differential result");
            Require(jit.GetVectors() == vectors, "SIMD differential result");
            Require(env.svc_calls == block + 1 + (warm ? blocks : 0),
                    "SVC must execute exactly once");
        }
        return std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    };
    const double cold = pass(false);
    const auto compilation_time = env.compilation_time;
    Require(env.compilations == blocks, "one cold compilation per block");
    const double warm = pass(true);
    Require(env.compilations == blocks, "warm execution must reuse compiled blocks");
    // Invalidation must rebuild the block and retain correct semantics.
    const auto before_invalidation = jit.GetRegisters();
    jit.InvalidateCacheRange(0, 4096);
    jit.ClearHalt(CpuHaltReason::SupervisorCall);
    jit.SetPC(0);
    jit.Run();
    Require(env.compilations == blocks + 1, "range invalidation must recompile");
    auto expected = before_invalidation;
    for (size_t round = 0; round < rounds; ++round)
        for (size_t d = 0; d < expected.size(); ++d)
            expected[d] = expected[(d + 1) % 31] + expected[(d + 7) % 31];
    expected[0] = expected[0] == expected[1] ? expected[1] : expected[2];
    Require(jit.GetRegisters() == expected, "recompiled GPR differential result");
    std::printf("blocks,rounds,cold_ms,jit_compile_ms,warm_ms\n%zu,%zu,%.3f,%.3f,%.3f\n", blocks,
                rounds, cold, std::chrono::duration<double, std::milli>(compilation_time).count(),
                warm);
}

// UCVTF S0, X0 has two paths at run time. A register spilled on only one of them loses its
// value on the other. Hosts with AVX-512 convert in one instruction and cannot fail here.
void TestUnsignedToSingleUnderPressure() {
    Environment env;
    const auto add = [](std::uint32_t d, std::uint32_t m) {
        return 0x8b000000 | (m << 16) | (d << 5) | d; // ADD Xd, Xd, Xm
    };
    for (std::uint32_t i = 1; i <= 15; ++i)
        env.program.push_back(add(i, 16 + i % 15));
    env.program.push_back(0x9e230000); // UCVTF S0, X0
    for (std::uint32_t i = 1; i <= 15; ++i)
        env.program.push_back(add(i, 16 + (i + 3) % 15));

    UserConfig config{};
    config.callbacks = &env;
    config.optimizations = Dynarmic::all_safe_optimizations;
    Jit jit(config);
    env.jit = &jit;
    constexpr std::array<std::uint64_t, 5> inputs{0, 1, 0x7fffffffffffffff, 0x8000000000000001,
                                                  0xffffffffffffffff};
    constexpr std::array<float, 5> results{0.0f, 1.0f, 0x1p63f, 0x1p63f, 0x1p64f};
    for (size_t test = 0; test < inputs.size(); ++test) {
        std::array<std::uint64_t, 31> registers{};
        for (size_t i = 1; i < registers.size(); ++i)
            registers[i] = 0x1111000000000000 + i * 0x123456789;
        registers[0] = inputs[test];
        auto expected = registers;
        for (size_t i = 1; i <= 15; ++i)
            expected[i] += registers[16 + i % 15] + registers[16 + (i + 3) % 15];
        jit.SetRegisters(registers);
        jit.ClearHalt(CpuHaltReason::SupervisorCall);
        jit.SetPC(0);
        jit.Run();
        Require(jit.GetVector(0) == Vector{std::bit_cast<std::uint32_t>(results[test]), 0},
                "UCVTF result");
        Require(jit.GetRegisters() == expected, "live GPR corrupted across UCVTF");
    }
}

// FCMEQ V0.8H, V1.8H, V2.8H runs on the host's half conversions, except in the FZ16 and AHP
// modes, which call a function instead. Both must read each argument once.
void TestHalfCompareModes() {
#if defined(__x86_64__) || defined(_M_X64)
    Environment env;
    env.program = {0x4e422420};
    UserConfig config{};
    config.callbacks = &env;
    config.optimizations = Dynarmic::all_safe_optimizations;
    Jit jit(config);
    env.jit = &jit;
    constexpr std::uint32_t flush_halves = 1U << 19, alternative_halves = 1U << 26;
    // Lanes: 1.0 == 1.0, 1.0 == 2.0, smallest denormal == 0, NaN == NaN. Comparisons
    // ignore the AHP mode, so NaN stays a NaN there.
    const Vector left{0x7e00'0001'3c00'3c00, 0}, right{0x7e00'0000'4000'3c00, 0};
    for (const auto& [fpcr, lanes] : {std::pair<std::uint32_t, std::uint64_t>{0, 0x0000'0000'0000'ffff},
                                      {flush_halves, 0x0000'ffff'0000'ffff},
                                      {alternative_halves, 0x0000'0000'0000'ffff}}) {
        jit.SetFpcr(fpcr);
        jit.SetVector(1, left);
        jit.SetVector(2, right);
        jit.ClearHalt(CpuHaltReason::SupervisorCall);
        jit.SetPC(0);
        jit.Run();
        Require(jit.GetVector(0) == Vector{lanes, 0xffff'ffff'ffff'ffff}, "FCMEQ of halves");
    }
#endif
}
} // namespace
int main(int argc, char **argv) {
    const bool bench = argc > 1 && std::string_view(argv[1]) == "--benchmark";
    const bool branches = argc > 1 && std::string_view(argv[1]) == "--indirect";
    Indirect(branches, Dynarmic::all_safe_optimizations);
    Indirect(false, Dynarmic::all_safe_optimizations & ~OptimizationFlag::FastDispatch);
    if (branches) return 0;
    Run(bench ? 10000 : 100, 1, Dynarmic::all_safe_optimizations);
    Run(bench ? 10000 : 100, 6, Dynarmic::all_safe_optimizations);
    Run(100, 3, Dynarmic::no_optimizations);
    TestUnsignedToSingleUnderPressure();
    TestHalfCompareModes();
}
