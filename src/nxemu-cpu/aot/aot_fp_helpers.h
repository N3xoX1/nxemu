// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Exact ARM results for the FP operations the function tier lowers with an inline fast path
// and a cold call for the cases x86 gets wrong (NaN, signed zeros, out of range conversions,
// estimates). The cold path stores the operands in a buffer of 16-byte lanes (op1 at +0, op2 at
// +16, op3 at +32) and calls the state's nan_fixup entry with an info word whose op field is set;
// the result is written at +48. Shared by the C2.0 spike and nxemu-cpu/aot, so both match the
// Dynarmic FP library bit for bit (FPCR = 0, FPSR flags are not tracked).
#pragma once

#include <cstdint>
#include <cstring>

#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPConvert.h"
#include "dynarmic/common/fp/op/FPMulAdd.h"
#include "dynarmic/common/fp/op/FPRSqrtEstimate.h"
#include "dynarmic/common/fp/op/FPRSqrtStepFused.h"
#include "dynarmic/common/fp/op/FPRecipEstimate.h"
#include "dynarmic/common/fp/op/FPRecipStepFused.h"
#include "dynarmic/common/fp/op/FPRoundInt.h"
#include "dynarmic/common/fp/op/FPToFixed.h"
#include "dynarmic/common/fp/rounding_mode.h"

namespace NxCpu::Aot::FpHelper {

// info word, kept below 2^31 so it fits a sign-extended imm32
constexpr std::uint64_t kBitsMask = 0xFF;  // element bits (32 or 64), source bits for conversions
constexpr int kOpShift = 8;                 // 4 bits, 0 = legacy NaN fixup
constexpr std::uint64_t kVec = 1u << 16;    // legacy: buffer mode for the NaN fixup
constexpr std::uint64_t kThree = 1u << 17;  // legacy: three operands
constexpr std::uint64_t kHostResult = 1u << 12;  // kMulAdd, kMulSub: +48 holds the host result, right except
                                                 // in NaN lanes and on the smallest normal (flush to zero)
constexpr int kFbitsShift = 18;             // 7 bits
constexpr int kRoundShift = 25;             // 3 bits, Dynarmic::FP::RoundingMode
constexpr std::uint64_t kUnsigned = 1u << 28;
constexpr std::uint64_t kDst64 = 1u << 29;  // conversions: 64-bit integer result
constexpr std::uint64_t kScalar = 1u << 30; // one lane

enum Op : std::uint64_t {
    kNanFixup = 0,
    kToFixed = 1,
    kMax = 2,
    kMin = 3,
    kMaxNum = 4,
    kMinNum = 5,
    kRecipEst = 6,
    kRSqrtEst = 7,
    kRecipStep = 8,
    kRSqrtStep = 9,
    kRoundInt = 10,      // fbits field = exact flag
    kDoubleToSingle = 11,
    kMulAdd = 12,
    kMulSub = 13,
    kIrOp = 14,  // any other IR operation, see RunIrOp
};

constexpr int kIrOpShift = 16;     // 10 bits, IR opcode
constexpr int kIrTableShift = 26;  // 3 bits, registers of a table lookup

// Runs an IR operation that has no inline code (aot_op_helpers.cpp). False if it is not known.
bool RunIrOp(std::uint8_t* p, std::uint64_t info, std::uint32_t fpcr_val, std::uint32_t* fpsr_out);
bool HasIrOp(std::uint32_t opcode);

constexpr std::uint64_t Info(Op op, unsigned bits, bool scalar) {
    return (static_cast<std::uint64_t>(op) << kOpShift) | bits | (scalar ? kScalar : 0);
}
constexpr std::uint64_t OpOf(std::uint64_t info) {
    return (info >> kOpShift) & 0xF;
}

template<typename T>
struct Fmt;
template<>
struct Fmt<std::uint32_t> {
    static constexpr std::uint32_t exp = 0x7F800000u, frac = 0x007FFFFFu, quiet = 0x00400000u, sign = 0x80000000u;
    static float F(std::uint32_t v) {
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }
};
template<>
struct Fmt<std::uint64_t> {
    static constexpr std::uint64_t exp = 0x7FF0000000000000ull, frac = 0x000FFFFFFFFFFFFFull, quiet = 0x0008000000000000ull,
                                   sign = 0x8000000000000000ull;
    static double F(std::uint64_t v) {
        double f;
        std::memcpy(&f, &v, 8);
        return f;
    }
};

template<typename T>
bool IsNan(T x) {
    return (x & Fmt<T>::exp) == Fmt<T>::exp && (x & Fmt<T>::frac) != 0;
}
template<typename T>
bool IsSNan(T x) {
    return IsNan(x) && (x & Fmt<T>::quiet) == 0;
}

template<typename T>
T FlushDenorm(T x) {
    return (x & Fmt<T>::exp) == 0 ? (x & Fmt<T>::sign) : x;
}

// FPProcessNaNs(3) for the NaN fixup: signalling NaNs first (quieted), then quiet NaNs in operand
// order. For FPMulAdd (three operands, a = addend) a quiet NaN addend with a 0 * inf product gives
// the default NaN.
template<typename T>
T ProcessNaNs(T a, T b, T c, bool three, bool fz = false) {
    if (three && IsNan(a) && !IsSNan(a)) {
        const auto is_inf = [](T x) { return (x & ~Fmt<T>::sign) == Fmt<T>::exp; };
        const auto is_zero = [fz](T x) { return fz ? ((x & Fmt<T>::exp) == 0) : ((x & ~Fmt<T>::sign) == 0); };
        if ((is_inf(b) && is_zero(c)) || (is_zero(b) && is_inf(c))) {
            return Fmt<T>::exp | Fmt<T>::quiet;
        }
    }
    const T ops[3] = {a, b, c};
    const int n = three ? 3 : 2;
    for (int i = 0; i < n; ++i) {
        if (IsSNan(ops[i])) return ops[i] | Fmt<T>::quiet;
    }
    for (int i = 0; i < n; ++i) {
        if (IsNan(ops[i])) return ops[i];
    }
    return Fmt<T>::exp | Fmt<T>::quiet;
}

inline std::uint64_t ProcessNaNsBits(std::uint64_t a, std::uint64_t b, std::uint64_t c, unsigned bits, bool three, std::uint32_t fpcr_val = 0) {
    const bool fz = (fpcr_val & 0x01000000u) != 0;
    if (bits == 32) {
        return ProcessNaNs<std::uint32_t>(static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b), static_cast<std::uint32_t>(c), three, fz);
    }
    return ProcessNaNs<std::uint64_t>(a, b, c, three, fz);
}

// FPMax / FPMin / FPMaxNum / FPMinNum (no default NaN; flushes denormals when fz is set)
template<typename T>
T MinMax(T a, T b, std::uint64_t op, bool fz = false, Dynarmic::FP::FPSR* fpsr = nullptr) {
    if (fz) {
        const T fa_flushed = FlushDenorm(a);
        const T fb_flushed = FlushDenorm(b);
        if (fpsr && (fa_flushed != a || fb_flushed != b)) {
            fpsr->IDC(true);
        }
        a = fa_flushed;
        b = fb_flushed;
    }
    const bool is_max = op == kMax || op == kMaxNum;
    if (op == kMaxNum || op == kMinNum) {
        const T inf = Fmt<T>::exp | (is_max ? Fmt<T>::sign : 0);  // -inf for max, +inf for min
        if (IsNan(a) && !IsSNan(a) && !IsNan(b)) {
            a = inf;
        } else if (IsNan(b) && !IsSNan(b) && !IsNan(a)) {
            b = inf;
        }
    }
    if (IsSNan(a)) {
        if (fpsr) fpsr->IOC(true);
        return a | Fmt<T>::quiet;
    }
    if (IsSNan(b)) {
        if (fpsr) fpsr->IOC(true);
        return b | Fmt<T>::quiet;
    }
    if (IsNan(a)) return a;
    if (IsNan(b)) return b;
    const std::conditional_t<sizeof(T) == 4, float, double> fa = Fmt<T>::F(a), fb = Fmt<T>::F(b);
    if (fa == fb) {
        return is_max ? (a & b) : (a | b);  // +0 / -0
    }
    return (is_max ? fa > fb : fa < fb) ? a : b;
}

template<typename T>
std::uint64_t Lane(std::uint64_t info, T a, T b, T c, std::uint32_t fpcr_val = 0,
                   std::uint32_t* fpsr_out = nullptr) {
    using namespace Dynarmic::FP;
    FPCR fpcr{fpcr_val};
    FPSR fpsr{};
    const RoundingMode rounding = static_cast<RoundingMode>((info >> kRoundShift) & 7);
    std::uint64_t res = 0;
    switch (OpOf(info)) {
    case kToFixed: {
        const std::size_t ibits = (info & kDst64) ? 64 : 32;
        const std::size_t fbits = (info >> kFbitsShift) & 0x7F;
        res = FPToFixed<T>(ibits, a, fbits, (info & kUnsigned) != 0, fpcr, rounding, fpsr);
        break;
    }
    case kMax: case kMin: case kMaxNum: case kMinNum:
        res = MinMax<T>(a, b, OpOf(info), (fpcr_val & 0x01000000u) != 0, &fpsr);
        break;
    case kRecipEst:
        res = FPRecipEstimate<T>(a, fpcr, fpsr);
        break;
    case kRSqrtEst:
        res = FPRSqrtEstimate<T>(a, fpcr, fpsr);
        break;
    case kRecipStep:
        res = FPRecipStepFused<T>(a, b, fpcr, fpsr);
        break;
    case kRSqrtStep:
        res = FPRSqrtStepFused<T>(a, b, fpcr, fpsr);
        break;
    case kRoundInt:
        res = FPRoundInt<T>(a, fpcr, rounding, ((info >> kFbitsShift) & 1) != 0, fpsr);
        break;
    case kMulAdd:
        res = FPMulAdd<T>(a, b, c, fpcr, fpsr);
        break;
    case kMulSub:
        res = FPMulSub<T>(a, b, c, fpcr, fpsr);
        break;
    default:
        break;
    }
    if (fpsr_out) {
        *fpsr_out |= fpsr.Value();
    }
    return res;
}

template<typename T>
std::uint64_t HostMulAddLane(std::uint64_t info, T a, T b, T c, T host, std::uint32_t fpcr_val, std::uint32_t* fpsr_out) {
    const T mag = host & static_cast<T>(~Fmt<T>::sign);
    const bool has_nan = IsNan(a) || IsNan(b) || IsNan(c);
    if (mag != static_cast<T>(Fmt<T>::frac + 1) && !IsNan(host)) return host;
    if (!has_nan || IsSNan(a) || IsSNan(b) || IsSNan(c)) {
        return Lane<T>(info, a, b, c, fpcr_val, fpsr_out);  // sets the exception flags too
    }
    const T product = OpOf(info) == kMulSub ? static_cast<T>(b ^ Fmt<T>::sign) : b;
    return ProcessNaNs<T>(a, product, c, true, (fpcr_val & 0x01000000u) != 0);
}

// Buffer mode: p holds op1, op2, op3 and the result (16 bytes each)
inline void Run(std::uint8_t* p, std::uint64_t info, std::uint32_t fpcr_val = 0,
                std::uint32_t* fpsr_out = nullptr) {
    if (OpOf(info) == kIrOp) {
        (void)RunIrOp(p, info, fpcr_val, fpsr_out);
        return;
    }
    const unsigned bits = static_cast<unsigned>(info & kBitsMask);
    if (OpOf(info) == kDoubleToSingle) {
        using namespace Dynarmic::FP;
        FPSR fpsr{};
        const RoundingMode rounding = static_cast<RoundingMode>((info >> kRoundShift) & 7);
        std::uint64_t in;
        std::memcpy(&in, p, 8);
        const std::uint32_t out = FPConvert<std::uint32_t, std::uint64_t>(in, FPCR{fpcr_val}, rounding, fpsr);
        if (fpsr_out) {
            *fpsr_out |= fpsr.Value();
        }
        std::memset(p + 48, 0, 16);
        std::memcpy(p + 48, &out, 4);
        return;
    }
    const bool to_fixed = OpOf(info) == kToFixed;
    const unsigned out_bytes = to_fixed && (info & kScalar) ? 8 : bits / 8;
    const unsigned lanes = (info & kScalar) ? 1 : 16 / (bits / 8);
    for (unsigned i = 0; i < lanes; ++i) {
        std::uint64_t r;
        if (bits == 32) {
            std::uint32_t a, b, c;
            std::memcpy(&a, p + 4 * i, 4);
            std::memcpy(&b, p + 16 + 4 * i, 4);
            std::memcpy(&c, p + 32 + 4 * i, 4);
            if (info & kHostResult) {
                std::uint32_t host;
                std::memcpy(&host, p + 48 + 4 * i, 4);
                r = HostMulAddLane<std::uint32_t>(info, a, b, c, host, fpcr_val, fpsr_out);
            } else {
                r = Lane<std::uint32_t>(info, a, b, c, fpcr_val, fpsr_out);
            }
        } else {
            std::uint64_t a, b, c;
            std::memcpy(&a, p + 8 * i, 8);
            std::memcpy(&b, p + 16 + 8 * i, 8);
            std::memcpy(&c, p + 32 + 8 * i, 8);
            if (info & kHostResult) {
                std::uint64_t host;
                std::memcpy(&host, p + 48 + 8 * i, 8);
                r = HostMulAddLane<std::uint64_t>(info, a, b, c, host, fpcr_val, fpsr_out);
            } else {
                r = Lane<std::uint64_t>(info, a, b, c, fpcr_val, fpsr_out);
            }
        }
        if (to_fixed && !(info & kDst64)) {
            r &= 0xFFFFFFFFull;
        }
        std::memcpy(p + 48 + out_bytes * i, &r, out_bytes);
    }
}

}  // namespace NxCpu::Aot::FpHelper
