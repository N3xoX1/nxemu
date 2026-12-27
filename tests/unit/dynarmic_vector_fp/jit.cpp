// SPDX-License-Identifier: GPL-2.0-or-later
// Vector FADD, FSUB, FMUL, FDIV, FMAX, FMIN, FMAXNM, FMINNM and compares of the A64 JIT against the
// rules of the Arm ARM: which NaN comes out, signed zeros, denormals under FPCR.FZ and the invalid
// flag. On x64 with the extensions of the host, and with SSE2 only.

#include "dynarmic/interface/A64/a64.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <type_traits>
#include <vector>

namespace {
using namespace Dynarmic;
using namespace Dynarmic::A64;

constexpr std::uint32_t SVC_0 = 0xD4000001;
constexpr std::uint32_t FPCR_FZ = 1U << 24;
constexpr std::uint32_t FPCR_DN = 1U << 25;
constexpr std::uint32_t FPSR_IOC = 1;
constexpr std::uint32_t SSE2_ONLY = 524288;  // UserConfig::test_variant

enum class Op { Add, Sub, Mul, Div, Max, Min, MaxNumber, MinNumber, Equal, GreaterEqual, Greater };
struct Encoding {
    Op op;
    const char* name;
    std::uint32_t code;  // 4S
};
constexpr std::array<Encoding, 11> OPS{{
    {Op::Add, "fadd", 0x4E20D400},
    {Op::Sub, "fsub", 0x4EA0D400},
    {Op::Mul, "fmul", 0x6E20DC00},
    {Op::Div, "fdiv", 0x6E20FC00},
    {Op::Max, "fmax", 0x4E20F400},
    {Op::Min, "fmin", 0x4EA0F400},
    {Op::MaxNumber, "fmaxnm", 0x4E20C400},
    {Op::MinNumber, "fminnm", 0x4EA0C400},
    {Op::Equal, "fcmeq", 0x4E20E400},
    {Op::GreaterEqual, "fcmge", 0x6E20E400},
    {Op::Greater, "fcmgt", 0x6EA0E400},
}};
constexpr std::uint32_t DOUBLES = 1U << 22;
constexpr std::uint32_t FULL_VECTOR = 1U << 30;

constexpr std::uint32_t Encode(std::uint32_t code, std::uint32_t d, std::uint32_t n, std::uint32_t m) {
    return code | m << 16 | n << 5 | d;
}

struct Environment final : UserCallbacks {
    Jit* jit{};
    std::vector<std::uint32_t> code;

    std::optional<std::uint32_t> MemoryReadCode(VAddr address) override {
        return address / 4 < code.size() ? code[address / 4] : SVC_0;
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(CpuHaltReason::SupervisorCall); }
    void InterpreterFallback(VAddr, std::size_t) override { std::abort(); }
    void ExceptionRaised(VAddr, Exception) override { std::abort(); }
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

template <typename Bits>
struct Lane {
    using Float = std::conditional_t<sizeof(Bits) == 4, float, double>;
    static constexpr int MANTISSA = sizeof(Bits) == 4 ? 23 : 52;
    static constexpr Bits SIGN = Bits{1} << (sizeof(Bits) * 8 - 1);
    static constexpr Bits QUIET = Bits{1} << (MANTISSA - 1);
    static constexpr Bits FRACTION = (Bits{1} << MANTISSA) - 1;
    static constexpr Bits INFINITY_BITS = ~SIGN & ~FRACTION;
    static constexpr Bits DEFAULT_NAN = INFINITY_BITS | QUIET;

    static bool IsNaN(Bits v) { return (v & ~SIGN) > INFINITY_BITS; }
    static bool IsSignaling(Bits v) { return IsNaN(v) && (v & QUIET) == 0; }
    static Bits Flush(Bits v) { return (v & INFINITY_BITS) == 0 ? v & SIGN : v; }

    /// The result of one lane. Sets `invalid` as the FPSR.IOC of the operation.
    static Bits Compute(Op op, Bits a, Bits b, std::uint32_t fpcr, bool& invalid) {
        const bool is_compare = op == Op::Equal || op == Op::GreaterEqual || op == Op::Greater;
        const bool is_number = op == Op::MaxNumber || op == Op::MinNumber;
        if (is_number && IsNaN(a) != IsNaN(b) && !IsSignaling(a) && !IsSignaling(b)) {
            // A number goes before a quiet NaN
            const Bits number = IsNaN(a) ? b : a;
            return (fpcr & FPCR_FZ) != 0 ? Flush(number) : number;
        }
        if (IsNaN(a) || IsNaN(b)) {
            invalid |= IsSignaling(a) || IsSignaling(b) || op == Op::GreaterEqual || op == Op::Greater;
            if (is_compare) {
                return 0;
            }
            if ((fpcr & FPCR_DN) != 0) {
                return DEFAULT_NAN;
            }
            const Bits chosen = IsSignaling(a) ? a : IsSignaling(b) ? b : IsNaN(a) ? a : b;
            return chosen | QUIET;
        }
        const bool flush = (fpcr & FPCR_FZ) != 0;
        if (flush) {
            a = Flush(a);
            b = Flush(b);
        }
        const volatile Float x = std::bit_cast<Float>(a);
        const volatile Float y = std::bit_cast<Float>(b);
        const auto mask = [](bool value) { return value ? ~Bits{0} : Bits{0}; };
        Float result{};
        switch (op) {
        case Op::Equal: return mask(x == y);
        case Op::GreaterEqual: return mask(x >= y);
        case Op::Greater: return mask(x > y);
        case Op::Max:
        case Op::MaxNumber: return x == y ? a & b : x > y ? a : b;
        case Op::Min:
        case Op::MinNumber: return x == y ? a | b : x < y ? a : b;
        case Op::Add: result = x + y; break;
        case Op::Sub: result = x - y; break;
        case Op::Mul: result = x * y; break;
        case Op::Div: result = x / y; break;
        }
        const Bits bits = std::bit_cast<Bits>(result);
        if (IsNaN(bits)) {
            invalid = true;
            return DEFAULT_NAN;
        }
        return flush ? Flush(bits) : bits;
    }

    static std::vector<Bits> Values() {
        std::vector<Bits> values;
        const Bits one = std::bit_cast<Bits>(Float{1});
        for (const Bits v : {Bits{0}, Bits{1}, FRACTION, static_cast<Bits>(FRACTION + 1), one,
                             static_cast<Bits>(one + 12345), std::bit_cast<Bits>(Float{-2.5f} * -1),
                             static_cast<Bits>(INFINITY_BITS - 1), INFINITY_BITS,
                             static_cast<Bits>(INFINITY_BITS + 1), static_cast<Bits>(INFINITY_BITS + 0x1234),
                             DEFAULT_NAN, static_cast<Bits>(DEFAULT_NAN + 0x4321)}) {
            values.push_back(v);
            values.push_back(v | SIGN);
        }
        return values;
    }
};

template <typename Bits>
Vector Pack(const std::array<Bits, 16 / sizeof(Bits)>& lanes) {
    return std::bit_cast<Vector>(lanes);
}

template <typename Bits>
int Test(const Encoding& encoding, std::uint32_t fpcr, OptimizationFlag optimizations, std::uint32_t variant) {
    constexpr std::size_t LANES = 16 / sizeof(Bits);
    constexpr bool SINGLES = sizeof(Bits) == 4;
    const std::uint32_t op = encoding.code | (SINGLES ? 0 : DOUBLES);

    Environment env;
    env.code = {Encode(op, 0, 1, 2),    // its own destination
                Encode(op, 4, 4, 5),    // over the first operand
                Encode(op, 7, 6, 7)};   // over the second
    if constexpr (SINGLES) {
        env.code.push_back(Encode(op & ~FULL_VECTOR, 3, 1, 2));
    }
    env.code.push_back(SVC_0);
    UserConfig config{};
    config.callbacks = &env;
    config.optimizations = optimizations;
    config.test_variant = variant;
    config.code_cache_size = 64 * 1024 * 1024;
    Jit jit{config};
    env.jit = &jit;

    const std::vector<Bits> values = Lane<Bits>::Values();
    int failures = 0;
    // Neighbouring lanes get other pairs, so NaNs and numbers share a vector. With `alone` the
    // other lanes are 1 and 1, and the flags are those of one pair.
    for (const bool alone : {false, true}) {
        for (std::size_t i = 0; i < values.size() * values.size(); ++i) {
            std::array<Bits, LANES> a, b, expected;
            bool invalid = false;
            for (std::size_t lane = 0; lane < LANES; ++lane) {
                const std::size_t pair = (i + lane * 41) % (values.size() * values.size());
                const Bits one = std::bit_cast<Bits>(typename Lane<Bits>::Float{1});
                const bool used = !alone || lane == i % LANES;
                a[lane] = used ? values[pair / values.size()] : one;
                b[lane] = used ? values[pair % values.size()] : one;
                expected[lane] = Lane<Bits>::Compute(encoding.op, a[lane], b[lane], fpcr, invalid);
            }
            std::array<Bits, LANES> lower = expected;
            for (std::size_t lane = LANES / 2; lane < LANES; ++lane) {
                lower[lane] = 0;
            }
            for (std::size_t reg = 0; reg < 32; ++reg) {
                jit.SetVector(reg, {0x1111111111111111 * (reg % 15 + 1), 0x0123456789ABCDEF + reg});
            }
            for (const std::size_t reg : {1, 4, 6}) {
                jit.SetVector(reg, Pack<Bits>(a));
            }
            for (const std::size_t reg : {2, 5, 7}) {
                jit.SetVector(reg, Pack<Bits>(b));
            }
            jit.SetFpcr(fpcr);
            jit.SetFpsr(0);
            jit.SetPC(0);
            jit.Run();
            jit.ClearHalt(CpuHaltReason::SupervisorCall);

            bool ok = jit.GetVector(0) == Pack<Bits>(expected) && jit.GetVector(4) == Pack<Bits>(expected) &&
                      jit.GetVector(7) == Pack<Bits>(expected) && jit.GetVector(1) == Pack<Bits>(a) &&
                      jit.GetVector(2) == Pack<Bits>(b) && ((jit.GetFpsr() & FPSR_IOC) != 0) == invalid;
            if constexpr (SINGLES) {
                ok = ok && jit.GetVector(3) == Pack<Bits>(lower);
            }
            for (std::size_t reg = 8; reg < 32; ++reg) {
                ok = ok && jit.GetVector(reg) == Vector{0x1111111111111111 * (reg % 15 + 1), 0x0123456789ABCDEF + reg};
            }
            if (!ok && ++failures <= 3) {
                const Vector got = jit.GetVector(0), want = Pack<Bits>(expected), in_a = Pack<Bits>(a), in_b = Pack<Bits>(b);
                std::fprintf(stderr, "FAIL: %s %s%s fpcr %08x: %016llx%016llx, %016llx%016llx gives %016llx%016llx, not %016llx%016llx, IOC %u, not %u\n",
                             encoding.name, SINGLES ? "4s" : "2d", variant == SSE2_ONLY ? " sse2" : "", fpcr, static_cast<unsigned long long>(in_a[1]), static_cast<unsigned long long>(in_a[0]),
                             static_cast<unsigned long long>(in_b[1]), static_cast<unsigned long long>(in_b[0]), static_cast<unsigned long long>(got[1]),
                             static_cast<unsigned long long>(got[0]), static_cast<unsigned long long>(want[1]), static_cast<unsigned long long>(want[0]),
                             jit.GetFpsr() & FPSR_IOC, invalid ? 1U : 0U);
            }
        }
    }
    return failures;
}
} // namespace

int main() {
    int failures = 0;
    // The ARM64 backend has no SSE2 variant: there the second one is the first again
    for (const std::uint32_t variant : {0U, SSE2_ONLY}) {
        for (const OptimizationFlag optimizations : {all_safe_optimizations, no_optimizations}) {
            for (const Encoding& encoding : OPS) {
                for (const std::uint32_t fpcr : {0U, FPCR_FZ, FPCR_DN, FPCR_FZ | FPCR_DN}) {
                    failures += Test<std::uint32_t>(encoding, fpcr, optimizations, variant);
                    failures += Test<std::uint64_t>(encoding, fpcr, optimizations, variant);
                }
            }
        }
    }
    if (failures != 0) {
        std::fprintf(stderr, "%d vector operations are wrong\n", failures);
        return 1;
    }
    std::puts("dynarmic vector floating-point tests passed");
    return 0;
}
