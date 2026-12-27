// SPDX-License-Identifier: GPL-2.0-or-later
// SIMD instructions run through the JIT and checked against the Arm ARM:
// - SQRSHL and UQRSHL, the scalar rounding narrowing shifts, and SQDMULL, SQDMLAL and SQDMLSL raised
//   an undefined instruction exception.
// - FRINT* on half-precision vectors goes through a host call on arm64, which put back the old value
//   of the host register of the result over it.
// - A read of CNTVCT_EL0 went to the interpreter.
// - The conversion to fixed point saturated -2147483647.5 towards zero, whose result fits.

#include "cpu_halt_reason.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPToFixed.h"
#include "dynarmic/common/fp/rounding_mode.h"
#include "dynarmic/interface/A64/a64.h"

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {
using namespace Dynarmic;
using namespace Dynarmic::A64;

constexpr std::uint32_t SVC_0 = 0xD4000001;
constexpr std::uint32_t QC = 1U << 27;
constexpr std::uint64_t COUNTER = 0x123456789ABC;

unsigned failures{};
void Check(bool ok, const std::string& label) {
    if (!ok && ++failures <= 40) {
        std::printf("FAIL: %s\n", label.c_str());
    }
}

struct Environment final : UserCallbacks {
    Jit* jit{};
    std::vector<std::uint32_t> code;
    bool refused{};

    std::optional<std::uint32_t> MemoryReadCode(VAddr vaddr) override {
        const std::size_t index = static_cast<std::size_t>(vaddr / 4);
        return index < code.size() ? code[index] : SVC_0;
    }
    std::uint8_t MemoryRead8(VAddr) override { return 0; }
    std::uint16_t MemoryRead16(VAddr) override { return 0; }
    std::uint32_t MemoryRead32(VAddr) override { return 0; }
    std::uint64_t MemoryRead64(VAddr) override { return 0; }
    Vector MemoryRead128(VAddr) override { return {}; }
    void MemoryWrite8(VAddr, std::uint8_t) override {}
    void MemoryWrite16(VAddr, std::uint16_t) override {}
    void MemoryWrite32(VAddr, std::uint32_t) override {}
    void MemoryWrite64(VAddr, std::uint64_t) override {}
    void MemoryWrite128(VAddr, Vector) override {}
    void InterpreterFallback(VAddr, std::size_t) override {
        refused = true;
        jit->HaltExecution(CpuHaltReason::BreakLoop);
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(CpuHaltReason::SupervisorCall); }
    void ExceptionRaised(VAddr, Exception) override {
        refused = true;
        jit->HaltExecution(CpuHaltReason::BreakLoop);
    }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000000; }
    std::uint64_t GetCNTPCT() override { return COUNTER; }
};

struct Cpu {
    Environment env;
    std::unique_ptr<Jit> jit;

    Cpu() {
        UserConfig config{};
        config.callbacks = &env;
        jit = std::make_unique<Jit>(config);
        env.jit = jit.get();
    }

    /// Runs one instruction at an address of its own; false when the JIT refuses it
    std::uint64_t Load(std::uint32_t instruction) {
        const std::uint64_t pc = env.code.size() * 4;
        env.code.push_back(instruction);
        env.code.push_back(SVC_0);
        return pc;
    }
    bool Run(std::uint64_t pc) {
        env.refused = false;
        jit->SetFpsr(0);
        jit->SetPC(pc);
        (void)jit->Run();
        return !env.refused;
    }
};

std::uint64_t Mask(std::size_t bits) {
    return bits == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1;
}
std::int64_t Signed(std::uint64_t value, std::size_t bits) {
    return static_cast<std::int64_t>(value << (64 - bits)) >> (64 - bits);
}
std::int64_t Max(std::size_t bits) {
    return static_cast<std::int64_t>(Mask(bits) >> 1);
}
std::int64_t Min(std::size_t bits) {
    return -Max(bits) - 1;
}

struct Lane {
    std::uint64_t value;
    bool saturated;
};

Lane RoundingShiftLeft(std::uint64_t n, std::uint64_t m, std::size_t bits, bool is_signed) {
    const int shift = static_cast<std::int8_t>(m);
    const int width = static_cast<int>(bits);
    n &= Mask(bits);
    if (shift >= 0) {
        if (n == 0) {
            return {0, false};
        }
        const std::uint64_t limit = !is_signed          ? Mask(bits)
                                    : Signed(n, bits) < 0 ? static_cast<std::uint64_t>(Min(bits))
                                                          : static_cast<std::uint64_t>(Max(bits));
        if (shift >= width) {
            return {limit & Mask(bits), true};
        }
        const std::uint64_t shifted = (n << shift) & Mask(bits);
        const bool fits = is_signed ? (Signed(shifted, bits) >> shift) == Signed(n, bits)
                                    : (shifted >> shift) == n;
        return fits ? Lane{shifted, false} : Lane{limit & Mask(bits), true};
    }
    const int right = -shift;
    if (right > width) {
        return {0, false};
    }
    const std::uint64_t round = (n >> (right - 1)) & 1;
    if (right == width) {
        return {is_signed ? 0 : round, false};
    }
    const std::uint64_t base =
        is_signed ? static_cast<std::uint64_t>(Signed(n, bits) >> right) : n >> right;
    return {(base + round) & Mask(bits), false};
}

/// The 2 * bits wide n shifted right with rounding, then saturated to bits
Lane RoundingNarrow(std::uint64_t n, unsigned shift, std::size_t bits, bool from_signed,
                    bool to_signed) {
    const std::uint64_t round = (n >> (shift - 1)) & 1;
    if (!from_signed) {
        const std::uint64_t value = ((n & Mask(2 * bits)) >> shift) + round;
        return value > Mask(bits) ? Lane{Mask(bits), true} : Lane{value, false};
    }
    const std::int64_t value = (Signed(n, 2 * bits) >> shift) + static_cast<std::int64_t>(round);
    const std::int64_t low = to_signed ? Min(bits) : 0;
    const std::int64_t high = to_signed ? Max(bits) : static_cast<std::int64_t>(Mask(bits));
    const std::int64_t result = value < low ? low : value > high ? high : value;
    return {static_cast<std::uint64_t>(result) & Mask(bits), result != value};
}

enum class Accumulate { None, Add, Sub };

Lane DoublingMultiply(std::uint64_t accumulator, std::uint64_t n, std::uint64_t m, std::size_t bits,
                      Accumulate accumulate) {
    const std::int64_t product = Signed(n, bits) * Signed(m, bits);
    bool saturated = product == Min(bits) * Min(bits);
    const std::int64_t doubled = saturated ? Max(2 * bits) : product * 2;
    if (accumulate == Accumulate::None) {
        return {static_cast<std::uint64_t>(doubled) & Mask(2 * bits), saturated};
    }
    const std::int64_t base = Signed(accumulator, 2 * bits);
    const bool add = accumulate == Accumulate::Add;
    std::int64_t result;
    // Out of range towards the sign of the accumulator
    const bool over = add ? (doubled > 0 && base > Max(2 * bits) - doubled)
                          : (doubled < 0 && base > Max(2 * bits) + doubled);
    const bool under = add ? (doubled < 0 && base < Min(2 * bits) - doubled)
                           : (doubled > 0 && base < Min(2 * bits) + doubled);
    if (over || under) {
        result = over ? Max(2 * bits) : Min(2 * bits);
        saturated = true;
    } else {
        result = add ? base + doubled : base - doubled;
    }
    return {static_cast<std::uint64_t>(result) & Mask(2 * bits), saturated};
}

std::uint64_t GetLane(const Vector& v, std::size_t bits, std::size_t index) {
    const std::size_t bit = bits * index;
    return (v[bit / 64] >> (bit % 64)) & Mask(bits);
}
void SetLane(Vector& v, std::size_t bits, std::size_t index, std::uint64_t value) {
    const std::size_t bit = bits * index;
    v[bit / 64] &= ~(Mask(bits) << (bit % 64));
    v[bit / 64] |= (value & Mask(bits)) << (bit % 64);
}

constexpr std::array<Vector, 9> operands{{
    {0, 0},
    {0x0001020304050607, 0x08090A0B0C0D0E0F},
    {0x8000000080008080, 0x7FFFFFFF7FFF7F7F},
    {0xFFFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF},
    {0x8000000000000000, 0x7FFFFFFFFFFFFFFF},
    {0x0123456789ABCDEF, 0xFEDCBA9876543210},
    {0x8000800080008000, 0x8000000080000000},
    {0x00000000000000FF, 0xC0C0C0C040404040},
    {0x5555AAAA33331818, 0xF0F0F0F01F8E7D6C},
}};
constexpr std::uint32_t VD = 2, VN = 0, VM = 1;
constexpr Vector accumulator_a{0x7FFFFFF07FFFFFF0, 0x8000001080000010};
constexpr Vector accumulator_b{0x8000000000000001, 0x1122334455667788};

void Expect(Cpu& cpu, std::uint64_t pc, const std::string& name, const Vector& expected,
            bool saturated) {
    if (!cpu.Run(pc)) {
        Check(false, name + ": refused");
        return;
    }
    const Vector result = cpu.jit->GetVector(VD);
    Check(result == expected, name + ": result");
    Check(((cpu.jit->GetFpsr() & QC) != 0) == saturated, name + ": QC");
}

void ShiftLeft(Cpu& cpu) {
    // Shifts in the low byte of each lane, past the width of the lane on both sides
    std::vector<Vector> shifts;
    for (const int s : {0, 1, 3, 7, 8, 15, 31, 33, 64, 127, -1, -4, -7, -8, -9, -16, -17, -32, -33,
                        -63, -64, -65, -128}) {
        const std::uint64_t byte = static_cast<std::uint8_t>(s);
        const std::uint64_t all = byte * 0x0101010101010101;
        shifts.push_back({all, all});
        shifts.push_back({byte | 0x7F00, byte | 0x1200000000});
    }
    for (const bool is_signed : {true, false}) {
        for (std::uint32_t size = 0; size < 4; ++size) {
            const std::size_t bits = std::size_t{8} << size;
            for (const int form : {0, 1, 2}) { // scalar, 64-bit vector, 128-bit vector
                if (size == 3 && form == 1) {
                    continue;
                }
                const std::uint32_t base = form == 0 ? 0x5E205C00 : 0x0E205C00;
                const std::uint64_t pc =
                    cpu.Load(base | (form == 2 ? 1U << 30 : 0) | (is_signed ? 0 : 1U << 29) |
                             size << 22 | VM << 16 | VN << 5 | VD);
                const std::size_t lanes = form == 0 ? 1 : (form == 1 ? 64 : 128) / bits;
                for (const Vector& n : operands) {
                    for (const Vector& m : shifts) {
                        Vector expected{};
                        bool saturated = false;
                        for (std::size_t i = 0; i < lanes; ++i) {
                            const Lane lane = RoundingShiftLeft(GetLane(n, bits, i),
                                                                GetLane(m, bits, i), bits,
                                                                is_signed);
                            SetLane(expected, bits, i, lane.value);
                            saturated |= lane.saturated;
                        }
                        cpu.jit->SetVector(VN, n);
                        cpu.jit->SetVector(VM, m);
                        cpu.jit->SetVector(VD, accumulator_b);
                        Expect(cpu, pc,
                               std::string{is_signed ? "SQRSHL " : "UQRSHL "} +
                                   std::to_string(bits) + " form " + std::to_string(form),
                               expected, saturated);
                    }
                }
            }
        }
    }
}

void NarrowScalar(Cpu& cpu) {
    struct Form {
        const char* name;
        std::uint32_t base;
        bool from_signed, to_signed;
    };
    for (const Form& form : {Form{"SQRSHRN", 0x5F009C00, true, true},
                             Form{"SQRSHRUN", 0x7F008C00, true, false},
                             Form{"UQRSHRN", 0x7F009C00, false, false}}) {
        for (const std::size_t bits : {8, 16, 32}) {
            for (unsigned shift = 1; shift <= bits; ++shift) {
                const std::uint32_t imm = static_cast<std::uint32_t>(2 * bits - shift);
                const std::uint64_t pc = cpu.Load(form.base | imm << 16 | VN << 5 | VD);
                for (const Vector& n : operands) {
                    const Lane lane = RoundingNarrow(GetLane(n, 2 * bits, 0), shift, bits,
                                                     form.from_signed, form.to_signed);
                    cpu.jit->SetVector(VN, n);
                    cpu.jit->SetVector(VD, accumulator_b);
                    Expect(cpu, pc,
                           std::string{form.name} + " " + std::to_string(bits) + " by " +
                               std::to_string(shift),
                           {lane.value, 0}, lane.saturated);
                }
            }
        }
    }
}

void MultiplyLong(Cpu& cpu) {
    struct Form {
        const char* name;
        std::uint32_t opcode;
        Accumulate accumulate;
    };
    for (const Form& form : {Form{"SQDMLAL", 0x9000, Accumulate::Add},
                             Form{"SQDMLSL", 0xB000, Accumulate::Sub},
                             Form{"SQDMULL", 0xD000, Accumulate::None}}) {
        for (const std::uint32_t size : {1U, 2U}) {
            const std::size_t bits = std::size_t{8} << size;
            for (const int kind : {0, 1, 2}) { // scalar, low half, high half
                const std::uint64_t pc =
                    cpu.Load((kind == 0 ? 0x5E200000 : 0x0E200000) | (kind == 2 ? 1U << 30 : 0) |
                             form.opcode | size << 22 | VM << 16 | VN << 5 | VD);
                const std::size_t lanes = kind == 0 ? 1 : 64 / bits;
                const std::size_t first = kind == 2 ? 64 / bits : 0;
                for (const Vector& n : operands) {
                    for (const Vector& m : operands) {
                        for (const Vector& d : {accumulator_a, accumulator_b}) {
                            Vector expected{};
                            bool saturated = false;
                            for (std::size_t i = 0; i < lanes; ++i) {
                                const Lane lane = DoublingMultiply(
                                    GetLane(d, 2 * bits, i), GetLane(n, bits, first + i),
                                    GetLane(m, bits, first + i), bits, form.accumulate);
                                SetLane(expected, 2 * bits, i, lane.value);
                                saturated |= lane.saturated;
                            }
                            cpu.jit->SetVector(VN, n);
                            cpu.jit->SetVector(VM, m);
                            cpu.jit->SetVector(VD, d);
                            Expect(cpu, pc,
                                   std::string{form.name} + " " + std::to_string(bits) + " kind " +
                                       std::to_string(kind),
                                   expected, saturated);
                        }
                    }
                }
            }
        }
    }
}

void RoundHalves(Cpu& cpu) {
    // 1.5, 2.5, -0.75 and 3.25 in half precision, in both halves
    const Vector input{0x4280BA0041003E00, 0x4280BA0041003E00};
    struct Form {
        const char* name;
        std::uint32_t base;
        std::uint64_t expected;
    };
    for (const Form& form : {Form{"FRINTN", 0x0E798800, 0x4200BC0040004000},
                             Form{"FRINTM", 0x0E799800, 0x4200BC0040003C00},
                             Form{"FRINTP", 0x0EF98800, 0x4400800042004000},
                             Form{"FRINTZ", 0x0EF99800, 0x4200800040003C00}}) {
        for (const bool q : {false, true}) {
            // Every register, so that each host register is the result once
            for (std::uint32_t d = 0; d < 32; ++d) {
                const std::uint32_t n = (d + 5) % 32;
                const std::uint64_t pc = cpu.Load(form.base | (q ? 1U << 30 : 0) | n << 5 | d);
                cpu.jit->SetVector(d, accumulator_b);
                cpu.jit->SetVector(n, input);
                const bool ran = cpu.Run(pc);
                Check(ran && cpu.jit->GetVector(d) == Vector{form.expected, q ? form.expected : 0},
                      std::string{form.name} + (q ? " 8H" : " 4H") + " to V" + std::to_string(d));
            }
        }
    }
}

void Counters(Cpu& cpu) {
    for (const auto& [name, word] : {std::pair{"CNTPCT_EL0", 0xD53BE020U},
                                     std::pair{"CNTVCT_EL0", 0xD53BE040U}}) {
        cpu.jit->SetRegister(3, 0);
        const bool ran = cpu.Run(cpu.Load(word | 3));
        Check(ran && cpu.jit->GetRegister(3) == COUNTER, std::string{"MRS "} + name);
    }
}

void FixedPoint() {
    using FP::RoundingMode;
    const auto convert = [](double value, std::size_t bits, RoundingMode rounding) {
        FP::FPSR fpsr;
        const std::uint64_t result =
            FP::FPToFixed<std::uint64_t>(bits, std::bit_cast<std::uint64_t>(value), 0, false,
                                         FP::FPCR{}, rounding, fpsr);
        return std::pair{result, fpsr.IOC()};
    };
    struct Case {
        double value;
        RoundingMode rounding;
        std::uint64_t expected;
        bool invalid;
    };
    for (const Case& c : {
             Case{-2147483647.5, RoundingMode::TowardsZero, 0x80000001, false},
             Case{-2147483647.5, RoundingMode::TowardsPlusInfinity, 0x80000001, false},
             Case{-2147483647.5, RoundingMode::TowardsMinusInfinity, 0x80000000, false},
             Case{-2147483648.5, RoundingMode::TowardsZero, 0x80000000, false},
             Case{-2147483648.5, RoundingMode::TowardsMinusInfinity, 0x80000000, true},
             Case{-2147483649.0, RoundingMode::TowardsZero, 0x80000000, true},
             Case{2147483647.5, RoundingMode::TowardsZero, 0x7FFFFFFF, false},
             Case{2147483647.5, RoundingMode::TowardsPlusInfinity, 0x7FFFFFFF, true},
         }) {
        const auto [result, invalid] = convert(c.value, 32, c.rounding);
        Check(result == c.expected && invalid == c.invalid,
              "FPToFixed of " + std::to_string(c.value) + " in mode " +
                  std::to_string(static_cast<int>(c.rounding)));
    }
}
} // Anonymous namespace

int main() {
    Cpu cpu;
    ShiftLeft(cpu);
    NarrowScalar(cpu);
    MultiplyLong(cpu);
    RoundHalves(cpu);
    Counters(cpu);
    FixedPoint();
    if (failures != 0) {
        std::printf("%u checks failed\n", failures);
        return 1;
    }
    std::puts("ok");
    return 0;
}
