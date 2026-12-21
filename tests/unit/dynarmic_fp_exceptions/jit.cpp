// SPDX-License-Identifier: GPL-2.0-or-later
// FP compare exceptions in the A64 JIT. FCCMP and FCCMPE with a failed condition load their
// immediate flags and raise nothing, even for a signaling NaN. FCMPE and FCCMPE raise an invalid
// exception on a quiet NaN, FCMP and FCCMP only on a signaling one.

#include "dynarmic/interface/A64/a64.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <vector>

namespace {

int failures = 0;

void Require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

struct A64Env final : Dynarmic::A64::UserCallbacks {
    Dynarmic::A64::Jit* jit{};
    std::vector<std::uint32_t> code;

    std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A64::VAddr vaddr) override {
        const size_t idx = static_cast<size_t>(vaddr / 4);
        if (idx < code.size()) {
            return code[idx];
        }
        return 0xD4000001U;  // SVC #0
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(CpuHaltReason::SupervisorCall); }
    void InterpreterFallback(Dynarmic::A64::VAddr, size_t) override { Require(false, "A64 interpreter fallback"); }
    void ExceptionRaised(Dynarmic::A64::VAddr, Dynarmic::A64::Exception) override { Require(false, "A64 exception"); }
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

constexpr std::uint32_t SNAN = 0x7F800001U;
constexpr std::uint32_t QNAN = 0x7FC00000U;
constexpr std::uint32_t ONE = 0x3F800000U;
constexpr std::uint32_t Z_FLAG = 1U << 30;
constexpr std::uint32_t IOC = 1U << 0;

struct Result {
    std::uint32_t nzcv;
    std::uint32_t fpsr;
    std::uint64_t x0;
};

Result Run(std::vector<std::uint32_t> code, std::uint32_t s0, std::uint32_t nzcv) {
    A64Env env;
    env.code = std::move(code);
    env.code.push_back(0xD4000001U);  // SVC #0
    Dynarmic::A64::UserConfig config{};
    config.callbacks = &env;
    config.optimizations = Dynarmic::all_safe_optimizations;
    Dynarmic::A64::Jit jit(config);
    env.jit = &jit;
    std::array<Dynarmic::A64::Vector, 32> vecs{};
    vecs[0] = {s0, 0};
    vecs[1] = {ONE, 0};
    jit.SetVectors(vecs);
    jit.SetFpcr(0);
    jit.SetFpsr(0);
    jit.SetPstate(nzcv);
    jit.SetRegister(0, 0x55);
    jit.SetPC(0);
    jit.Run();
    return {jit.GetPstate() & 0xF0000000U, jit.GetFpsr(), jit.GetRegister(0)};
}

constexpr std::uint32_t FCCMP_S0_S1_0_EQ = 0x1E210400U;
constexpr std::uint32_t FCCMPE_S0_S1_0_EQ = 0x1E210410U;
constexpr std::uint32_t FCMP_S0_S1 = 0x1E212000U;
constexpr std::uint32_t FCMPE_S0_S1 = 0x1E212010U;
constexpr std::uint32_t CSET_W0_EQ = 0x1A9F17E0U;

void ConditionalCompares() {
    for (const std::uint32_t insn : {FCCMP_S0_S1_0_EQ, FCCMPE_S0_S1_0_EQ}) {
        const bool e = insn == FCCMPE_S0_S1_0_EQ;
        for (const std::uint32_t nan : {SNAN, QNAN}) {
            const Result skipped = Run({insn}, nan, 0);
            Check(skipped.nzcv == 0, "a failed condition loads the immediate flags");
            Check((skipped.fpsr & IOC) == 0, "a failed condition raises no exception");
            const Result taken = Run({insn}, nan, Z_FLAG);
            Check(taken.nzcv == 0x30000000U, "a passed condition compares unordered");
            const bool raises = nan == SNAN || e;
            Check(((taken.fpsr & IOC) != 0) == raises, "a passed condition raises as FCMP(E) does");
        }
        const Result ordered = Run({insn}, ONE, Z_FLAG);
        Check(ordered.nzcv == 0x60000000U && (ordered.fpsr & IOC) == 0, "equal operands compare equal");
    }
}

void Compares() {
    const Result fcmp = Run({FCMP_S0_S1}, QNAN, 0);
    Check(fcmp.nzcv == 0x30000000U && (fcmp.fpsr & IOC) == 0, "FCMP raises nothing on a quiet NaN");
    const Result fcmpe = Run({FCMPE_S0_S1}, QNAN, 0);
    Check(fcmpe.nzcv == 0x30000000U && (fcmpe.fpsr & IOC) != 0, "FCMPE raises on a quiet NaN");
    const Result fused = Run({FCMPE_S0_S1, CSET_W0_EQ}, QNAN, 0);
    Check(fused.x0 == 0 && (fused.fpsr & IOC) != 0, "FCMPE feeding CSET raises on a quiet NaN");
    const Result signaling = Run({FCMP_S0_S1}, SNAN, 0);
    Check((signaling.fpsr & IOC) != 0, "FCMP raises on a signaling NaN");
}

}  // namespace

int main() {
    ConditionalCompares();
    Compares();
    if (failures != 0) {
        return 1;
    }
    std::puts("FP compare exceptions OK");
    return 0;
}
