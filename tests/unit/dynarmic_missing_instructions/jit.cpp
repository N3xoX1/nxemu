// SPDX-License-Identifier: GPL-2.0-or-later
// Instructions a backend or a frontend left out: scalar saturating arithmetic, half-precision
// scalars, the 32-bit SHA1 instructions and the system registers EL0 cannot reach.

#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/interface/A64/a64.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__linux__) && defined(__aarch64__)
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

namespace {

void Require(bool ok, const std::string& message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message.c_str());
        std::exit(1);
    }
}

constexpr std::uint32_t SVC_A64 = 0xD4000001;
constexpr std::uint32_t SVC_A32 = 0xEF000000;
constexpr std::uint32_t FPSR_QC = 1u << 27;
constexpr std::uint64_t COUNTER = 0x123456789ABCDEF;

struct A64Env final : Dynarmic::A64::UserCallbacks {
    using VAddr = Dynarmic::A64::VAddr;
    using Vector = Dynarmic::A64::Vector;
    Dynarmic::A64::Jit* jit{};
    std::vector<std::uint32_t> code;
    std::optional<Dynarmic::A64::Exception> exception;

    std::optional<std::uint32_t> MemoryReadCode(VAddr vaddr) override {
        const std::size_t index = static_cast<std::size_t>(vaddr / 4);
        return index < code.size() ? code[index] : SVC_A64;
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(CpuHaltReason::SupervisorCall); }
    void InterpreterFallback(VAddr, std::size_t) override { Require(false, "A64 interpreter fallback"); }
    void ExceptionRaised(VAddr, Dynarmic::A64::Exception raised) override { exception = raised; }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000; }
    std::uint64_t GetCNTPCT() override { return COUNTER; }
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

struct A32Env final : Dynarmic::A32::UserCallbacks {
    using VAddr = Dynarmic::A32::VAddr;
    Dynarmic::A32::Jit* jit{};
    std::vector<std::uint32_t> code;

    std::uint32_t MemoryRead32(VAddr vaddr) override {
        const std::size_t index = static_cast<std::size_t>(vaddr / 4);
        return index < code.size() ? code[index] : SVC_A32;
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(CpuHaltReason::SupervisorCall); }
    void InterpreterFallback(VAddr, std::size_t) override { Require(false, "A32 interpreter fallback"); }
    void ExceptionRaised(VAddr, Dynarmic::A32::Exception) override { Require(false, "A32 exception"); }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000; }
    std::uint8_t MemoryRead8(VAddr) override { std::abort(); }
    std::uint16_t MemoryRead16(VAddr) override { std::abort(); }
    std::uint64_t MemoryRead64(VAddr) override { std::abort(); }
    void MemoryWrite8(VAddr, std::uint8_t) override { std::abort(); }
    void MemoryWrite16(VAddr, std::uint16_t) override { std::abort(); }
    void MemoryWrite32(VAddr, std::uint32_t) override { std::abort(); }
    void MemoryWrite64(VAddr, std::uint64_t) override { std::abort(); }
};

struct Result {
    std::uint64_t x0;
    Dynarmic::A64::Vector v0;
    std::uint32_t fpsr;
    std::optional<Dynarmic::A64::Exception> exception;
};

// One JIT for the whole test: every instruction gets its own address, so it is compiled once
class A64Machine {
public:
    A64Machine() {
        Dynarmic::A64::UserConfig config{};
        config.callbacks = &env;
        config.optimizations = Dynarmic::all_safe_optimizations;
        jit.emplace(config);
        env.jit = &*jit;
    }

    // Runs `instruction Vd/Rd=0, Vn=1, Vm=2, Va=3`
    Result Run(std::uint32_t instruction, std::uint64_t n, std::uint64_t m, std::uint64_t a,
               std::optional<Dynarmic::A64::Vector> d = std::nullopt) {
        std::size_t index = 0;
        while (index < env.code.size() && env.code[index] != instruction) {
            index += 2;
        }
        if (index == env.code.size()) {
            env.code.insert(env.code.end(), {instruction, SVC_A64});
        }
        // Garbage above the operands must reach neither the result nor QC
        constexpr std::uint64_t garbage = 0x7FFF7FFF7FFF7FFF;
        jit->SetVector(1, {n, garbage});
        jit->SetVector(2, {m, garbage});
        jit->SetVector(3, {a, garbage});
        jit->SetVector(0, d.value_or(Dynarmic::A64::Vector{garbage, garbage}));
        jit->SetRegister(0, garbage);
        jit->SetFpsr(0);
        jit->SetPC(index * 4);
        env.exception.reset();
        jit->Run();
        return {jit->GetRegister(0), jit->GetVector(0), jit->GetFpsr(), env.exception};
    }

private:
    A64Env env;
    std::optional<Dynarmic::A64::Jit> jit;
};

Result RunA64(std::uint32_t instruction, std::uint64_t n, std::uint64_t m = 0, std::uint64_t a = 0,
              std::optional<Dynarmic::A64::Vector> d = std::nullopt) {
    static A64Machine machine;
    return machine.Run(instruction, n, m, a, d);
}

constexpr std::uint32_t Operands = 2u << 16 | 1u << 5;

struct Saturated {
    std::uint64_t value;
    bool saturated;
};

// Exact reference: the operation on wider integers, then the clamp
Saturated Reference(bool is_unsigned, bool subtract, unsigned bits, std::uint64_t n, std::uint64_t m) {
    const std::uint64_t mask = bits == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1;
    n &= mask;
    m &= mask;
    if (is_unsigned) {
        if (subtract) {
            return n < m ? Saturated{0, true} : Saturated{n - m, false};
        }
        const std::uint64_t sum = (n + m) & mask;
        return sum < n ? Saturated{mask, true} : Saturated{sum, false};
    }
    const std::uint64_t sign = std::uint64_t{1} << (bits - 1);
    const std::uint64_t result = (subtract ? n - m : n + m) & mask;
    const bool overflow = subtract ? ((n ^ m) & (n ^ result) & sign) != 0
                                   : (~(n ^ m) & (n ^ result) & sign) != 0;
    if (!overflow) {
        return {result, false};
    }
    return {(n & sign) != 0 ? sign : sign - 1, true};
}

void TestScalarSaturation() {
    constexpr std::array<std::uint64_t, 10> values{
        0, 1, 0x7F, 0x80, 0xFFFF, 0x7FFF, 0x80000000, 0x7FFFFFFF, 0x8000000000000000, 0xFFFFFFFFFFFFFFFF,
    };
    for (std::uint32_t size = 0; size < 4; ++size) {
        const unsigned bits = 8u << size;
        for (const bool is_unsigned : {false, true}) {
            for (const bool subtract : {false, true}) {
                const std::uint32_t instruction = 0x5E200C00 | std::uint32_t{is_unsigned} << 29 | size << 22
                                                  | (subtract ? 0x2000 : 0) | Operands;
                for (const std::uint64_t n : values) {
                    for (const std::uint64_t m : values) {
                        const Saturated expected = Reference(is_unsigned, subtract, bits, n, m);
                        const Result result = RunA64(instruction, n, m);
                        const std::string name = std::string{is_unsigned ? "UQ" : "SQ"} + (subtract ? "SUB" : "ADD")
                                                 + " scalar, " + std::to_string(bits) + " bits";
                        Require(result.v0 == Dynarmic::A64::Vector{expected.value, 0}, name + ": result");
                        Require(((result.fpsr & FPSR_QC) != 0) == expected.saturated, name + ": QC");
                    }
                }
            }
        }
    }

    // SQDMULH: 2 * n * m, high half
    for (const std::uint32_t size : {1u, 2u}) {
        const unsigned bits = 8u << size;
        const std::int64_t minimum = -(std::int64_t{1} << (bits - 1));
        for (const std::int64_t n : {minimum, minimum + 1, std::int64_t{-3}, std::int64_t{0}, std::int64_t{12345}, -minimum - 1}) {
            for (const std::int64_t m : {minimum, std::int64_t{-1}, std::int64_t{0x4000}, -minimum - 1}) {
                const bool saturated = n == minimum && m == minimum;
                const std::int64_t high = saturated ? -minimum - 1 : (n * m) >> (bits - 1);
                const std::uint64_t mask = (std::uint64_t{1} << bits) - 1;
                const Result result = RunA64(0x5E20B400 | size << 22 | Operands, static_cast<std::uint64_t>(n) & mask,
                                             static_cast<std::uint64_t>(m) & mask);
                Require(result.v0 == Dynarmic::A64::Vector{static_cast<std::uint64_t>(high) & mask, 0}, "SQDMULH scalar: result");
                Require(((result.fpsr & FPSR_QC) != 0) == saturated, "SQDMULH scalar: QC");
            }
        }
    }
}

// SQDMLAL and SQDMLSL by element: accumulator +- 2 * n * m[index], saturated after each step
void TestSaturatingMultiplyAccumulate() {
    constexpr std::uint64_t upper_n = 0x7FFF7FFF7FFF7FFF;  // What Run leaves above the operand
    constexpr std::array<std::uint64_t, 4> operands{0x8000000080007FFF, 0x0001FFFF12348000, 0x7FFFFFFF00000003, 0xFFFFFFFF80000000};
    constexpr std::array<std::uint64_t, 5> accumulators{0, 0x7FFFFFFFFFFFFFFF, 0x8000000000000000, 0x7FFFFFF080000010, 0x123456789ABCDEF0};
    for (const std::uint32_t size : {1u, 2u}) {
        const unsigned bits = 8u << size;
        const std::uint64_t mask = (std::uint64_t{1} << bits) - 1;
        const std::uint64_t wide_mask = bits == 32 ? ~std::uint64_t{0} : 0xFFFFFFFF;
        const std::uint64_t minimum = std::uint64_t{1} << (bits - 1);
        const auto extend = [&](std::uint64_t value) { return static_cast<std::int64_t>((value ^ minimum) - minimum); };
        for (const bool subtract : {false, true}) {
            for (const int form : {0, 1, 2}) {  // Scalar, vector, vector with the upper half of n
                for (std::uint32_t index = 0; index < 64 / bits; ++index) {
                    const std::uint32_t position = size == 1 ? (index >> 1 & 1) << 21 | (index & 1) << 20 : (index & 1) << 21;
                    const std::uint32_t base = form == 0 ? 0x5F003000 : form == 1 ? 0x0F003000 : 0x4F003000;
                    const std::uint32_t instruction = base | (subtract ? 0x4000 : 0) | size << 22 | position | Operands;
                    for (const std::uint64_t n : operands) {
                        for (const std::uint64_t m : operands) {
                            for (const std::uint64_t a : accumulators) {
                                const Dynarmic::A64::Vector accumulator{a, ~a};
                                const std::uint64_t source = form == 2 ? upper_n : n;
                                const std::uint64_t element = m >> (index * bits) & mask;
                                Dynarmic::A64::Vector expected{};
                                bool saturated = false;
                                for (unsigned lane = 0; lane < (form == 0 ? 1 : 64 / bits); ++lane) {
                                    const std::uint64_t value = source >> (lane * bits) & mask;
                                    const bool limit = value == minimum && element == minimum;
                                    const std::uint64_t product = limit ? wide_mask >> 1
                                                                        : static_cast<std::uint64_t>(extend(value) * extend(element)) * 2 & wide_mask;
                                    const unsigned offset = lane * 2 * bits;
                                    const Saturated sum = Reference(false, subtract, 2 * bits, accumulator[offset / 64] >> offset % 64, product);
                                    expected[offset / 64] |= sum.value << offset % 64;
                                    saturated |= limit || sum.saturated;
                                }
                                const Result result = RunA64(instruction, n, m, 0, accumulator);
                                const std::string name = std::string{subtract ? "SQDMLSL" : "SQDMLAL"} + " by element, "
                                                         + std::to_string(bits) + " bits, form " + std::to_string(form);
                                Require(!result.exception, name + ": not implemented");
                                Require(result.v0 == expected, name + ": result");
                                Require(((result.fpsr & FPSR_QC) != 0) == saturated, name + ": QC");
                            }
                        }
                    }
                }
            }
        }
    }
}

bool HostRunsHalfPrecision() {
#if defined(__APPLE__) && defined(__aarch64__)
    int value = 0;
    std::size_t length = sizeof(value);
    return sysctlbyname("hw.optional.arm.FEAT_FP16", &value, &length, nullptr, 0) == 0 && value != 0;
#elif defined(__linux__) && defined(__aarch64__)
    return (getauxval(AT_HWCAP) & HWCAP_FPHP) != 0;
#else
    return true;  // The x64 backend computes them in software
#endif
}

void TestHalfPrecision() {
    constexpr std::uint32_t Hn = 1u << 5;
    constexpr std::uint64_t half_1 = 0x3C00, half_2 = 0x4000, half_3 = 0x4200, half_2_5 = 0x4100, half_minus_2_5 = 0xC100;

    const auto vector = [](std::uint32_t instruction, std::uint64_t n, std::uint64_t expected, const char* name,
                           std::uint64_t m = 0, std::uint64_t a = 0) {
        const Result result = RunA64(instruction, n, m, a);
        Require(result.v0 == Dynarmic::A64::Vector{expected, 0}, name);
    };
    vector(0x1EE0C000 | Hn, half_minus_2_5, half_2_5, "FABS H");
    vector(0x1EE0C000 | Hn, 0xFE01, 0x7E01, "FABS H keeps a NaN payload");
    vector(0x1EE14000 | Hn, half_2_5, half_minus_2_5, "FNEG H");
    vector(0x1EE14000 | Hn, 0x8001, 0x0001, "FNEG H keeps a subnormal");

    if (!HostRunsHalfPrecision()) {
        std::puts("half-precision arithmetic: skipped, the host has none");
        return;
    }
    constexpr std::uint32_t four = 3u << 10 | 2u << 16 | Hn;
    vector(0x1FC00000 | four, half_2, 0x4700, "FMADD H: 2 * 3 + 1", half_3, half_1);
    vector(0x1FC08000 | four, half_2, 0xC500, "FMSUB H: 1 - 2 * 3", half_3, half_1);

    struct Rounding {
        std::uint32_t instruction;
        std::uint64_t positive, negative;  // Of 2.5 and -2.5
        const char* name;
    };
    for (const Rounding& c : {
             Rounding{0x1EE44000, half_2, 0xC000, "FRINTN H"},
             Rounding{0x1EE4C000, half_3, 0xC000, "FRINTP H"},
             Rounding{0x1EE54000, half_2, 0xC200, "FRINTM H"},
             Rounding{0x1EE5C000, half_2, 0xC000, "FRINTZ H"},
             Rounding{0x1EE64000, half_3, 0xC200, "FRINTA H"},
             Rounding{0x1EE74000, half_2, 0xC000, "FRINTX H"},
             Rounding{0x1EE7C000, half_2, 0xC000, "FRINTI H"},
         }) {
        vector(c.instruction | Hn, half_2_5, c.positive, c.name);
        vector(c.instruction | Hn, half_minus_2_5, c.negative, c.name);
    }

    struct Conversion {
        std::uint32_t instruction;
        std::int64_t positive, negative;
        const char* name;
    };
    for (const std::uint32_t sf : {0u, 0x80000000u}) {
        const std::uint64_t mask = sf != 0 ? ~std::uint64_t{0} : 0xFFFFFFFF;
        for (const Conversion& c : {
                 Conversion{0x1EE00000, 2, -2, "FCVTNS from H"},
                 Conversion{0x1EE80000, 3, -2, "FCVTPS from H"},
                 Conversion{0x1EF00000, 2, -3, "FCVTMS from H"},
                 Conversion{0x1EF80000, 2, -2, "FCVTZS from H"},
                 Conversion{0x1EE40000, 3, -3, "FCVTAS from H"},
                 Conversion{0x1EF90000, 2, 0, "FCVTZU from H"},
                 Conversion{0x1EE50000, 3, 0, "FCVTAU from H"},
                 Conversion{0x1ED80000 | (64 - 4) << 10, 40, -40, "FCVTZS from H, 4 fraction bits"},
             }) {
            Require(RunA64(c.instruction | sf | Hn, half_2_5).x0 == (static_cast<std::uint64_t>(c.positive) & mask), c.name);
            Require(RunA64(c.instruction | sf | Hn, half_minus_2_5).x0 == (static_cast<std::uint64_t>(c.negative) & mask), c.name);
        }
    }
}

void TestSystemRegisters() {
    Require(RunA64(0xD53BE020, 0).x0 == COUNTER, "MRS CNTPCT_EL0");
    for (const std::uint32_t instruction : {
             0xD5380000u,  // MRS X0, MIDR_EL1
             0xD51BE020u,  // MSR CNTPCT_EL0, X0
         }) {
        const Result result = RunA64(instruction, 0);
        Require(result.exception == Dynarmic::A64::Exception::UnallocatedEncoding, "a privileged register is undefined");
    }
}

class Sha1Machine {
public:
    using Q = std::array<std::uint32_t, 4>;

    Sha1Machine() {
        for (const std::uint32_t instruction : {
                 0xF2020C44u,  // SHA1C Q0, Q1, Q2
                 0xF2120C44u,  // SHA1P Q0, Q1, Q2
                 0xF2220C44u,  // SHA1M Q0, Q1, Q2
                 0xF2320C44u,  // SHA1SU0 Q0, Q1, Q2
                 0xF3B902C4u,  // SHA1H Q0, Q2
                 0xF3BA0384u,  // SHA1SU1 Q0, Q2
             }) {
            env.code.push_back(instruction);
            env.code.push_back(SVC_A32);
        }
        Dynarmic::A32::UserConfig config{};
        config.callbacks = &env;
        config.arch_version = Dynarmic::A32::ArchVersion::v8;
        config.optimizations = Dynarmic::all_safe_optimizations;
        jit.emplace(config);
        env.jit = &*jit;
        jit->SetCpsr(0x10);
    }

    Q HashUpdate(std::uint32_t function, Q abcd, std::uint32_t e, Q wk) { return Run(function, abcd, {e, 0xDEAD, 0xDEAD, 0xDEAD}, wk); }
    Q Schedule0(Q a, Q b, Q c) { return Run(3, a, b, c); }
    std::uint32_t Rotate(std::uint32_t a) {
        const Q result = Run(4, {1, 2, 3, 4}, {}, {a, 5, 6, 7});
        Require(result[1] == 0 && result[2] == 0 && result[3] == 0, "SHA1H clears the rest of the register");
        return result[0];
    }
    Q Schedule1(Q a, Q b) { return Run(5, a, {}, b); }

private:
    Q Run(std::uint32_t index, Q q0, Q q1, Q q2) {
        auto& registers = jit->ExtRegs();
        std::copy(q0.begin(), q0.end(), registers.begin());
        std::copy(q1.begin(), q1.end(), registers.begin() + 4);
        std::copy(q2.begin(), q2.end(), registers.begin() + 8);
        jit->Regs()[15] = index * 8;
        jit->Run();
        Q result;
        std::copy_n(registers.begin(), 4, result.begin());
        return result;
    }

    A32Env env;
    std::optional<Dynarmic::A32::Jit> jit;
};

// SHA-1("abc"), whose digest FIPS 180 gives
void TestSha1A32() {
    using Q = Sha1Machine::Q;
    Sha1Machine machine;
    std::array<Q, 20> w{};
    w[0][0] = 0x61626380;
    w[3][3] = 24;
    for (std::size_t i = 4; i < 20; ++i) {
        w[i] = machine.Schedule1(machine.Schedule0(w[i - 4], w[i - 3], w[i - 2]), w[i - 1]);
    }

    const Q initial{0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476};
    constexpr std::uint32_t initial_e = 0xC3D2E1F0;
    constexpr std::array<std::uint32_t, 4> constants{0x5A827999, 0x6ED9EBA1, 0x8F1BBCDC, 0xCA62C1D6};
    constexpr std::array<std::uint32_t, 4> functions{0, 1, 2, 1};  // Choose, parity, majority, parity
    Q abcd = initial;
    std::uint32_t e = initial_e;
    for (std::size_t i = 0; i < 20; ++i) {
        Q wk = w[i];
        for (std::uint32_t& word : wk) {
            word += constants[i / 5];
        }
        const std::uint32_t next_e = machine.Rotate(abcd[0]);
        abcd = machine.HashUpdate(functions[i / 5], abcd, e, wk);
        e = next_e;
    }
    for (std::size_t i = 0; i < 4; ++i) {
        abcd[i] += initial[i];
    }
    Require(abcd == Q{0xA9993E36, 0x4706816A, 0xBA3E2571, 0x7850C26C} && e + initial_e == 0x9CD0D89D,
            "SHA-1 of \"abc\" with the A32 instructions");
}

// D0 = D1 op D2 and Q0 = Q1 op Q2 on 64-bit lanes, which the decoder refused
void TestSaturate64A32() {
    constexpr std::uint64_t smax = 0x7FFFFFFFFFFFFFFF, smin = 0x8000000000000000, umax = ~std::uint64_t{0};
    using Lanes = std::array<std::uint64_t, 2>;
    struct Case {
        const char* name;
        std::uint32_t instruction;
        Lanes n, m, expected;
        bool saturated;
    };
    // The Q registers are Q0, Q2 and Q3. The second lane of the D forms keeps its value.
    constexpr std::uint64_t old = 0x1122334455667788;
    const std::array cases{
        Case{"VQADD.S64 Q", 0xF2340056, {smax, 0xFFFFFFFF}, {1, 1}, {smax, 0x100000000}, true},
        Case{"VQADD.S64 Q", 0xF2340056, {smin, 5}, {umax, umax}, {smin, 4}, true},
        Case{"VQADD.U64 Q", 0xF3340056, {umax, 0xFFFFFFFF}, {1, 1}, {umax, 0x100000000}, true},
        Case{"VQADD.U64 Q", 0xF3340056, {2, 3}, {4, 5}, {6, 8}, false},
        Case{"VQSUB.S64 Q", 0xF2340256, {smin, 0x100000000}, {1, 1}, {smin, 0xFFFFFFFF}, true},
        Case{"VQSUB.U64 Q", 0xF3340256, {0, 0x100000000}, {1, 1}, {0, 0xFFFFFFFF}, true},
        Case{"VQADD.S64 D", 0xF2340016, {smax, 9}, {1, 9}, {smax, old}, true},
        Case{"VQSUB.U64 D", 0xF3340216, {7, 9}, {3, 9}, {4, old}, false},
    };
    A32Env env;
    for (const Case& test : cases) {
        env.code.insert(env.code.end(), {test.instruction, SVC_A32});
    }
    Dynarmic::A32::UserConfig config{};
    config.callbacks = &env;
    config.arch_version = Dynarmic::A32::ArchVersion::v8;
    config.optimizations = Dynarmic::all_safe_optimizations;
    Dynarmic::A32::Jit jit{config};
    env.jit = &jit;
    jit.SetCpsr(0x10);
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const Case& test = cases[i];
        std::array<std::uint32_t, 64>& registers = jit.ExtRegs();
        const auto set = [&registers](std::size_t d, std::uint64_t value) {
            registers[d * 2] = static_cast<std::uint32_t>(value);
            registers[d * 2 + 1] = static_cast<std::uint32_t>(value >> 32);
        };
        const auto get = [&registers](std::size_t d) {
            return registers[d * 2] | std::uint64_t{registers[d * 2 + 1]} << 32;
        };
        set(0, old);
        set(1, old);
        set(4, test.n[0]);
        set(5, test.n[1]);
        set(6, test.m[0]);
        set(7, test.m[1]);
        jit.SetFpscr(0);
        jit.Regs()[15] = static_cast<std::uint32_t>(i * 8);
        jit.Run();
        Require(get(0) == test.expected[0] && get(1) == test.expected[1], std::string{test.name} + " result");
        Require(((jit.Fpscr() & FPSR_QC) != 0) == test.saturated, std::string{test.name} + " QC flag");
    }
}

}  // namespace

int main() {
    TestSystemRegisters();
    TestSha1A32();
    TestSaturate64A32();
    TestHalfPrecision();
    TestScalarSaturation();
    TestSaturatingMultiplyAccumulate();
    std::puts("dynarmic missing instructions: OK");
}
