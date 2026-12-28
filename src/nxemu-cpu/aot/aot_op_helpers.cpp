// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Portable version of the IR operations the x64 backend has no inline code for. They are rare in
// games; having them all means a function never goes back to Dynarmic for one instruction. The
// results and the FPSR flags are the ones of the Dynarmic backends.

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <thread>
#include <type_traits>

#include "aot_compiler.h"
#include "aot_fault_site.h"
#include "aot_float_trap.h"
#include "aot_fp_helpers.h"
#include "dynarmic/common/crypto/sm4.h"
#include "dynarmic/common/fp/info.h"
#include "dynarmic/common/fp/op.h"
#include "dynarmic/common/fp/process_nan.h"
#include "dynarmic/common/fp/unpacked.h"
#include "dynarmic/common/math_util.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/type.h"

namespace NxCpu::Aot::FpHelper {
namespace {

using Op = Dynarmic::IR::Opcode;
using namespace Dynarmic;

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s8 = std::int8_t;
using s16 = std::int16_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

// Cached code holds opcode numbers: raise the code generation version when this changes
static_assert(Dynarmic::IR::OpcodeCount == 737);

template<typename T>
struct Wider;
template<> struct Wider<s8> { using type = s16; };
template<> struct Wider<s16> { using type = s32; };
template<> struct Wider<s32> { using type = s64; };
template<> struct Wider<u8> { using type = u16; };
template<> struct Wider<u16> { using type = u32; };
template<> struct Wider<u32> { using type = u64; };

template<typename T>
constexpr int kBits = static_cast<int>(sizeof(T) * 8);
template<typename T>
constexpr T kMinOf = std::numeric_limits<T>::min();
template<typename T>
constexpr T kMaxOf = std::numeric_limits<T>::max();
template<typename T>
using Un = std::make_unsigned_t<T>;

template<typename T>
T ShiftBySigned(T a, T b) {
    const int shift = static_cast<s8>(b);
    if (shift >= 0) return shift >= kBits<T> ? T{0} : static_cast<T>(static_cast<Un<T>>(a) << shift);
    if constexpr (std::is_signed_v<T>) return static_cast<T>(a >> std::min(-shift, kBits<T> - 1));
    return -shift >= kBits<T> ? T{0} : static_cast<T>(a >> -shift);
}

template<typename T>
T RoundingShift(T a, T b) {
    const int shift = static_cast<s8>(b);
    if (shift >= 0) return ShiftBySigned(a, b);
    const int right = -shift;
    if (right > kBits<T> || (std::is_signed_v<T> && right == kBits<T>)) return 0;
    const T round = static_cast<T>((static_cast<Un<T>>(a) >> (right - 1)) & 1);
    return right == kBits<T> ? round : static_cast<T>((a >> right) + round);
}

template<typename T>
T Average(T a, T b, bool round) {
    return static_cast<T>((static_cast<s64>(a) + static_cast<s64>(b) + (round ? 1 : 0)) >> 1);
}

u16 CarrylessMultiply8(u8 a, u8 b) {
    u16 r = 0;
    for (int bit = 0; bit < 8; ++bit) {
        if ((b >> bit) & 1) r ^= static_cast<u16>(a << bit);
    }
    return r;
}

template<typename F>
std::conditional_t<sizeof(F) == 4, u32, u64> Bits(F v) {
    return std::bit_cast<std::conditional_t<sizeof(F) == 4, u32, u64>>(v);
}

double ScaleBy(int fbits) {
    return std::bit_cast<double>(static_cast<u64>(1023 - fbits) << 52);
}

// Host code: an invalid operation there must not reach the handler of compiled code, which would return with
// the exception masked. Only around host float arithmetic: each change of the mask costs 50 cycles or more.
class InvalidMasked {
public:
#if defined(_M_X64) || defined(__x86_64__)
    InvalidMasked() : m_control(_mm_getcsr() & ~Fault::kMxcsrFlags) {
        if (!(m_control & Fault::kMxcsrInvalidMask)) _mm_setcsr(_mm_getcsr() | Fault::kMxcsrInvalidMask);
    }
    ~InvalidMasked() {
        if (!(m_control & Fault::kMxcsrInvalidMask)) _mm_setcsr(m_control | (_mm_getcsr() & Fault::kMxcsrFlags));
    }

private:
    std::uint32_t m_control;
#else
    InvalidMasked() {}
#endif
};

struct Frame {
    u8* p;
    u32 opcode;
    u32 table_regs;
    FP::FPCR fpcr;
    FP::FPSR fpsr{};
    bool qc = false;

    // Operands 0 to 2 start 16 bytes apart, the result follows them
    template<typename T>
    T In(int operand, int lane = 0) const {
        T v;
        std::memcpy(&v, p + 16 * operand + static_cast<int>(sizeof(T)) * lane, sizeof(T));
        return v;
    }
    template<typename T>
    void Out(int lane, T v) {
        std::memcpy(p + 48 + static_cast<int>(sizeof(T)) * lane, &v, sizeof(T));
    }
    int Imm(int operand) const { return In<u8>(operand); }
    bool Scalar() const { return Dynarmic::IR::GetTypeOf(static_cast<Op>(opcode)) != Dynarmic::IR::Type::U128; }

    template<typename T>
    int Lanes() const {
        return Scalar() ? 1 : 16 / static_cast<int>(sizeof(T));
    }
    template<typename T, typename F>
    void Map(F f) {
        for (int i = 0; i < Lanes<T>(); ++i) Out<T>(i, static_cast<T>(f(In<T>(0, i), In<T>(1, i))));
    }
    template<typename T, typename F>
    void Map3(F f) {
        for (int i = 0; i < Lanes<T>(); ++i) Out<T>(i, static_cast<T>(f(In<T>(0, i), In<T>(1, i), In<T>(2, i))));
    }
    // One result per pair of neighbours: those of the first operand, then those of the second
    template<typename T, typename F>
    void Pairs(bool lower, F f) {
        const int half = 8 / static_cast<int>(sizeof(T)) / (lower ? 2 : 1);
        for (int operand = 0; operand < 2; ++operand) {
            for (int i = 0; i < half; ++i) {
                Out<T>(half * operand + i, static_cast<T>(f(In<T>(operand, 2 * i), In<T>(operand, 2 * i + 1))));
            }
        }
    }
    template<typename T, typename F>
    void Widen(F f) {
        using W = typename Wider<T>::type;
        for (int i = 0; i < 8 / static_cast<int>(sizeof(T)); ++i) {
            Out<W>(i, static_cast<W>(f(static_cast<W>(In<T>(0, i)), static_cast<W>(In<T>(1, i)))));
        }
    }
    template<typename T, typename F>
    void WidenPairs(F f) {
        using W = typename Wider<T>::type;
        for (int i = 0; i < 8 / static_cast<int>(sizeof(T)); ++i) {
            Out<W>(i, static_cast<W>(f(static_cast<W>(In<T>(0, 2 * i)), static_cast<W>(In<T>(0, 2 * i + 1)))));
        }
    }
    template<typename From, typename To, typename F>
    void Narrow(F f) {
        for (int i = 0; i < 16 / static_cast<int>(sizeof(From)); ++i) Out<To>(i, static_cast<To>(f(In<From>(0, i))));
    }
    template<typename T>
    void Reverse(int group_bytes) {
        const int group = group_bytes / static_cast<int>(sizeof(T));
        for (int i = 0; i < 16 / static_cast<int>(sizeof(T)); ++i) Out<T>(i, In<T>(0, i ^ (group - 1)));
    }
    template<typename T>
    void Deinterleave(bool odd, bool lower) {
        Pairs<T>(lower, [odd](T even_lane, T odd_lane) { return odd ? odd_lane : even_lane; });
    }
    template<typename T>
    void Transpose() {
        const int part = Imm(2) & 1;
        for (int i = 0; i < 16 / static_cast<int>(sizeof(T)); ++i) Out<T>(i, In<T>(i & 1, (i & ~1) + part));
    }
    template<typename T>
    T Sum() const {
        T sum = 0;
        for (int i = 0; i < 16 / static_cast<int>(sizeof(T)); ++i) sum = static_cast<T>(sum + In<T>(0, i));
        return sum;
    }

    template<typename T>
    T Saturate(bool overflow, T limit, T value) {
        qc |= overflow;
        return overflow ? limit : value;
    }
    template<typename T>
    T Clamp(T a, T low, T high) {
        const T r = std::clamp(a, low, high);
        qc |= r != a;
        return r;
    }
    template<typename T>
    T SumClamped(s64 a, s64 b) {
        return static_cast<T>(Clamp<s64>(a + b, static_cast<s64>(kMinOf<T>), static_cast<s64>(kMaxOf<T>)));
    }
    template<typename T>
    T Add(T a, T b) {
        const T sum = static_cast<T>(static_cast<Un<T>>(a) + static_cast<Un<T>>(b));
        if constexpr (std::is_signed_v<T>) {
            return Saturate<T>(((a ^ sum) & (b ^ sum)) < 0, a < 0 ? kMinOf<T> : kMaxOf<T>, sum);
        } else {
            return Saturate<T>(sum < a, kMaxOf<T>, sum);
        }
    }
    template<typename T>
    T Sub(T a, T b) {
        const T diff = static_cast<T>(static_cast<Un<T>>(a) - static_cast<Un<T>>(b));
        if constexpr (std::is_signed_v<T>) {
            return Saturate<T>(((a ^ b) & (a ^ diff)) < 0, a < 0 ? kMinOf<T> : kMaxOf<T>, diff);
        } else {
            return Saturate<T>(a < b, T{0}, diff);
        }
    }
    // High half of 2 * a * b
    template<typename T>
    T DoublingHigh(T a, T b, bool round) {
        const s64 product = static_cast<s64>(a) * b;
        const s64 bias = round ? s64{1} << (kBits<T> - 2) : 0;
        return Saturate<T>(a == kMinOf<T> && b == kMinOf<T>, kMaxOf<T>,
                           static_cast<T>((product + bias) >> (kBits<T> - 1)));
    }
    template<typename T>
    T SaturatingShift(T a, T b) {
        const int shift = static_cast<s8>(b);
        if (a == 0) return 0;
        if (shift < 0) return ShiftBySigned(a, b);
        const T limit = a < 0 ? kMinOf<T> : kMaxOf<T>;
        if (shift >= kBits<T>) return Saturate<T>(true, limit, limit);
        const T shifted = static_cast<T>(static_cast<Un<T>>(a) << shift);
        return Saturate<T>(static_cast<T>(shifted >> shift) != a, limit, shifted);
    }
    template<typename T>
    Un<T> SaturatingShiftToUnsigned(T a) {
        if (a < 0) return Saturate<Un<T>>(true, 0, 0);
        return SaturatingShift<Un<T>>(static_cast<Un<T>>(a), static_cast<Un<T>>(Imm(1)));
    }

    // ARM NaN result of a two operand operation (quiets, default NaN, IOC), none without NaN
    template<typename T>
    std::optional<T> NaNs(T a, T b) {
        const auto [type_a, sign_a, value_a] = FP::FPUnpack<T>(a, fpcr, fpsr);
        const auto [type_b, sign_b, value_b] = FP::FPUnpack<T>(b, fpcr, fpsr);
        return FP::FPProcessNaNs(type_a, type_b, a, b, fpcr, fpsr);
    }
    // A product where zero times infinity is 2
    template<typename T>
    T MulX(T a, T b) {
        if (const std::optional<T> nan = NaNs(a, b)) return *nan;
        const T mag_a = a & static_cast<T>(~Fmt<T>::sign), mag_b = b & static_cast<T>(~Fmt<T>::sign);
        const T min_normal = Fmt<T>::frac + 1;
        const bool zero_a = mag_a == 0 || (fpcr.FZ() && mag_a < min_normal);
        const bool zero_b = mag_b == 0 || (fpcr.FZ() && mag_b < min_normal);
        if ((zero_a && mag_b == Fmt<T>::exp) || (zero_b && mag_a == Fmt<T>::exp)) {
            return ((a ^ b) & Fmt<T>::sign) | FP::FPValue<T, false, 0, 2>();
        }
        return Bits(Fmt<T>::F(a) * Fmt<T>::F(b));
    }
    // A double holds 16 bits and the scale exactly
    template<typename Int>
    double FromFixed16() const {
        return static_cast<double>(In<Int>(0)) * ScaleBy(Imm(1));
    }
    void FromFixed64(bool is_signed) {
        Map<u64>([&](u64 a, u64) {
            const double v = is_signed || static_cast<s64>(a) >= 0
                                 ? static_cast<double>(static_cast<s64>(a))
                                 : 2.0 * static_cast<double>(static_cast<s64>((a >> 1) | (a & 1)));  // keeps the rounding bit
            return Bits(v * ScaleBy(Imm(1)));
        });
    }
    template<typename T>
    u64 ToFixed(T a, int bits, bool is_unsigned) {
        const u64 r = FP::FPToFixed<T>(static_cast<size_t>(bits), a, static_cast<size_t>(Imm(1)), is_unsigned, fpcr,
                                       static_cast<FP::RoundingMode>(Imm(2)), fpsr);
        return bits == 64 ? r : r & ((u64{1} << bits) - 1);
    }

    bool Run();
    bool RunFp();
};

#define EACH3(name, T8, T16, T32, expr)                                                                       \
    case Op::name##8: Map<T8>([&](T8 a, [[maybe_unused]] T8 b) { using T = T8; return expr; }); break;        \
    case Op::name##16: Map<T16>([&](T16 a, [[maybe_unused]] T16 b) { using T = T16; return expr; }); break;   \
    case Op::name##32: Map<T32>([&](T32 a, [[maybe_unused]] T32 b) { using T = T32; return expr; }); break
#define EACH4(name, T8, T16, T32, T64, expr)                                                                  \
    EACH3(name, T8, T16, T32, expr);                                                                          \
    case Op::name##64: Map<T64>([&](T64 a, [[maybe_unused]] T64 b) { using T = T64; return expr; }); break

bool Frame::Run() {
    switch (static_cast<Op>(opcode)) {
    EACH4(SignedSaturatedAdd, s8, s16, s32, s64, Add<T>(a, b));
    EACH4(SignedSaturatedSub, s8, s16, s32, s64, Sub<T>(a, b));
    EACH4(UnsignedSaturatedAdd, u8, u16, u32, u64, Add<T>(a, b));
    EACH4(UnsignedSaturatedSub, u8, u16, u32, u64, Sub<T>(a, b));
    EACH4(VectorSignedSaturatedAdd, s8, s16, s32, s64, Add<T>(a, b));
    EACH4(VectorSignedSaturatedSub, s8, s16, s32, s64, Sub<T>(a, b));
    EACH4(VectorUnsignedSaturatedAdd, u8, u16, u32, u64, Add<T>(a, b));
    EACH4(VectorUnsignedSaturatedSub, u8, u16, u32, u64, Sub<T>(a, b));
    case Op::SignedSaturatedDoublingMultiplyReturnHigh16:
    case Op::VectorSignedSaturatedDoublingMultiplyHigh16:
        Map<s16>([&](s16 a, s16 b) { return DoublingHigh<s16>(a, b, false); });
        break;
    case Op::SignedSaturatedDoublingMultiplyReturnHigh32:
    case Op::VectorSignedSaturatedDoublingMultiplyHigh32:
        Map<s32>([&](s32 a, s32 b) { return DoublingHigh<s32>(a, b, false); });
        break;
    case Op::VectorSignedSaturatedDoublingMultiplyHighRounding16:
        Map<s16>([&](s16 a, s16 b) { return DoublingHigh<s16>(a, b, true); });
        break;
    case Op::VectorSignedSaturatedDoublingMultiplyHighRounding32:
        Map<s32>([&](s32 a, s32 b) { return DoublingHigh<s32>(a, b, true); });
        break;
    case Op::VectorSignedSaturatedDoublingMultiplyLong16:
        Widen<s16>([&](s32 a, s32 b) { return Add<s32>(a * b, a * b); });
        break;
    case Op::VectorSignedSaturatedDoublingMultiplyLong32:
        Widen<s32>([&](s64 a, s64 b) { return Add<s64>(a * b, a * b); });
        break;

    EACH4(VectorAbs, u8, u16, u32, u64, static_cast<T>(static_cast<std::make_signed_t<T>>(a) < 0 ? T{0} - a : a));
    EACH4(VectorSignedSaturatedAbs, s8, s16, s32, s64, a < 0 ? Sub<T>(T{0}, a) : a);
    EACH4(VectorSignedSaturatedNeg, s8, s16, s32, s64, Sub<T>(T{0}, a));
    case Op::VectorArithmeticShiftRight8: Map<s8>([&](s8 a, s8) { return a >> std::min(Imm(1), 7); }); break;
    case Op::VectorArithmeticShiftRight64: Map<s64>([&](s64 a, s64) { return a >> std::min(Imm(1), 63); }); break;
    case Op::VectorLogicalShiftLeft8: Map<u8>([&](u8 a, u8) { return Imm(1) > 7 ? 0 : a << Imm(1); }); break;
    case Op::VectorLogicalShiftRight8: Map<u8>([&](u8 a, u8) { return Imm(1) > 7 ? 0 : a >> Imm(1); }); break;
    case Op::VectorArithmeticVShift8: Map<s8>(ShiftBySigned<s8>); break;
    case Op::VectorArithmeticVShift16: Map<s16>(ShiftBySigned<s16>); break;
    case Op::VectorArithmeticVShift64: Map<s64>(ShiftBySigned<s64>); break;
    case Op::VectorLogicalVShift8: Map<u8>(ShiftBySigned<u8>); break;
    case Op::VectorLogicalVShift16: Map<u16>(ShiftBySigned<u16>); break;
    case Op::VectorLogicalVShift64: Map<u64>(ShiftBySigned<u64>); break;
    EACH4(VectorRoundingShiftLeftS, s8, s16, s32, s64, RoundingShift<T>(a, b));
    EACH4(VectorRoundingShiftLeftU, u8, u16, u32, u64, RoundingShift<T>(a, b));
    EACH4(VectorSignedSaturatedShiftLeft, s8, s16, s32, s64, SaturatingShift<T>(a, b));
    EACH4(VectorUnsignedSaturatedShiftLeft, u8, u16, u32, u64, SaturatingShift<T>(a, b));
    EACH4(VectorSignedSaturatedShiftLeftUnsigned, s8, s16, s32, s64, SaturatingShiftToUnsigned<T>(a));
    // Adds operands of different signedness; the second one has the type of the result
    EACH3(VectorSignedSaturatedAccumulateUnsigned, u8, u16, u32,
          SumClamped<std::make_signed_t<T>>(s64{a}, s64{static_cast<std::make_signed_t<T>>(b)}));
    EACH3(VectorUnsignedSaturatedAccumulateSigned, u8, u16, u32,
          SumClamped<T>(s64{static_cast<std::make_signed_t<T>>(a)}, s64{b}));
    case Op::VectorSignedSaturatedAccumulateUnsigned64:
        Map<u64>([&](u64 a, u64 b) {
            const u64 high = static_cast<u64>(kMaxOf<s64>);
            return Saturate<u64>(a > high - b, high, a + b);
        });
        break;
    case Op::VectorUnsignedSaturatedAccumulateSigned64:
        Map<u64>([&](u64 a, u64 b) {
            const bool negative = static_cast<s64>(a) < 0;
            return Saturate<u64>(negative ? b < 0 - a : a + b < b, negative ? 0 : ~u64{0}, a + b);
        });
        break;

    case Op::VectorCountLeadingZeros8: Map<u8>([](u8 a, u8) { return std::countl_zero(a); }); break;
    case Op::VectorCountLeadingZeros16: Map<u16>([](u16 a, u16) { return std::countl_zero(a); }); break;
    case Op::VectorDeinterleaveEven8: Deinterleave<u8>(false, false); break;
    case Op::VectorDeinterleaveEven16: Deinterleave<u16>(false, false); break;
    case Op::VectorDeinterleaveEven64: Deinterleave<u64>(false, false); break;
    case Op::VectorDeinterleaveOdd8: Deinterleave<u8>(true, false); break;
    case Op::VectorDeinterleaveOdd16: Deinterleave<u16>(true, false); break;
    case Op::VectorDeinterleaveOdd64: Deinterleave<u64>(true, false); break;
    case Op::VectorDeinterleaveEvenLower8: Deinterleave<u8>(false, true); break;
    case Op::VectorDeinterleaveEvenLower32: Deinterleave<u32>(false, true); break;
    case Op::VectorDeinterleaveOddLower8: Deinterleave<u8>(true, true); break;
    case Op::VectorDeinterleaveOddLower32: Deinterleave<u32>(true, true); break;
    case Op::VectorTranspose8: Transpose<u8>(); break;
    case Op::VectorTranspose16: Transpose<u16>(); break;
    case Op::VectorReverseElementsInHalfGroups8: Reverse<u8>(2); break;
    case Op::VectorReverseElementsInWordGroups8: Reverse<u8>(4); break;
    case Op::VectorReverseElementsInWordGroups16: Reverse<u16>(4); break;
    case Op::VectorReverseElementsInLongGroups8: Reverse<u8>(8); break;
    case Op::VectorReverseElementsInLongGroups16: Reverse<u16>(8); break;
    case Op::VectorEqual128: {
        const u64 all = std::memcmp(p, p + 16, 16) == 0 ? ~u64{0} : 0;
        Out<u64>(0, all);
        Out<u64>(1, all);
        break;
    }
    case Op::VectorSignExtend64:
        Out<s64>(0, In<s64>(0));
        Out<s64>(1, In<s64>(0) >> 63);
        break;

    EACH3(VectorHalvingAddS, s8, s16, s32, Average<T>(a, b, false));
    EACH3(VectorHalvingAddU, u8, u16, u32, Average<T>(a, b, false));
    EACH3(VectorRoundingHalvingAddS, s8, s16, s32, Average<T>(a, b, true));
    EACH3(VectorRoundingHalvingAddU, u8, u16, u32, Average<T>(a, b, true));
    EACH3(VectorHalvingSubS, s8, s16, s32, static_cast<T>((s64{a} - s64{b}) >> 1));
    EACH3(VectorHalvingSubU, u8, u16, u32, static_cast<T>((s64{a} - s64{b}) >> 1));
    EACH3(VectorSignedAbsoluteDifference, s8, s16, s32, static_cast<T>(a > b ? s64{a} - b : s64{b} - a));
    EACH3(VectorUnsignedAbsoluteDifference, u8, u16, u32, static_cast<T>(a > b ? a - b : b - a));
    case Op::VectorMaxS64: Map<s64>([](s64 a, s64 b) { return std::max(a, b); }); break;
    case Op::VectorMaxU64: Map<u64>([](u64 a, u64 b) { return std::max(a, b); }); break;
    case Op::VectorMinS64: Map<s64>([](s64 a, s64 b) { return std::min(a, b); }); break;
    case Op::VectorMinU64: Map<u64>([](u64 a, u64 b) { return std::min(a, b); }); break;
    case Op::VectorMultiply8: Map<u8>([](u8 a, u8 b) { return a * b; }); break;
    case Op::VectorMultiply64: Map<u64>([](u64 a, u64 b) { return a * b; }); break;
    case Op::VectorMultiplySignedWiden8: Widen<s8>([](s16 a, s16 b) { return a * b; }); break;
    case Op::VectorMultiplySignedWiden16: Widen<s16>([](s32 a, s32 b) { return a * b; }); break;
    case Op::VectorMultiplySignedWiden32: Widen<s32>([](s64 a, s64 b) { return a * b; }); break;
    case Op::VectorMultiplyUnsignedWiden8: Widen<u8>([](u16 a, u16 b) { return a * b; }); break;
    case Op::VectorMultiplyUnsignedWiden16: Widen<u16>([](u32 a, u32 b) { return a * b; }); break;
    case Op::VectorMultiplyUnsignedWiden32: Widen<u32>([](u64 a, u64 b) { return a * b; }); break;

    case Op::VectorNarrow16: Narrow<u16, u8>([](u16 a) { return a; }); break;
    case Op::VectorNarrow64: Narrow<u64, u32>([](u64 a) { return a; }); break;
    case Op::VectorSignedSaturatedNarrowToSigned64:
        Narrow<s64, s32>([&](s64 a) { return Clamp<s64>(a, kMinOf<s32>, kMaxOf<s32>); });
        break;
    case Op::VectorSignedSaturatedNarrowToUnsigned64:
        Narrow<s64, u32>([&](s64 a) { return Clamp<s64>(a, 0, kMaxOf<u32>); });
        break;
    case Op::VectorUnsignedSaturatedNarrow16:
        Narrow<u16, u8>([&](u16 a) { return Clamp<u16>(a, 0, kMaxOf<u8>); });
        break;
    case Op::VectorUnsignedSaturatedNarrow32:
        Narrow<u32, u16>([&](u32 a) { return Clamp<u32>(a, 0, kMaxOf<u16>); });
        break;
    case Op::VectorUnsignedSaturatedNarrow64:
        Narrow<u64, u32>([&](u64 a) { return Clamp<u64>(a, 0, kMaxOf<u32>); });
        break;

    case Op::VectorPairedAddSignedWiden8: WidenPairs<s8>([](s16 a, s16 b) { return a + b; }); break;
    case Op::VectorPairedAddSignedWiden16: WidenPairs<s16>([](s32 a, s32 b) { return a + b; }); break;
    case Op::VectorPairedAddSignedWiden32: WidenPairs<s32>([](s64 a, s64 b) { return a + b; }); break;
    case Op::VectorPairedAddUnsignedWiden8: WidenPairs<u8>([](u16 a, u16 b) { return a + b; }); break;
    case Op::VectorPairedAddUnsignedWiden16: WidenPairs<u16>([](u32 a, u32 b) { return a + b; }); break;
    case Op::VectorPairedAddUnsignedWiden32: WidenPairs<u32>([](u64 a, u64 b) { return a + b; }); break;
    case Op::VectorPairedAdd8: Pairs<u8>(false, [](u8 a, u8 b) { return a + b; }); break;
    case Op::VectorPairedAdd16: Pairs<u16>(false, [](u16 a, u16 b) { return a + b; }); break;
    case Op::VectorPairedAdd32: Pairs<u32>(false, [](u32 a, u32 b) { return a + b; }); break;
    case Op::VectorPairedAdd64: Pairs<u64>(false, [](u64 a, u64 b) { return a + b; }); break;
#define PAIRED_MINMAX(suffix, T)                                                                             \
    case Op::VectorPairedMax##suffix: Pairs<T>(false, [](T a, T b) { return std::max(a, b); }); break;       \
    case Op::VectorPairedMin##suffix: Pairs<T>(false, [](T a, T b) { return std::min(a, b); }); break;       \
    case Op::VectorPairedMaxLower##suffix: Pairs<T>(true, [](T a, T b) { return std::max(a, b); }); break;   \
    case Op::VectorPairedMinLower##suffix: Pairs<T>(true, [](T a, T b) { return std::min(a, b); }); break
    PAIRED_MINMAX(S8, s8);
    PAIRED_MINMAX(S16, s16);
    PAIRED_MINMAX(S32, s32);
    PAIRED_MINMAX(U8, u8);
    PAIRED_MINMAX(U16, u16);
    PAIRED_MINMAX(U32, u32);
#undef PAIRED_MINMAX
    case Op::VectorReduceAdd8: Out<u8>(0, Sum<u8>()); break;
    case Op::VectorReduceAdd16: Out<u16>(0, Sum<u16>()); break;
    case Op::VectorReduceAdd64: Out<u64>(0, Sum<u64>()); break;

    case Op::VectorPolynomialMultiply8: Map<u8>([](u8 a, u8 b) { return CarrylessMultiply8(a, b); }); break;
    case Op::VectorPolynomialMultiplyLong8:
        Widen<u8>([](u16 a, u16 b) { return CarrylessMultiply8(static_cast<u8>(a), static_cast<u8>(b)); });
        break;
    case Op::VectorPolynomialMultiplyLong64: {
        const u64 a = In<u64>(0), b = In<u64>(1);
        u64 lo = 0, hi = 0;
        for (int bit = 0; bit < 64; ++bit) {
            if (((b >> bit) & 1) == 0) continue;
            lo ^= a << bit;
            if (bit != 0) hi ^= a >> (64 - bit);
        }
        Out<u64>(0, lo);
        Out<u64>(1, hi);
        break;
    }
    case Op::VectorUnsignedRecipEstimate:
        Map<u32>([](u32 a, u32) {
            return (a >> 31) == 0 ? ~u32{0} : (0x100u | Common::RecipEstimate(a >> 23)) << 23;
        });
        break;
    case Op::VectorUnsignedRecipSqrtEstimate:
        Map<u32>([](u32 a, u32) {
            return (a >> 30) == 0 ? ~u32{0} : (0x100u | Common::RecipSqrtEstimate(a >> 23)) << 23;
        });
        break;
    case Op::SM4AccessSubstitutionBox: Out<u8>(0, Common::Crypto::SM4::AccessSubstitutionBox(In<u8>(0))); break;
    case Op::VectorTableLookup64:
        // The default and the indices share the first operand, the table fills the next two
        for (int i = 0; i < 8; ++i) {
            const u8 index = In<u8>(0, 8 + i);
            Out<u8>(i, index < 8 * table_regs ? In<u8>(1, index) : In<u8>(0, i));
        }
        break;
    default:
        return RunFp();
    }
    return true;
}

bool Frame::RunFp() {
    const FP::RoundingMode rounding = static_cast<FP::RoundingMode>(Imm(1));
    switch (static_cast<Op>(opcode)) {
    case Op::FPAbs16: case Op::FPVectorAbs16: Map<u16>([](u16 a, u16) { return a & 0x7FFF; }); break;
    case Op::FPNeg16: case Op::FPVectorNeg16: Map<u16>([](u16 a, u16) { return a ^ 0x8000; }); break;
    case Op::FPMulAdd16: case Op::FPVectorMulAdd16:
        Map3<u16>([&](u16 a, u16 b, u16 c) { return FP::FPMulAdd<u16>(a, b, c, fpcr, fpsr); });
        break;
    case Op::FPMulSub16:
        Map3<u16>([&](u16 a, u16 b, u16 c) { return FP::FPMulSub<u16>(a, b, c, fpcr, fpsr); });
        break;
    case Op::FPMulX32: case Op::FPVectorMulX32: {
        const InvalidMasked masked;
        Map<u32>([&](u32 a, u32 b) { return MulX(a, b); });
        break;
    }
    case Op::FPMulX64: case Op::FPVectorMulX64: {
        const InvalidMasked masked;
        Map<u64>([&](u64 a, u64 b) { return MulX(a, b); });
        break;
    }
    case Op::FPVectorEqual16:
        Map<u16>([&](u16 a, u16 b) { return FP::FPCompareEQ<u16>(a, b, fpcr, fpsr) ? 0xFFFF : 0; });
        break;
    case Op::FPRecipEstimate16: case Op::FPVectorRecipEstimate16:
        Map<u16>([&](u16 a, u16) { return FP::FPRecipEstimate<u16>(a, fpcr, fpsr); });
        break;
    case Op::FPRecipEstimate64: case Op::FPVectorRecipEstimate64:
        Map<u64>([&](u64 a, u64) { return FP::FPRecipEstimate<u64>(a, fpcr, fpsr); });
        break;
    case Op::FPRSqrtEstimate16: case Op::FPVectorRSqrtEstimate16:
        Map<u16>([&](u16 a, u16) { return FP::FPRSqrtEstimate<u16>(a, fpcr, fpsr); });
        break;
    case Op::FPVectorRSqrtEstimate64:
        Map<u64>([&](u64 a, u64) { return FP::FPRSqrtEstimate<u64>(a, fpcr, fpsr); });
        break;
    case Op::FPRecipExponent16: Map<u16>([&](u16 a, u16) { return FP::FPRecipExponent<u16>(a, fpcr, fpsr); }); break;
    case Op::FPRecipExponent32: Map<u32>([&](u32 a, u32) { return FP::FPRecipExponent<u32>(a, fpcr, fpsr); }); break;
    case Op::FPRecipExponent64: Map<u64>([&](u64 a, u64) { return FP::FPRecipExponent<u64>(a, fpcr, fpsr); }); break;
    case Op::FPRecipStepFused16: case Op::FPVectorRecipStepFused16:
        Map<u16>([&](u16 a, u16 b) { return FP::FPRecipStepFused<u16>(a, b, fpcr, fpsr); });
        break;
    case Op::FPRSqrtStepFused16: case Op::FPVectorRSqrtStepFused16:
        Map<u16>([&](u16 a, u16 b) { return FP::FPRSqrtStepFused<u16>(a, b, fpcr, fpsr); });
        break;
    case Op::FPRSqrtStepFused64: case Op::FPVectorRSqrtStepFused64:
        Map<u64>([&](u64 a, u64 b) { return FP::FPRSqrtStepFused<u64>(a, b, fpcr, fpsr); });
        break;
    case Op::FPRoundInt16: case Op::FPVectorRoundInt16:
        Map<u16>([&](u16 a, u16) { return FP::FPRoundInt<u16>(a, fpcr, rounding, (Imm(2) & 1) != 0, fpsr); });
        break;
    case Op::FPHalfToSingle: Out<u32>(0, FP::FPConvert<u32, u16>(In<u16>(0), fpcr, rounding, fpsr)); break;
    case Op::FPHalfToDouble: Out<u64>(0, FP::FPConvert<u64, u16>(In<u16>(0), fpcr, rounding, fpsr)); break;
    case Op::FPSingleToHalf: Out<u16>(0, FP::FPConvert<u16, u32>(In<u32>(0), fpcr, rounding, fpsr)); break;
    case Op::FPDoubleToHalf: Out<u16>(0, FP::FPConvert<u16, u64>(In<u64>(0), fpcr, rounding, fpsr)); break;
    case Op::FPHalfToFixedS32: Out<u64>(0, ToFixed(In<u16>(0), 32, false)); break;
    case Op::FPHalfToFixedS64: Out<u64>(0, ToFixed(In<u16>(0), 64, false)); break;
    case Op::FPHalfToFixedU32: Out<u64>(0, ToFixed(In<u16>(0), 32, true)); break;
    case Op::FPHalfToFixedU64: Out<u64>(0, ToFixed(In<u16>(0), 64, true)); break;
    case Op::FPVectorToSignedFixed16: Map<u16>([&](u16 a, u16) { return ToFixed(a, 16, false); }); break;
    case Op::FPVectorToUnsignedFixed16: Map<u16>([&](u16 a, u16) { return ToFixed(a, 16, true); }); break;
    case Op::FPVectorToSignedFixed64: Map<u64>([&](u64 a, u64) { return ToFixed(a, 64, false); }); break;
    case Op::FPVectorToUnsignedFixed64: Map<u64>([&](u64 a, u64) { return ToFixed(a, 64, true); }); break;
    case Op::FPFixedU16ToSingle: Out<u32>(0, Bits(static_cast<float>(FromFixed16<u16>()))); break;
    case Op::FPFixedS16ToSingle: Out<u32>(0, Bits(static_cast<float>(FromFixed16<s16>()))); break;
    case Op::FPFixedU16ToDouble: Out<u64>(0, Bits(FromFixed16<u16>())); break;
    case Op::FPFixedS16ToDouble: Out<u64>(0, Bits(FromFixed16<s16>())); break;
    case Op::FPVectorFromSignedFixed64: FromFixed64(true); break;
    case Op::FPVectorFromUnsignedFixed64: FromFixed64(false); break;
    case Op::FPVectorPairedAddLower64: {
        const u64 a = In<u64>(0), b = In<u64>(1);
        u64 sum;
        if (const std::optional<u64> nan = NaNs(a, b)) {
            sum = *nan;
        } else {
            const InvalidMasked masked;
            sum = Bits(Fmt<u64>::F(a) + Fmt<u64>::F(b));
            if (IsNan(sum)) sum = FP::FPInfo<u64>::DefaultNaN();
        }
        Out<u64>(0, sum);
        break;
    }
    default:
        return false;
    }
    return true;
}

#undef EACH4
#undef EACH3

// STXP: stores op1 at the address in op0 when the reservation of the last LDXP still holds.
// Result 0 when stored. Goes through the memory fallback, which compares the current value.
bool ExclusiveWrite128(AotGuestState* st, std::uint8_t* p) {
    u64 va, lo, hi;
    std::memcpy(&va, p, 8);
    std::memcpy(&lo, p + 16, 8);
    std::memcpy(&hi, p + 24, 8);
    u64 status = 1;
    std::atomic_ref<int> lock(*const_cast<int*>(st->excl_lock));
    while (lock.exchange(1) != 0) std::this_thread::yield();
    const bool reserved = st->excl_addr == va && st->excl_size == (16 | kExclusivePublished) &&
                          std::atomic_ref<u64>(*st->excl_own).load() == va;
    st->excl_addr = ~u64{0};
    if (reserved && st->mem_fallback != 0) {
        Fault::MemFallbackFn fb = nullptr;
        std::memcpy(&fb, &st->mem_fallback, sizeof(fb));
        u64 buf[4] = {lo, st->excl_value, hi, st->excl_value_hi};
        if (fb(st, va, 16u | 0x100u | 0x200u, buf) == 0 && buf[1] == 1) {
            status = 0;
            for (u32 core = 0; core < kExclusiveSlots; ++core) {
                std::atomic_ref<u64> slot(st->excl_slots[core]);
                if (slot.load() == va) slot.store(~u64{0});
            }
            if (st->mark_page && st->write_track_map) {
                st->mark_page(st, va >> 12);
                if (((va + 15) >> 12) != (va >> 12)) st->mark_page(st, (va + 15) >> 12);
            }
        }
    }
    lock.store(0);
    std::memset(p + 48, 0, 16);
    std::memcpy(p + 48, &status, 8);
    return true;
}

}  // namespace

bool RunIrOp(std::uint8_t* p, std::uint64_t info, std::uint32_t fpcr_val, std::uint32_t* fpsr_out) {
    // The compiled call puts the guest state after the result; HasIrOp passes none
    AotGuestState* st = nullptr;
    std::memcpy(&st, p + 64, sizeof(st));
    const u32 opcode = static_cast<u32>(info >> kIrOpShift) & 0x3FF;
    if (static_cast<Dynarmic::IR::Opcode>(opcode) == Dynarmic::IR::Opcode::A64ExclusiveWriteMemory128) {
        return st ? ExclusiveWrite128(st, p) : true;
    }
    Frame f{p, opcode, static_cast<u32>(info >> kIrTableShift) & 7, FP::FPCR{st ? st->fpcr : fpcr_val}};
    std::memset(p + 48, 0, 16);
    if (!f.Run()) return false;
    std::uint32_t* const fpsr = st ? &st->fpsr : fpsr_out;
    if (fpsr) *fpsr |= f.fpsr.Value() | (f.qc ? 1u << 27 : 0);
    return true;
}

bool HasIrOp(std::uint32_t opcode) {
    alignas(16) u8 buf[72]{};
    return RunIrOp(buf, static_cast<std::uint64_t>(opcode) << kIrOpShift, 0, nullptr);
}

}  // namespace NxCpu::Aot::FpHelper
