// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Invalid operations of the compiled code, raised by the processor instead of tested by the code.
// x86 and ARM agree on add, sub, mul, div and sqrt unless the operation is invalid (a signalling NaN
// operand, or a NaN made from numbers): of two quiet NaNs both return the first one. Compiled code runs
// with the invalid exception unmasked, so it needs no check for these. The handler gives the ARM result.
// Every other instruction gets the result it has with the exception masked: its own code tests for it. Which
// NaN a fused operation returns is not kept, that code makes it again.
#pragma once

#if defined(_M_X64) || defined(__x86_64__)

#include <cstdint>
#include <cstring>

#include <immintrin.h>

#include "aot_fault_site.h"
#include "aot_fp_helpers.h"

#if defined(__GNUC__) || defined(__clang__)
#define NXEMU_AOT_FLOAT_TARGET __attribute__((target("sse4.1,fma")))
#else
#define NXEMU_AOT_FLOAT_TARGET
#endif

namespace NxCpu::Aot::Fault {

constexpr uint32_t kMxcsrAllMasks = 0x1F80;
constexpr uint32_t kMxcsrFlags = 0x3F;

// One of the VEX encoded instructions that the backend emits
struct FloatInst {
    uint8_t map = 0, opcode = 0, pp = 0, imm = 0, length = 0;
    bool w = false;
    uint8_t reg = 0, vvvv = 0;
    int8_t rm = -1;        // register operand, -1: in memory at `address`
    uint64_t address = 0;

    bool Packed() const { return pp < 2; }
    bool Compare() const { return map == 1 && (opcode == 0x2E || opcode == 0x2F); }
    bool Wide() const {
        if (map == 2) return w;
        if (map == 3) return (opcode & 1) != 0;  // VROUNDxS, VROUNDxD
        return Compare() || pp == 1 ? pp == 1 : pp == 3;
    }
};

template <class Ctx>
bool DecodeFloat(const Ctx& ctx, FloatInst& out) {
    const uint8_t* const start = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(ctx.Rip));
    const uint8_t* p = start;
    bool r = false, x = false, b = false;
    uint8_t last = 0;
    if (*p == 0xC5) {
        r = !(p[1] & 0x80);
        out.map = 1;
        last = p[1];
        p += 2;
    } else if (*p == 0xC4) {
        r = !(p[1] & 0x80);
        x = !(p[1] & 0x40);
        b = !(p[1] & 0x20);
        out.map = p[1] & 0x1F;
        last = p[2];
        out.w = (last & 0x80) != 0;
        p += 3;
    } else {
        return false;
    }
    if (last & 4) return false;  // 256 bits
    out.pp = last & 3;
    out.vvvv = static_cast<uint8_t>(~last >> 3 & 15);
    out.opcode = *p++;
    const uint8_t modrm = *p++;
    const int mod = modrm >> 6, low = modrm & 7;
    out.reg = static_cast<uint8_t>((modrm >> 3 & 7) | (r ? 8 : 0));
    const bool has_imm = out.map == 3 || (out.map == 1 && out.opcode == 0xC2);
    if (mod == 3) {
        out.rm = static_cast<int8_t>(low | (b ? 8 : 0));
    } else {
        uint64_t at = 0;
        bool relative = false, wide_disp = mod == 2;
        if (low == 4) {
            const uint8_t sib = *p++;
            const int index = (sib >> 3 & 7) | (x ? 8 : 0), base = sib & 7;
            if (index != 4) at = static_cast<uint64_t>(Gpr(const_cast<Ctx&>(ctx), index)) << (sib >> 6);
            if (base == 5 && mod == 0) wide_disp = true;
            else at += Gpr(const_cast<Ctx&>(ctx), base | (b ? 8 : 0));
        } else if (low == 5 && mod == 0) {
            relative = wide_disp = true;
        } else {
            at = Gpr(const_cast<Ctx&>(ctx), low | (b ? 8 : 0));
        }
        if (wide_disp) {
            int32_t disp;
            std::memcpy(&disp, p, sizeof(disp));
            p += sizeof(disp);
            at += static_cast<int64_t>(disp);
        } else if (mod == 1) {
            at += static_cast<int64_t>(static_cast<int8_t>(*p++));
        }
        if (relative) at += reinterpret_cast<uintptr_t>(p) + (has_imm ? 1 : 0);
        out.address = at;
    }
    if (has_imm) out.imm = *p++;
    out.length = static_cast<uint8_t>(p - start);
    return true;
}

struct FloatRun {
    alignas(16) uint8_t dst[16];  // in: the old destination (fused operations), out: the result
    alignas(16) uint8_t a[16];    // the first source
    alignas(16) uint8_t b[16];    // the second
    uint8_t predicate = 0;        // comparisons to a mask
    uint64_t gpr = 0;             // conversions to an integer
    uint32_t eflags = 0;          // comparisons: ZF, PF, CF
};

// Each does one operation: a compiler that ran a second one ahead of its test would raise that one's flags too
using FloatFn = void (*)(FloatRun&);

inline __m128 LoadFloat(const uint8_t (&v)[16]) { return _mm_load_ps(reinterpret_cast<const float*>(v)); }
inline __m128d LoadDouble(const uint8_t (&v)[16]) { return _mm_load_pd(reinterpret_cast<const double*>(v)); }
inline void StoreResult(FloatRun& r, __m128 v) { _mm_store_ps(reinterpret_cast<float*>(r.dst), v); }
inline void StoreResult(FloatRun& r, __m128d v) { _mm_store_pd(reinterpret_cast<double*>(r.dst), v); }
inline void StoreResult(FloatRun& r, __m128i v) { _mm_store_si128(reinterpret_cast<__m128i*>(r.dst), v); }

// Lanes where a comparison holds. The compiler may use one that raises no flag: that of the invalid operation is set.
template <bool wide>
void RunCompare(FloatRun& r) {
    __m128 less, equal, none;
    if constexpr (wide) {
        const __m128d a = LoadDouble(r.a), b = LoadDouble(r.b);
        less = _mm_castpd_ps(_mm_cmplt_pd(a, b)), equal = _mm_castpd_ps(_mm_cmpeq_pd(a, b)), none = _mm_castpd_ps(_mm_cmpunord_pd(a, b));
    } else {
        const __m128 a = LoadFloat(r.a), b = LoadFloat(r.b);
        less = _mm_cmplt_ps(a, b), equal = _mm_cmpeq_ps(a, b), none = _mm_cmpunord_ps(a, b);
    }
    r.eflags = _mm_movemask_ps(none) & 1 ? 0x45u : _mm_movemask_ps(equal) & 1 ? 0x40u : _mm_movemask_ps(less) & 1 ? 0x01u : 0u;
    // Bits: less, equal, greater, unordered. The upper 16 predicates only differ in when they signal.
    static constexpr uint8_t kHolds[16] = {2, 1, 3, 8, 13, 14, 12, 7, 10, 9, 11, 0, 5, 6, 4, 15};
    const uint8_t holds = kHolds[r.predicate & 15];
    const __m128 all = _mm_castsi128_ps(_mm_set1_epi32(-1));
    const __m128 greater = _mm_andnot_ps(_mm_or_ps(_mm_or_ps(less, equal), none), all);
    __m128 out = _mm_setzero_ps();
    if (holds & 1) out = _mm_or_ps(out, less);
    if (holds & 2) out = _mm_or_ps(out, equal);
    if (holds & 4) out = _mm_or_ps(out, greater);
    if (holds & 8) out = _mm_or_ps(out, none);
    StoreResult(r, out);
}

// What the instruction does with the invalid exception masked, null if it is not one of ours
inline FloatFn FindFloat(const FloatInst& in) {
#define NXEMU_AOT_FLOAT(...) [](FloatRun& r) NXEMU_AOT_FLOAT_TARGET { StoreResult(r, __VA_ARGS__); }
#define NXEMU_AOT_FLOAT_FORMS(op)                                                                          \
    {                                                                                                      \
        static constexpr FloatFn kForms[4] = {NXEMU_AOT_FLOAT(_mm_##op##_ps(LoadFloat(r.a), LoadFloat(r.b))),   \
                                              NXEMU_AOT_FLOAT(_mm_##op##_pd(LoadDouble(r.a), LoadDouble(r.b))), \
                                              NXEMU_AOT_FLOAT(_mm_##op##_ss(LoadFloat(r.a), LoadFloat(r.b))),   \
                                              NXEMU_AOT_FLOAT(_mm_##op##_sd(LoadDouble(r.a), LoadDouble(r.b)))}; \
        return kForms[in.pp];                                                                              \
    }
    if (in.map == 1) {
        switch (in.opcode) {
        case 0x58: NXEMU_AOT_FLOAT_FORMS(add)
        case 0x59: NXEMU_AOT_FLOAT_FORMS(mul)
        case 0x5C: NXEMU_AOT_FLOAT_FORMS(sub)
        case 0x5D: NXEMU_AOT_FLOAT_FORMS(min)
        case 0x5E: NXEMU_AOT_FLOAT_FORMS(div)
        case 0x5F: NXEMU_AOT_FLOAT_FORMS(max)
        case 0x51: {
            static constexpr FloatFn kForms[4] = {NXEMU_AOT_FLOAT(_mm_sqrt_ps(LoadFloat(r.b))), NXEMU_AOT_FLOAT(_mm_sqrt_pd(LoadDouble(r.b))),
                                                  NXEMU_AOT_FLOAT(_mm_move_ss(LoadFloat(r.a), _mm_sqrt_ss(LoadFloat(r.b)))),
                                                  NXEMU_AOT_FLOAT(_mm_sqrt_sd(LoadDouble(r.a), LoadDouble(r.b)))};
            return kForms[in.pp];
        }
        case 0x5A:
            if (in.pp == 2) return NXEMU_AOT_FLOAT(_mm_cvtss_sd(LoadDouble(r.a), LoadFloat(r.b)));
            if (in.pp == 3) return NXEMU_AOT_FLOAT(_mm_cvtsd_ss(LoadFloat(r.a), LoadDouble(r.b)));
            return nullptr;
        case 0x5B: return in.pp == 2 ? static_cast<FloatFn>(NXEMU_AOT_FLOAT(_mm_cvttps_epi32(LoadFloat(r.b)))) : nullptr;
        case 0x2C:
            if (in.pp == 2 && in.w) return [](FloatRun& r) { r.gpr = static_cast<uint64_t>(_mm_cvttss_si64(LoadFloat(r.b))); };
            if (in.pp == 2) return [](FloatRun& r) { r.gpr = static_cast<uint32_t>(_mm_cvttss_si32(LoadFloat(r.b))); };
            if (in.pp == 3 && in.w) return [](FloatRun& r) { r.gpr = static_cast<uint64_t>(_mm_cvttsd_si64(LoadDouble(r.b))); };
            if (in.pp == 3) return [](FloatRun& r) { r.gpr = static_cast<uint32_t>(_mm_cvttsd_si32(LoadDouble(r.b))); };
            return nullptr;
        case 0x2E: case 0x2F: case 0xC2: return in.Wide() ? &RunCompare<true> : &RunCompare<false>;
        default: return nullptr;
        }
    }
#undef NXEMU_AOT_FLOAT_FORMS
    if (in.map == 3 && in.opcode >= 0x08 && in.opcode <= 0x0B && in.imm < 4) {
#define NXEMU_AOT_ROUND(mode)                                                                                                    \
    {NXEMU_AOT_FLOAT(_mm_round_ps(LoadFloat(r.b), mode)), NXEMU_AOT_FLOAT(_mm_round_pd(LoadDouble(r.b), mode)),                   \
     NXEMU_AOT_FLOAT(_mm_round_ss(LoadFloat(r.a), LoadFloat(r.b), mode)), NXEMU_AOT_FLOAT(_mm_round_sd(LoadDouble(r.a), LoadDouble(r.b), mode))}
        static constexpr FloatFn kRound[4][4] = {NXEMU_AOT_ROUND(0), NXEMU_AOT_ROUND(1), NXEMU_AOT_ROUND(2), NXEMU_AOT_ROUND(3)};
#undef NXEMU_AOT_ROUND
        return kRound[in.imm][in.opcode - 8];
    }
    // Fused, in the forms 213 (a * dst + b) and 231 (a * b + dst): the scalar ones keep the rest of dst
    const int form = in.opcode >> 4, kind = in.opcode & 15;
    if (in.map != 2 || in.pp != 1 || (form != 10 && form != 11) || (kind != 8 && kind != 9 && kind != 12 && kind != 13)) return nullptr;
#define NXEMU_AOT_FUSED(op, y, z)                                                                                       \
    {NXEMU_AOT_FLOAT(_mm_##op##_ps(LoadFloat(r.a), LoadFloat(r.y), LoadFloat(r.z))),                                    \
     NXEMU_AOT_FLOAT(_mm_##op##_pd(LoadDouble(r.a), LoadDouble(r.y), LoadDouble(r.z))),                                 \
     NXEMU_AOT_FLOAT(_mm_move_ss(LoadFloat(r.dst), _mm_##op##_ss(LoadFloat(r.a), LoadFloat(r.y), LoadFloat(r.z)))),     \
     NXEMU_AOT_FLOAT(_mm_move_sd(LoadDouble(r.dst), _mm_##op##_sd(LoadDouble(r.a), LoadDouble(r.y), LoadDouble(r.z))))}
    static constexpr FloatFn kFused[2][2][4] = {{NXEMU_AOT_FUSED(fmadd, dst, b), NXEMU_AOT_FUSED(fmadd, b, dst)},
                                                {NXEMU_AOT_FUSED(fnmadd, dst, b), NXEMU_AOT_FUSED(fnmadd, b, dst)}};
#undef NXEMU_AOT_FUSED
#undef NXEMU_AOT_FLOAT
    return kFused[kind >= 12][form - 10][(kind & 1) * 2 + in.w];
}

// The NaN lanes of an add, sub, mul, div or sqrt as ARM makes them
template <typename T>
void FixFloatNans(FloatRun& run, bool scalar, bool one_operand) {
    for (size_t at = 0; at < (scalar ? sizeof(T) : sizeof(run.dst)); at += sizeof(T)) {
        T a, b, r;
        std::memcpy(&r, run.dst + at, sizeof(T));
        if (!FpHelper::IsNan(r)) continue;
        std::memcpy(&a, (one_operand ? run.b : run.a) + at, sizeof(T));
        std::memcpy(&b, run.b + at, sizeof(T));
        r = FpHelper::ProcessNaNs<T>(a, b, T{}, false);
        std::memcpy(run.dst + at, &r, sizeof(T));
    }
}

// Runs the instruction at Rip, which raised an invalid exception, and steps over it.
// mxcsr: that of the context, with the invalid flag set by the processor. Gets the other flags.
// False, with nothing changed, if it is not one of ours.
template <class Ctx>
bool EmulateFloat(Ctx& ctx, uint32_t& mxcsr) {
    FloatInst in;
    if (!DecodeFloat(ctx, in)) return false;
    FloatRun run;
    std::memcpy(run.dst, &Xmm(ctx, in.reg), 16);
    std::memcpy(run.a, &Xmm(ctx, in.Compare() ? in.reg : in.vvvv), 16);
    if (in.rm >= 0) {
        std::memcpy(run.b, &Xmm(ctx, in.rm), 16);
    } else {
        std::memset(run.b, 0, sizeof(run.b));
        const bool scalar = in.map == 3 ? in.opcode >= 0x0A : in.map == 2 ? (in.opcode & 1) != 0 : in.Compare() || !in.Packed();
        const bool whole = !scalar || (in.map == 1 && in.opcode == 0x5B);
        std::memcpy(run.b, reinterpret_cast<const void*>(static_cast<uintptr_t>(in.address)), whole ? 16 : in.Wide() ? 8 : 4);
    }
    // Through a pointer that the compiler does not know: the operation stays between the changes of MXCSR
    FloatFn volatile const execute = FindFloat(in);
    if (!execute) return false;
    run.predicate = in.imm;
    const uint32_t host = _mm_getcsr();
    _mm_setcsr((mxcsr & ~kMxcsrFlags) | kMxcsrAllMasks);
    execute(run);
    const uint32_t flags = _mm_getcsr() & kMxcsrFlags;
    _mm_setcsr(host);
    if (in.map == 1 && in.opcode == 0xC2 && !in.Packed()) {  // the rest comes from the first source
        const size_t lane = in.Wide() ? 8 : 4;
        std::memcpy(run.dst + lane, run.a + lane, 16 - lane);
    }
    mxcsr |= flags;
    if (in.Compare()) {
        ctx.EFlags = (ctx.EFlags & ~0x8D5u) | run.eflags;
    } else if (in.map == 1 && in.opcode == 0x2C) {
        Gpr(ctx, in.reg) = run.gpr;
    } else {
        const bool arithmetic = in.map == 1 && (in.opcode == 0x58 || in.opcode == 0x59 || in.opcode == 0x5C ||
                                                in.opcode == 0x5E || in.opcode == 0x51);
        if (arithmetic) {
            in.Wide() ? FixFloatNans<uint64_t>(run, !in.Packed(), in.opcode == 0x51)
                      : FixFloatNans<uint32_t>(run, !in.Packed(), in.opcode == 0x51);
        }
        std::memcpy(&Xmm(ctx, in.reg), run.dst, 16);
    }
    ctx.Rip += in.length;
    return true;
}

}  // namespace NxCpu::Aot::Fault

#endif
