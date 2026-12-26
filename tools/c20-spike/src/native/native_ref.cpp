// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Each function does the work of the guest function named above it: same algorithm, same loads and
// stores the guest can see, same results. Inlining, register use and vectorization are the compiler's.
#include "native_ref.h"

#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>

#if defined(_MSC_VER)
#define NOINLINE __declspec(noinline)
#else
#define NOINLINE __attribute__((noinline))
#endif

#ifndef NATIVE_REF_TABLE
#define NATIVE_REF_TABLE TableHost
#endif

#ifdef __clang__  // for its vectors
// External functions, as in the guest image, and one set of names per table
#define WORK_CONCAT(a, b) a##b
#define WORK_NAMESPACE(table) WORK_CONCAT(Work, table)
#define Work WORK_NAMESPACE(NATIVE_REF_TABLE)
#include "workload.inc"
#endif

namespace NativeRef {
namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s16 = std::int16_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

Context g_context;

template <typename T>
T& At(u64 addr) {
    return *reinterpret_cast<T*>(addr);
}
template <typename T>
std::atomic_ref<T> Atomic(u64 addr) {
    return std::atomic_ref<T>(At<T>(addr));
}
NOINLINE void SlowPath() {
    std::abort();
}

template <typename T>
u64 Fold(T v) {
    if constexpr (sizeof(T) == 4) return std::bit_cast<u32>(v);
    else return static_cast<u64>(v);
}

// The loop of the guest driver: resets, arguments, call, fold.
template <int kResets, typename Call>
u64 Loop(u64 count, const Block* ring, u64 mask, Call call) {
    u64 acc = 0, off = 0;
    do {
        const volatile Block& b = *reinterpret_cast<const Block*>(reinterpret_cast<const u8*>(ring) + off);
        for (int i = 0; i < kResets; ++i) *reinterpret_cast<volatile u64*>(b.reset[i].addr) = b.reset[i].value;
        acc = call(b) ^ std::rotr(acc, 7);
        off = (off + sizeof(Block)) & mask;
    } while (--count);
    return acc;
}

// ---- empty call ----
NOINLINE void Null() {
#if defined(_MSC_VER) && !defined(__clang__)
    _ReadWriteBarrier();
#else
    __asm__ volatile("");
#endif
}
u64 RunNull(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto&) { Null(); return u64{0}; });
}

// ---- Odyssey main+97cfd0: Yaz0 decoder fed by pieces ----
struct YazStream {
    u8* dst;
    s32 remain;
    s32 limit;
    u8 mask, flags, first, pad;
    u32 state;
    u16 distance;
    u8 header;
};
NOINLINE s32 YazStreamDecode(YazStream* c, const u8* src, s32 size) {
    if (c->header != 0) {
        s32 i = 0;
        for (;;) {
            if (c->header == 0) {
                if (c->limit > 0 && c->limit < c->remain) c->remain = c->limit;
                size -= i;
                if (size == 0) return c->remain;
                break;
            }
            const u8 step = c->header--;
            if (step >= 13 && step <= 16) {
                static constexpr u8 kMagic[4] = {'0', 'z', 'a', 'Y'};
                if (src[i] != kMagic[step - 13]) return -1;
            } else if (c->header >= 8) {
                c->remain |= static_cast<s32>(u32{src[i]} << ((c->header * 8) & 31));
            }
            ++i;
            if (c->header != 0 && i == size) return -1;
        }
        src += i;
    }
    s32 remain = c->remain;
    u32 state = c->state;
    u8* dst = c->dst;
    u32 distance = c->distance;
    u8 mask = c->mask, flags = c->flags, first = c->first;
    while (remain > 0) {
        if (state != 0) {
            u32 count;
            if (state == 1) {
                distance = (((u32{first} << 8) & 0xF00) | *src) + 1;
                count = first >> 4;
                if (count == 0) {
                    state = 2;
                    if (--size == 0) break;
                    ++src;
                    continue;
                }
                count += 2;
            } else {
                count = u32{*src} + 0x12;
            }
            if (count > static_cast<u32>(remain)) {
                if (c->limit == 0) return -2;
                count = remain & 0xFFFF;
            }
            remain -= static_cast<s32>(count);
            const u8* from = dst - distance;
            do *dst++ = *from++;
            while (--count);
            state = 0;
        } else {
            if (mask == 0) {
                flags = *src++;
                --size;
                mask = 0x80;
                if (size == 0) break;
            }
            const u8 v = *src;
            if (flags & mask) {
                --remain;
                *dst++ = v;
            } else {
                state = 1;
                first = v;
            }
            mask >>= 1;
        }
        if (--size == 0) break;
        ++src;
    }
    c->remain = remain;
    c->state = state;
    c->dst = dst;
    c->distance = static_cast<u16>(distance);
    c->mask = mask;
    c->flags = flags;
    c->first = first;
    if (remain == 0 && static_cast<u32>(size) >= 0x21 && c->limit == 0) return -1;
    return remain;
}
u64 RunYazStream(u64 n, const Block* r, u64 m) {
    return Loop<4>(n, r, m, [](auto& b) {
        return Fold(YazStreamDecode(reinterpret_cast<YazStream*>(b.arg[0]), reinterpret_cast<const u8*>(b.arg[1]), static_cast<s32>(b.arg[2])));
    });
}

// ---- Odyssey main+97dae4: Yaz0 decoder, whole block ----
NOINLINE u32 YazBlockDecode(u8* dst, const u8* src) {
#if defined(_MSC_VER) && !defined(__clang__)
    const u32 size = _byteswap_ulong(*reinterpret_cast<const u32*>(src + 4));
#else
    const u32 size = __builtin_bswap32(*reinterpret_cast<const u32*>(src + 4));
#endif
    src += 16;
    u32 left = size, mask = 0, flags = 0;
    do {
        mask >>= 1;
        if (mask == 0) {
            flags = *src++;
            mask = 0x80;
        }
        if (flags & mask) {
            *dst++ = *src++;
            --left;
            continue;
        }
        const u32 v = (u32{src[0]} << 8) | src[1];
        src += 2;
        const u32 distance = (v & 0xFFF) + 1;
        u32 count = (v >> 12) + 2;
        if (count == 2) count = u32{*src++} + 0x12;
        left -= count;
        do {
            *dst = *(dst - distance);
            ++dst;
        } while (--count);
    } while (left != 0);
    return size;
}
u64 RunYazBlock(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) {
        return Fold(YazBlockDecode(reinterpret_cast<u8*>(b.arg[0]), reinterpret_cast<const u8*>(b.arg[1])));
    });
}

// ---- Odyssey main+58d280: string equality ----
NOINLINE u32 StringEqual(const char* a, const char* b) {
    for (;;) {
        const char c = *a;
        if (c != *b) return 0;
        ++a;
        ++b;
        if (c == 0) return 1;
    }
}
u64 RunStringEqual(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) {
        return Fold(StringEqual(reinterpret_cast<const char*>(b.arg[0]), reinterpret_cast<const char*>(b.arg[1])));
    });
}

// ---- Odyssey main+98bf10: copies rows of texels into a tile ----
struct TileInfo {
    u32 pad;
    u16 offset;
    u16 pad2;
    u8 kind;
    u8 pad3[3];
};
struct TileSet {
    const u64* vtable;
    TileInfo** infos;
    u64 pitch;
};
NOINLINE u8 TilePitch(const TileSet* t, u32) {
    return static_cast<u8>(t->pitch);
}
NOINLINE void TileCopy(const TileSet* t, u8* dst, s32 index, const u32* src, s32 y, s32 rows) {
    const TileInfo& info = (*t->infos)[index];
    const u8 pitch = reinterpret_cast<u8 (*)(const TileSet*, u32)>(t->vtable[3])(t, info.kind);
    if (rows < 1) return;
    const u32 width = At<u8>(0x80f6c90b + u64{info.kind} * 4);
    u32* out = reinterpret_cast<u32*>(dst + info.offset + s64{static_cast<s32>(pitch * static_cast<u32>(y))} * 4);
    s32 row = 0;
    do {
        u32 x = 0;
        do out[x] = src[x];
        while (++x != width);
        src += width;
        out += pitch;
    } while (++row != rows);
}
u64 RunTileCopy(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) {
        TileCopy(reinterpret_cast<const TileSet*>(b.arg[0]), reinterpret_cast<u8*>(b.arg[1]), static_cast<s32>(b.arg[2]),
                 reinterpret_cast<const u32*>(b.arg[3]), static_cast<s32>(b.arg[4]), static_cast<s32>(b.arg[5]));
        return u64{0};
    });
}

// ---- Odyssey main+8ed50c: joint matrices from Euler angles, four angles at a time ----
__m128 Dup(float v) {
    return _mm_set1_ps(v);
}
__m128 Load3(const u8* p) {  // x, y, z, 0
    return _mm_castsi128_ps(_mm_insert_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)), At<s32>(reinterpret_cast<u64>(p) + 8), 2));
}
NOINLINE void JointMatrices(u8* anim, u8* pose) {
    At<u16>(reinterpret_cast<u64>(pose) + 8) |= 2;
    u8* const out = *reinterpret_cast<u8**>(pose + 0x18);
    *reinterpret_cast<u32*>(anim + 0x7c) |= 8;
    const u32 count = *reinterpret_cast<const u16*>(anim + 0x64);
    if (count == 0) return;
    const float* const inv_two_pi = At<const float*>(0x8136fea0);
    const float* const two_pi = At<const float*>(0x8136fea8);
    const float* const half_pi = At<const float*>(0x8136feb0);
    const float* const pi = At<const float*>(0x8136feb8);
    const float* const s = At<const float*>(0x8136fec0);
    const float* const c = At<const float*>(0x8136fec8);
    const __m128 k_inv = Dup(*inv_two_pi), k_two_pi = Dup(*two_pi), k_half = Dup(*half_pi), k_pi = Dup(*pi);
    const __m128 k_nhalf = Dup(-*half_pi), k_npi = Dup(-*pi);
    const __m128 s0 = Dup(-s[0]), s1 = Dup(s[1]), s2 = Dup(-s[2]), s3 = Dup(s[3]), s4 = Dup(-s[4]);
    const __m128 c0 = Dup(-c[0]), c1 = Dup(c[1]), c2 = Dup(-c[2]), c3 = Dup(c[3]), c4 = Dup(-c[4]);
    const __m128 one = Dup(1.0f), minus_one = Dup(-1.0f), zero = _mm_setzero_ps();
    const __m128 k_npnn = _mm_setr_ps(-1.0f, 1.0f, 0.0f, 0.0f), k_pnnn = _mm_setr_ps(1.0f, -1.0f, 0.0f, 0.0f);
    const u8* src = *reinterpret_cast<u8**>(anim + 0x48);
    for (u64 i = 0; i != count; ++i, src += 0x30) {
        const s32 target = (*reinterpret_cast<const s32**>(anim + 0x58))[i];
        if (target < 0) continue;
        u8* const dst = out + u64{static_cast<u32>(target) & 0x7FFF} * 0x60;
        const __m128 scale = Load3(src + 4), move = Load3(src + 0x10);
        u32& head = *reinterpret_cast<u32*>(dst);
        head = (head & ~(0x1Fu << 23)) | (((*reinterpret_cast<const u32*>(src) >> 23) & 0x1F) << 23);
        _mm_storeu_ps(reinterpret_cast<float*>(dst + 0x10), scale);
        _mm_storeu_ps(reinterpret_cast<float*>(dst + 0x50), move);
        const __m128 angle = Load3(src + 0x20);
        __m128 turns = _mm_mul_ps(angle, k_inv);
        turns = _mm_add_ps(turns, _mm_blendv_ps(Dup(-0.5f), Dup(0.5f), _mm_cmpge_ps(turns, zero)));
        turns = _mm_cvtepi32_ps(_mm_cvttps_epi32(turns));
        __m128 x = _mm_fnmadd_ps(turns, k_two_pi, angle);
        const __m128 above = _mm_cmpgt_ps(x, k_half);
        x = _mm_blendv_ps(x, _mm_sub_ps(k_pi, x), above);
        const __m128 below = _mm_cmpgt_ps(k_nhalf, x);
        x = _mm_blendv_ps(x, _mm_sub_ps(k_npi, x), below);
        const __m128 t = _mm_mul_ps(x, x);
        const auto horner = [&](__m128 k0, __m128 k1, __m128 k2, __m128 k3, __m128 k4) {
            __m128 r = _mm_fmadd_ps(t, k0, k1);
            r = _mm_fmadd_ps(t, r, k2);
            r = _mm_fmadd_ps(t, r, k3);
            r = _mm_fmadd_ps(t, r, k4);
            return _mm_fmadd_ps(t, r, one);
        };
        const __m128 sn = _mm_mul_ps(x, horner(s0, s1, s2, s3, s4));
        const __m128 cs = _mm_mul_ps(_mm_blendv_ps(one, minus_one, _mm_or_ps(above, below)), horner(c0, c1, c2, c3, c4));
        const __m128 sy = _mm_shuffle_ps(sn, sn, 0x55), cy = _mm_shuffle_ps(cs, cs, 0x55);
        const __m128 cz_sz = _mm_unpackhi_ps(cs, sn), sz_cz = _mm_unpackhi_ps(sn, cs);  // (cz, sz, ..), (sz, cz, ..)
        // (sy cz, sy sz, cy, 0) and (cy cz, cy sz, -sy, 0)
        const __m128 a = _mm_mul_ps(_mm_movelh_ps(sy, _mm_setr_ps(1.0f, 0.0f, 0.0f, 0.0f)), _mm_movelh_ps(cz_sz, _mm_move_ss(zero, cy)));
        const __m128 b = _mm_mul_ps(_mm_movelh_ps(cy, _mm_setr_ps(-1.0f, 0.0f, 0.0f, 0.0f)), _mm_movelh_ps(cz_sz, _mm_move_ss(zero, sy)));
        const __m128 e = _mm_movelh_ps(sz_cz, zero);
        const __m128 cx = _mm_shuffle_ps(cs, cs, 0), sx = _mm_shuffle_ps(sn, sn, 0);
        _mm_storeu_ps(reinterpret_cast<float*>(dst + 0x20), b);
        _mm_storeu_ps(reinterpret_cast<float*>(dst + 0x30), _mm_add_ps(_mm_mul_ps(_mm_mul_ps(e, cx), k_npnn), _mm_mul_ps(a, sx)));
        _mm_storeu_ps(reinterpret_cast<float*>(dst + 0x40), _mm_add_ps(_mm_mul_ps(_mm_mul_ps(e, sx), k_pnnn), _mm_mul_ps(a, cx)));
    }
}
u64 RunJointMatrices(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) {
        JointMatrices(reinterpret_cast<u8*>(b.arg[0]), reinterpret_cast<u8*>(b.arg[1]));
        return u64{0};
    });
}

// ---- Xenoblade 3 main+124f16c, sdk+3412b0, sdk+34271c: ticks to seconds, through two imports ----
NOINLINE s64 TicksToNanoseconds(void*, s64 ticks) {
    if (ticks > 0x0275254609abe000) return INT64_MAX;
    if (ticks < static_cast<s64>(0xfd8adab9f6542000)) return INT64_MIN;
    const s64 seconds = ticks / 19200000, rest = ticks % 19200000;
    return seconds * 1000000000 + rest * 1000000000 / 19200000;
}
s64 (*volatile g_manager_import)(void*, s64) = &TicksToNanoseconds;
void* volatile g_manager = nullptr;
NOINLINE s64 ConvertToTimeSpan(s64 ticks) {
    return g_manager_import(static_cast<u8*>(g_manager) + 0x3e0, ticks);
}
s64 (*volatile g_ticks_import)(s64) = &ConvertToTimeSpan;
NOINLINE float Seconds(void*, const s64* ticks) {
    return static_cast<float>(g_ticks_import(*ticks)) / 1e9f;
}
u64 RunSeconds(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) { return Fold(Seconds(reinterpret_cast<void*>(b.arg[0]), reinterpret_cast<const s64*>(b.arg[1]))); });
}

// ---- TOTK sdk+14990c, Xenoblade 3 sdk+349ee4: mutex, not contended ----
u32 ThreadHandle() {
    return At<u32>(At<u64>(g_context.tls + 0x1f8) + 0x1b0);
}
NOINLINE void MutexLock(u32* mutex) {
    u32 expected = 0;
    if (!std::atomic_ref(*mutex).compare_exchange_strong(expected, ThreadHandle(), std::memory_order_acq_rel)) SlowPath();
}
u64 RunMutexLock(u64 n, const Block* r, u64 m) {
    return Loop<1>(n, r, m, [](auto& b) { MutexLock(reinterpret_cast<u32*>(b.arg[0])); return u64{0}; });
}
NOINLINE void MutexUnlock(u32* mutex) {
    const u32 self = ThreadHandle();
    u32 value = self;
    if (std::atomic_ref(*mutex).compare_exchange_strong(value, 0, std::memory_order_acq_rel)) value = self;
    if (value & 0x40000000) SlowPath();
}
u64 RunMutexUnlock(u64 n, const Block* r, u64 m) {
    return Loop<1>(n, r, m, [](auto& b) { MutexUnlock(reinterpret_cast<u32*>(b.arg[0])); return u64{0}; });
}

// ---- SMT V sdk+1377dc: resets the lazy slots that point into a module ----
struct RelocTable {
    u8 pad0[0x10];
    const u8* entries;
    u64 pad18;
    u64 base;
    u64 pad28;
    u8 valid;
    u8 pad31[7];
    u64 bytes;
    u8 pad40[0x88];
    u64 stub;
};
NOINLINE void ResetSlots(RelocTable* t, const u64* module) {
    if (!t->valid) SlowPath();
    for (u64 i = 0; i < t->bytes / 24; ++i) {
        const u8* entry = t->entries + i * 24;
        if (*reinterpret_cast<const u32*>(entry + 8) != 0x402) continue;
        u64& slot = At<u64>(*reinterpret_cast<const u64*>(entry) + t->base);
        const u64 value = slot, begin = module[4];
        if (begin <= value && module[0xb8 / 8] + begin > value) slot = t->stub;
    }
}
u64 RunResetSlots(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) {
        ResetSlots(reinterpret_cast<RelocTable*>(b.arg[0]), reinterpret_cast<const u64*>(b.arg[1]));
        return u64{0};
    });
}

// ---- Celeste sdk+4f7a70: memset of the SDK (head and tail stores, then 32 bytes at a time) ----
NOINLINE void SdkMemset(u8* s, u32 value, u64 n) {
    const u8 c = static_cast<u8>(value);
    if (n == 0) return;
    s[0] = s[n - 1] = c;
    if (n <= 2) return;
    s[1] = s[2] = s[n - 2] = s[n - 3] = c;
    if (n <= 6) return;
    s[3] = s[n - 4] = c;
    if (n <= 8) return;
    u64 k = (0 - reinterpret_cast<u64>(s)) & 3;
    s += k;
    n = (n - k) & ~u64{3};
    const u32 c32 = 0x01010101u * c;
    const auto put32 = [&](u64 at) { *reinterpret_cast<u32*>(s + at) = c32; };
    put32(0);
    put32(n - 4);
    if (n <= 8) return;
    put32(4), put32(8), put32(n - 12), put32(n - 8);
    if (n <= 24) return;
    put32(12), put32(16), put32(20), put32(24);
    put32(n - 28), put32(n - 24), put32(n - 20), put32(n - 16);
    k = 24 + (reinterpret_cast<u64>(s) & 4);
    s += k;
    n -= k;
    const u64 c64 = c32 | (u64{c32} << 32);
    for (; n >= 32; n -= 32, s += 32) {
        u64* p = reinterpret_cast<u64*>(s);
        p[0] = p[1] = p[2] = p[3] = c64;
    }
}
u64 RunMemset(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) { SdkMemset(reinterpret_cast<u8*>(b.arg[0]), static_cast<u32>(b.arg[1]), b.arg[2]); return u64{0}; });
}

// ---- Celeste main+2cc9fc0: overlapped windows to 16-bit samples ----
s16 ToSample(float v) {
    if (v < -1.0f) v = -1.0f;
    else if (v >= 1.0f) v = 1.0f;
    return static_cast<s16>(static_cast<s32>(v * 32767.0f));
}
NOINLINE void WindowOverlap(s16* out, const float* a, const float* b, const float* c, const float* d, s32 step, s32 n0, s32 n1, s32 n2, s32 n3) {
    const s64 stride = step;
    for (; n0 > 0; --n0, out += stride) *out = ToSample(*--c);
    for (; n1 > 0; --n1, out += stride) {
        const float t = *--c * *--a;
        *out = ToSample(std::fma(*b++, *d++, t));
    }
    // The guest rewinds c and d as this code does
    for (; n2 > 0; --n2, out += stride) {
        const float x = *--a, y = *c++;
        const float t = *b++ * *--d;
        *out = ToSample(std::fma(y, x, -t));
    }
    for (; n3 > 0; --n3, out += stride) *out = ToSample(-*--d);
}
u64 RunWindowOverlap(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) {
        WindowOverlap(reinterpret_cast<s16*>(b.arg[0]), reinterpret_cast<const float*>(b.arg[1]), reinterpret_cast<const float*>(b.arg[2]),
                      reinterpret_cast<const float*>(b.arg[3]), reinterpret_cast<const float*>(b.arg[4]), static_cast<s32>(b.arg[5]),
                      static_cast<s32>(b.arg[6]), static_cast<s32>(b.arg[7]), static_cast<s32>(g_context.stack_arg[0]),
                      static_cast<s32>(g_context.stack_arg[1]));
        return u64{0};
    });
}

// ---- Rabbids main+862d0: distance field of a glyph ----
struct GlyphJob {
    u32 w, out_w, h, out_h, x0, y0;
    const u8* pixels;
    u32 stride, step, out_stride, out_step;
    u32 radius;
    float margin;
};
NOINLINE void DistanceField(const GlyphJob* p, s32 y, s32 y_end, u8* out) {
    s32 radius = static_cast<s32>(p->radius);
    for (; y != y_end; ++y, out += p->out_stride) {
        s32 row_radius = radius;
        const u32 sy = p->out_w ? (p->h * static_cast<u32>(y) + (p->h >> 1) + p->y0) / p->out_h : 0;
        u8* o = out;
        for (u32 x = 0; x != p->out_w; ++x, o += p->out_step) {
            const u32 sx = (p->w * x + (p->w >> 1) + p->x0) / p->out_w;
            const u32 stride = p->stride, step = p->step;
            const s32 right = static_cast<s32>(p->w) - 1, bottom = static_cast<s32>(p->h) - 1;
            const s32 cx = static_cast<s32>(sx), cy = static_cast<s32>(sy);
            const s32 x1 = cx + radius < right ? cx + radius : right, y1 = radius + cy < bottom ? radius + cy : bottom;
            const s32 y0 = cy - radius > 0 ? cy - radius : 0, x0 = cx - radius > 0 ? cx - radius : 0;
            const u8 pixel = p->pixels[static_cast<u32>(stride * sy + step * sx)];
            const float edge = std::fabs(std::fma(static_cast<float>(pixel), 0.003921569f, -0.5f));
            const bool inside = pixel > 0x7E;
            u32 best = static_cast<u32>(radius * radius);
            if (y0 <= y1 && x0 <= x1) {
                const u8* row = p->pixels + static_cast<u32>(stride * static_cast<u32>(y0)) + static_cast<u32>(step * static_cast<u32>(x0));
                for (s32 yy = y0; yy <= y1; ++yy, row += stride) {
                    const s32 dy = yy - cy;
                    const u8* q = row;
                    for (s32 xx = x0; xx <= x1; ++xx, q += step) {
                        const s32 dx = xx - cx;
                        const u32 d = static_cast<u32>(dx * dx + dy * dy);
                        if (inside == (*q < 0x7F) && d < best) best = d;
                    }
                }
            }
            float v = std::sqrt(static_cast<float>(best)) - edge;
            if (inside) v = -v;
            *o = static_cast<u8>(static_cast<s32>(v * -127.5f / static_cast<float>(p->radius) + 128.0f));
            const s32 next = static_cast<s32>(std::fabs(v) + (0.5f + p->margin));
            radius = static_cast<s32>(p->radius) < next ? static_cast<s32>(p->radius) : next;
            if (x == 0) row_radius = radius;
        }
        radius = row_radius;
    }
}
u64 RunDistanceField(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) {
        DistanceField(reinterpret_cast<const GlyphJob*>(b.arg[0]), static_cast<s32>(b.arg[1]), static_cast<s32>(b.arg[2]), reinterpret_cast<u8*>(b.arg[3]));
        return u64{0};
    });
}

// ---- TOTK main+59b3d0 and main+59b2c0: visibility bits of a list of parts ----
struct Shape {
    u8 pad0[8];
    u8 flags;
    u8 pad9[0x27];
    u32 child_count;
    u32 pad34;
    const u8* children;
};
struct Part {
    u64 pad0;
    const Shape* shape;
    s32 order;
    s16 slot;
    u8 pad16[0x22];
    u32 level;
    u32 flags;
};
static_assert(offsetof(Part, flags) == 0x3c);
struct PartList {
    u8 pad[0x80];
    s32 count;
    u32 pad84;
    Part* parts;
};
u32 Relaxed(u32& v) {
    return std::atomic_ref(v).load(std::memory_order_relaxed);
}
bool ShapeVisible(const Shape* s) {
    u32 on = (s->flags >> 1) & 1;
    for (u32 i = 0; i < s->child_count; ++i) on |= (s->children[i * 40] & 2) >> 1;
    return (on & 1) != 0;
}
NOINLINE void MarkParts(PartList* list) {
    const s32 count = list->count;
    if (count == 0) return;
    Part* const parts = list->parts;
    for (u32 i = 0; i != static_cast<u32>(count); ++i) {
        if (static_cast<s64>(i) + 2 < count) {
            const u64 next = u64{i} + 2;
            _mm_prefetch(reinterpret_cast<const char*>(&list->parts[next < static_cast<u32>(list->count) ? next : 0].shape), _MM_HINT_T0);
        }
        Part& part = parts[static_cast<s32>(i)];
        std::atomic_ref(part.flags).fetch_or(0x4000, std::memory_order_relaxed);
        bool shown = ((Relaxed(part.flags) >> 21) & 1) && part.shape && ShapeVisible(part.shape);
        if (!shown && !((Relaxed(part.flags) >> 12) & 1) && !(part.slot >= 0 && part.order >= 0)) continue;
        if (part.level >= 4) std::atomic_ref(part.flags).fetch_or(0x2000, std::memory_order_relaxed);
        else std::atomic_ref(part.flags).fetch_and(~0x2000u, std::memory_order_relaxed);
    }
}
u64 RunMarkParts(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) { MarkParts(reinterpret_cast<PartList*>(b.arg[0])); return u64{0}; });
}
NOINLINE u32 AnyPartDirty(PartList* list) {
    const s32 count = list->count;
    if (count == 0) return 0;
    Part* const parts = list->parts;
    for (u32 i = 0; i != static_cast<u32>(count); ++i) {
        if (static_cast<s64>(i) + 2 < count) {
            const u64 next = u64{i} + 2;
            _mm_prefetch(reinterpret_cast<const char*>(&parts[next < static_cast<u32>(count) ? next : 0].shape), _MM_HINT_T0);
        }
        Part& part = parts[static_cast<s32>(i)];
        bool shown = ((Relaxed(part.flags) >> 21) & 1) && part.shape && ShapeVisible(part.shape);
        if (!shown && !((Relaxed(part.flags) >> 12) & 1)) {
            shown = part.slot >= 0 && part.order >= 0;
            const u32 flags = Relaxed(part.flags);
            if (!shown && !((flags >> 16) & 1)) continue;
        }
        if ((Relaxed(part.flags) >> 13) & 1) return 1;
        if ((Relaxed(part.flags) >> 15) & 1) return 1;
    }
    return 0;
}
u64 RunAnyPartDirty(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) { return Fold(AnyPartDirty(reinterpret_cast<PartList*>(b.arg[0]))); });
}

// ---- TOTK sdk+13efa0: reads the head of a queue under a spin lock ----
struct Queue {
    const u64* items;
    u32 pad8;
    u32 size;
    s32 head;
    u32 pad14;
    u32 lock;
};
NOINLINE u32 QueuePeek(u64* out, Queue* q) {
    u16& depth = At<u16>(g_context.tls + 0x100);
    const u16 before = depth;
    _mm_prefetch(reinterpret_cast<const char*>(&q->lock), _MM_HINT_T0);
    depth = static_cast<u16>(before + 1);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    u32 expected = 0;
    if (!std::atomic_ref(q->lock).compare_exchange_strong(expected, 1, std::memory_order_acquire)) SlowPath();
    const u32 size = q->size;
    if (size != 0) *out = q->items[q->head];
    std::atomic_ref(q->lock).store(0, std::memory_order_release);
    if (--depth == 0 && At<u16>(g_context.tls + 0x102) != 0) SlowPath();
    return size != 0;
}
u64 RunQueuePeek(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) { return Fold(QueuePeek(reinterpret_cast<u64*>(b.arg[0]), reinterpret_cast<Queue*>(b.arg[1]))); });
}

// ---- TOTK sdk+5b23c0: memcpy of the SDK, same size classes and same loops ----
__m128i Q(const u8* p) {
    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
}
void Put(u8* p, __m128i v) {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(p), v);
}
template <typename T>
void CopyEnds(u8* d, const u8* s, u64 n) {
    const T a = *reinterpret_cast<const T*>(s), b = *reinterpret_cast<const T*>(s + n - sizeof(T));
    *reinterpret_cast<T*>(d) = a;
    *reinterpret_cast<T*>(d + n - sizeof(T)) = b;
}
NOINLINE void SdkMemcpy(u8* d, const u8* s, u64 n) {
    const u8* const s_end = s + n;
    u8* const d_end = d + n;
    if (n <= 128) {
        if (n <= 32) {
            if (n >= 16) {
                const __m128i a = Q(s), b = Q(s_end - 16);
                Put(d, a), Put(d_end - 16, b);
            } else if (n & 8) CopyEnds<u64>(d, s, n);
            else if (n & 4) CopyEnds<u32>(d, s, n);
            else if (n) {
                const u8 a = s[0], b = s[n >> 1], c = s_end[-1];
                d[0] = a, d[n >> 1] = b, d_end[-1] = c;
            }
            return;
        }
        const __m128i a = Q(s), b = Q(s + 16), y = Q(s_end - 32), z = Q(s_end - 16);
        if (n > 64) {
            const __m128i c = Q(s + 32), e = Q(s + 48);
            if (n > 96) {
                const __m128i w = Q(s_end - 64), x = Q(s_end - 48);
                Put(d_end - 64, w), Put(d_end - 48, x);
            }
            Put(d + 32, c), Put(d + 48, e);
        }
        Put(d, a), Put(d + 16, b), Put(d_end - 32, y), Put(d_end - 16, z);
        return;
    }
    const u64 gap = static_cast<u64>(d - s);
    if (gap == 0) return;
    if (gap >= n) {
        const __m128i head = Q(s);
        const u64 skew = reinterpret_cast<u64>(d) & 15;
        u8* out = d - skew;
        s -= skew;
        __m128i a = Q(s + 16);
        Put(d, head);
        __m128i b = Q(s + 32), c = Q(s + 48), e = Q(s + 64);
        s += 64;
        s64 left = static_cast<s64>(n + skew - 0x90);
        for (; left > 0; left -= 64) {
            Put(out + 16, a), a = Q(s + 16);
            Put(out + 32, b), b = Q(s + 32);
            Put(out + 48, c), c = Q(s + 48);
            Put(out + 64, e), e = Q(s + 64);
            out += 64, s += 64;
        }
        const __m128i w = Q(s_end - 64), x = Q(s_end - 48), y = Q(s_end - 32), z = Q(s_end - 16);
        Put(out + 16, a), Put(out + 32, b), Put(out + 48, c), Put(out + 64, e);
        Put(d_end - 64, w), Put(d_end - 48, x), Put(d_end - 32, y), Put(d_end - 16, z);
        return;
    }
    const __m128i tail = Q(s_end - 16);
    const u64 skew = reinterpret_cast<u64>(d_end) & 15;
    const u8* from = s_end - skew;
    u8* out = d_end - skew;
    __m128i a = Q(from - 16);
    Put(d_end - 16, tail);
    __m128i b = Q(from - 32), c = Q(from - 48), e = Q(from - 64);
    from -= 64;
    s64 left = static_cast<s64>(n - skew - 128);
    for (; left > 0; left -= 64) {
        Put(out - 16, a), a = Q(from - 16);
        Put(out - 32, b), b = Q(from - 32);
        Put(out - 48, c), c = Q(from - 48);
        Put(out - 64, e), e = Q(from - 64);
        out -= 64, from -= 64;
    }
    const __m128i w = Q(s + 48), x = Q(s + 32), y = Q(s + 16), z = Q(s);
    Put(out - 16, a), Put(out - 32, b), Put(out - 48, c), Put(out - 64, e);
    Put(d + 48, w), Put(d + 32, x), Put(d + 16, y), Put(d, z);
}
u64 RunMemcpy(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) { SdkMemcpy(reinterpret_cast<u8*>(b.arg[0]), reinterpret_cast<const u8*>(b.arg[1]), b.arg[2]); return u64{0}; });
}

// ---- TOTK sdk+4edca0: NVN command that binds vertex attributes ----
struct CommandBuffer {
    u32* cursor;
    u32* end;
};
NOINLINE void BindAttributes(CommandBuffer* cmd, s32 count, const s32* pairs) {
    u32* p = cmd->cursor;
    if (p + 0x40 > cmd->end) SlowPath();
    u32 i = 0;
    if (count >= 1) {
        for (; i != static_cast<u32>(count); ++i) {
            const u32 method = 0x1c00 + 16 * i;
            const u32 stride = static_cast<u32>(pairs[2 * i]), divisor = static_cast<u32>(pairs[2 * i + 1]);
            const u32 index = (i + 0x620) & 0x3fffffff;
            p[0] = 0x90000000 | ((stride & 0xfff) << 16) | (method >> 2);
            if (divisor == 0) {
                p[1] = 0x80000000 | index;
                p += 2;
            } else {
                p[2] = 0x20010000 | ((method + 0xc) >> 2);
                p[3] = divisor;
                p[1] = 0x80010000 | index;
                p += 4;
            }
        }
    }
    for (; i < 16; ++i) *p++ = 0x80000000 | (((0x1c00 + 16 * i) >> 2) & 0x3fffffff);
    cmd->cursor = p;
}
u64 RunBindAttributes(u64 n, const Block* r, u64 m) {
    return Loop<1>(n, r, m, [](auto& b) {
        BindAttributes(reinterpret_cast<CommandBuffer*>(b.arg[0]), static_cast<s32>(b.arg[1]), reinterpret_cast<const s32*>(b.arg[2]));
        return u64{0};
    });
}

// ---- TOTK main+593060: scene node update, matrix product and a virtual call per child ----
struct Node;
struct NodeParams {
    u64 pad0;
    const u8* root;
    u64 pad10;
    float alpha;
    u8 pad1c, force, keep_hidden, inherit;
};
using NodeUpdate = void (*)(Node*, void*, NodeParams*, u32);
struct Node {
    const u64* vtable;
    u8* next;  // links point at this field
    u8* prev;
    u8* parent;
    u8* child_next;  // sentinel at +0x20
    u8* child_first;
    u8 pad30[0x28];
    u8 flags, alpha, world_alpha, pad5b, state, pad5d[5], extra;
    u8 pad63[0xd];
    __m128 world[3];
    const float* local;
};
static_assert(offsetof(Node, flags) == 0x58 && offsetof(Node, extra) == 0x62 && offsetof(Node, world) == 0x70 && offsetof(Node, local) == 0xa0);
NOINLINE void SceneNodeUpdate(Node* n, void* a, NodeParams* p, u32 changed) {
    u8 flags = n->flags;
    const auto hidden = [&] { n->flags = ((changed & 1) ? flags | 0x10 : flags) & 0x7f; };
    if (((flags & 1) | p->force) == 0) return hidden();
    const u8 alpha = (n->parent && p->inherit) ? static_cast<u8>(static_cast<s32>(p->alpha * static_cast<float>(n->alpha))) : n->alpha;
    n->world_alpha = alpha;
    if (alpha == 0 && (flags & 2) && !p->keep_hidden) return hidden();
    u32 moved = 1;
    if (!(flags & 0x40)) {
        if (flags & 0x20) {
            const float* m = reinterpret_cast<const float*>(n->parent ? n->parent + 0x70 : p->root);
            const __m128 l0 = _mm_loadu_ps(n->local), l1 = _mm_loadu_ps(n->local + 4), l2 = _mm_loadu_ps(n->local + 8);
            __m128 row[3];
            for (int i = 0; i < 3; ++i) {
                const __m128 v = _mm_loadu_ps(m + 4 * i);
                __m128 t = _mm_mul_ps(l0, _mm_shuffle_ps(v, v, 0x00));
                t = _mm_fmadd_ps(l1, _mm_shuffle_ps(v, v, 0x55), t);
                t = _mm_fmadd_ps(l2, _mm_shuffle_ps(v, v, 0xAA), t);
                row[i] = _mm_add_ps(_mm_blend_ps(_mm_setzero_ps(), v, 8), t);
            }
            for (int i = 0; i < 3; ++i) _mm_storeu_ps(reinterpret_cast<float*>(&n->world[i]), row[i]);
        } else if (((changed | (flags >> 4)) & 1) != 0) {
            SlowPath();
        } else {
            moved = 0;
        }
    }
    u8* const end = reinterpret_cast<u8*>(&n->child_next);
    const auto children = [&] {
        for (u8* link = n->child_first; link != end;) {
            Node* child = reinterpret_cast<Node*>(link - 8);
            reinterpret_cast<NodeUpdate>(child->vtable[0xd0 / 8])(child, a, p, moved);
            link = child->prev;
        }
    };
    if ((flags & 2) && n->alpha != 0xff) {
        const float before = p->alpha;
        const u8 inherit = p->inherit;
        p->inherit = 1;
        p->alpha = before * static_cast<float>(n->alpha) * 0.003921569f;
        children();
        p->alpha = before;
        p->inherit = inherit;
    } else {
        children();
    }
    if (n->extra & 2) SlowPath();
    n->flags |= 0x80;
    n->state |= 0x10;
}
u64 RunSceneNode(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) {
        SceneNodeUpdate(reinterpret_cast<Node*>(b.arg[0]), reinterpret_cast<void*>(b.arg[1]), reinterpret_cast<NodeParams*>(b.arg[2]), static_cast<u32>(b.arg[3]));
        return u64{0};
    });
}

// ---- TOTK main+36733c: reads a vertex attribute of any format ----
struct Format {
    u8 bits[4];
    u8 component[4];
    u8 size, count;
    u8 pad[10];
};
struct Attribute {
    u8 pad0[0x28];
    u64 offset;
    u8 pad30[0x10];
    const u8* buffer;
    u8 pad48[0xc8];
    u32 format, stride;
};
NOINLINE void FetchAttribute(const Attribute* a, u32* out, u32 component, u32 index) {
    const Format* const formats = reinterpret_cast<const Format*>(u64{0x82d57b78});
    const u32 first = a->format;
    const u8 size = formats[first].size;
    u64 base = 0;
    if (a->buffer) {
        const u8* storage = *reinterpret_cast<const u8* const*>(a->buffer + 0x10);
        if (storage) base = *reinterpret_cast<const u64*>(storage + 0x100);
    }
    const u8* data = base ? reinterpret_cast<const u8*>(a->offset + u32{size * component + a->stride * index} + base) : nullptr;
    u32 small = 0;
    const u32* p = reinterpret_cast<const u32*>(data);
    if (size == 2) {
        small = (u32{data[1]} << 24) | (u32{data[0]} << 16);
        p = &small;
    } else if (size == 1) {
        small = u32{data[0]} << 24;
        p = &small;
    }
    u32 shift = 0;
    const auto store = [&](u32 to, u32 v) { out[to < 3 ? to : 3] = v; };
    if (first == 0) {
        out[0] = 0;
    } else {
        const Format& f = formats[first];
        const u32 bits = f.bits[f.component[0]];
        store(f.component[0], *p >> ((0 - bits) & 31));
        shift = bits;
        if (shift == 32) ++p, shift = 0;
    }
    for (u32 k = 1; k < 3; ++k) {
        const Format& f = formats[a->format];
        if (f.count <= k) {
            out[k] = 0;
            continue;
        }
        const u32 bits = f.bits[f.component[k]];
        store(f.component[k], (*p << (shift & 31)) >> ((0 - bits) & 31));
        shift += bits;
        if (shift == 32) ++p, shift = 0;
    }
    const Format& f = formats[a->format];
    if (f.count <= 3) {
        out[3] = 0;
        return;
    }
    store(f.component[3], (*p << (shift & 31)) >> ((0 - u32{f.bits[f.component[3]]}) & 31));
}
u64 RunFetchAttribute(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) {
        FetchAttribute(reinterpret_cast<const Attribute*>(b.arg[0]), reinterpret_cast<u32*>(b.arg[1]), static_cast<u32>(b.arg[2]), static_cast<u32>(b.arg[3]));
        return u64{0};
    });
}

// ---- TOTK sdk+5a99d0: tangent kernel of the SDK libm ----
NOINLINE float TanKernel(double x, s32 even) {
    const double z = x * x;
    const double r = std::fma(z, 0x1.362b9bf971bcdp-7, 0x1.85dadfcecf44ep-9);
    const double t = std::fma(z, 0x1.112fd38999f72p-3, 0x1.5554d3418c99fp-2);
    const double u = std::fma(z, 0x1.91df3908c33cep-6, 0x1.b54c91d865afep-5);
    const double s = z * x, w = z * z;
    const double head = std::fma(s, t, x);
    const double tail = std::fma(w, r, u);
    const double v = std::fma(s * w, tail, head);
    return static_cast<float>(even == 0 ? v : -1.0 / v);
}
u64 RunTanKernel(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) { return Fold(TanKernel(b.farg[0], static_cast<s32>(b.arg[0]))); });
}

// ---- SMT V main+936770: fast loop of inflate (zlib, inffast.c; the checks on bad data are kept) ----
struct InflateCode {
    u8 op, bits;
    u16 val;
};
struct InflateState {
    s32 mode;
    u8 pad0[0x30];
    u32 wsize, whave, wnext;
    const u8* window;
    u64 hold;
    u32 bits;
    u8 pad1[0xc];
    const InflateCode* lencode;
    const InflateCode* distcode;
    u32 lenbits, distbits;
    u8 pad2[0x1be0 - 0x78];
    s32 sane;
};
static_assert(offsetof(InflateState, window) == 0x40 && offsetof(InflateState, lencode) == 0x60 && offsetof(InflateState, sane) == 0x1be0);
struct InflateStream {
    const u8* next_in;
    u32 avail_in;
    u64 total_in;
    u8* next_out;
    u32 avail_out;
    u64 total_out;
    const char* msg;
    InflateState* state;
};
static_assert(offsetof(InflateStream, next_out) == 0x18 && offsetof(InflateStream, state) == 0x38);
NOINLINE void InflateFast(InflateStream* strm, u32 start) {
    InflateState* const state = strm->state;
    const u8* in = strm->next_in;
    const u8* const last = in + (strm->avail_in - 5);
    u8* out = strm->next_out;
    u8* const beg = out - (start - strm->avail_out);
    u8* const end = out + (strm->avail_out - 257);
    const u32 wsize = state->wsize, whave = state->whave, wnext = state->wnext;
    const u8* const window = state->window;
    u64 hold = state->hold;
    u32 bits = state->bits;
    const InflateCode* const lcode = state->lencode;
    const InflateCode* const dcode = state->distcode;
    const u32 lmask = (1u << state->lenbits) - 1, dmask = (1u << state->distbits) - 1;
    const auto bad = [&](const char* msg) { strm->msg = msg, state->mode = 29; };
    const auto byte = [&] { hold += static_cast<u64>(*in++) << bits, bits += 8; };
    const auto drop = [&](u32 n) { hold >>= n, bits -= n; };
    const auto copy = [&](const u8*& from, u32 n) {
        do *out++ = *from++;
        while (--n);
    };
    do {
        if (bits < 15) byte(), byte();
        InflateCode here = lcode[hold & lmask];
        for (;;) {
            drop(here.bits);
            if (here.op == 0 || here.op & 16 || here.op & 64) break;
            here = lcode[here.val + (hold & ((1u << here.op) - 1))];
        }
        u32 op = here.op;
        if (op == 0) {
            *out++ = static_cast<u8>(here.val);
        } else if (op & 16) {
            u32 len = here.val;
            op &= 15;
            if (op) {
                if (bits < op) byte();
                len += static_cast<u32>(hold) & ((1u << op) - 1);
                drop(op);
            }
            if (bits < 15) byte(), byte();
            here = dcode[hold & dmask];
            for (;;) {
                drop(here.bits);
                if (here.op & 16 || here.op & 64) break;
                here = dcode[here.val + (hold & ((1u << here.op) - 1))];
            }
            op = here.op;
            if (!(op & 16)) {
                bad("invalid distance code");
                break;
            }
            op &= 15;
            if (bits < op) {
                byte();
                if (bits < op) byte();
            }
            const u32 dist = here.val + (static_cast<u32>(hold) & ((1u << op) - 1));
            drop(op);
            const u8* from;
            op = static_cast<u32>(out - beg);
            if (dist > op) {
                op = dist - op;
                if (op > whave && state->sane) {
                    bad("invalid distance too far back");
                    break;
                }
                from = window;
                if (wnext == 0) {
                    from += wsize - op;
                    if (op < len) len -= op, copy(from, op), from = out - dist;
                } else if (wnext < op) {
                    from += wsize + wnext - op;
                    op -= wnext;
                    if (op < len) {
                        len -= op, copy(from, op), from = window;
                        if (wnext < len) len -= wnext, copy(from, wnext), from = out - dist;
                    }
                } else {
                    from += wnext - op;
                    if (op < len) len -= op, copy(from, op), from = out - dist;
                }
                for (; len > 2; len -= 3) *out++ = *from++, *out++ = *from++, *out++ = *from++;
            } else {
                from = out - dist;
                do {
                    *out++ = *from++, *out++ = *from++, *out++ = *from++;
                    len -= 3;
                } while (len > 2);
            }
            if (len) {
                *out++ = *from++;
                if (len > 1) *out++ = *from++;
            }
        } else if (op & 32) {
            state->mode = 11;
            break;
        } else {
            bad("invalid literal/length code");
            break;
        }
    } while (in < last && out < end);
    const u32 unused = bits >> 3;
    in -= unused;
    bits -= unused << 3;
    hold &= (1u << bits) - 1;
    strm->next_in = in;
    strm->next_out = out;
    strm->avail_in = static_cast<u32>(5 + (last - in));
    strm->avail_out = static_cast<u32>(257 + (end - out));
    state->hold = hold;
    state->bits = bits;
}
u64 RunInflateFast(u64 n, const Block* r, u64 m) {
    return Loop<6>(n, r, m, [](auto& b) { InflateFast(reinterpret_cast<InflateStream*>(b.arg[0]), static_cast<u32>(b.arg[1])); return u64{0}; });
}

// ---- SMT V main+933a18: checksum of zlib (adler32.c) ----
NOINLINE u64 Adler32(u64 adler, const u8* buf, u32 len) {
    constexpr u32 kBase = 65521, kMax = 5552;
    u64 sum = (adler >> 16) & 0xffff;
    adler &= 0xffff;
    if (len == 1) {
        adler += *buf;
        if (adler >= kBase) adler -= kBase;
        sum += adler;
        if (sum >= kBase) sum -= kBase;
        return adler | sum << 16;
    }
    if (!buf) return 1;
    if (len < 16) {
        while (len--) sum += adler += *buf++;
        if (adler >= kBase) adler -= kBase;
        return adler | (sum % kBase) << 16;
    }
    const auto do16 = [&] {
        for (int i = 0; i < 16; ++i) sum += adler += buf[i];
        buf += 16;
    };
    while (len >= kMax) {
        len -= kMax;
        for (u32 n = kMax / 16; n; --n) do16();
        adler %= kBase;
        sum %= kBase;
    }
    if (len) {
        for (; len >= 16; len -= 16) do16();
        while (len--) sum += adler += *buf++;
        adler %= kBase;
        sum %= kBase;
    }
    return adler | sum << 16;
}
u64 RunAdler32(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) { return Adler32(b.arg[0], reinterpret_cast<const u8*>(b.arg[1]), static_cast<u32>(b.arg[2])); });
}

// ---- SMT V main+6b7a50: blocks of a video frame, 8 bytes wide (they may overlap) ----
NOINLINE void CopyBlocks8(const u8* src, u8* dst, u32, s32 stride, s32 rows) {
    for (; rows > 0; --rows, src += stride, dst += stride) {
        dst[0] = src[0], dst[1] = src[1], dst[2] = src[2], dst[3] = src[3];
        dst[4] = src[4], dst[5] = src[5], dst[6] = src[6], dst[7] = src[7];
    }
}
u64 RunCopyBlocks8(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) {
        CopyBlocks8(reinterpret_cast<const u8*>(b.arg[0]), reinterpret_cast<u8*>(b.arg[1]), 0, static_cast<s32>(b.arg[3]), static_cast<s32>(b.arg[4]));
        return u64{0};
    });
}

// ---- Pokemon Brilliant Diamond (Unity) main+ad8600: LZ4_decompress_safe ----
template <typename T>
T Load(const u8* p) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}
template <typename T>
void Move(u8* d, const u8* s) {
    const T v = Load<T>(s);
    std::memcpy(d, &v, sizeof(T));
}
void WildCopy8(u8* d, const u8* s, const u8* end) {
    do Move<u64>(d, s), d += 8, s += 8;
    while (d < end);
}
NOINLINE s32 Lz4Decode(const u8* const src, u8* const dst, s32 src_size, s32 capacity) {
    static constexpr u32 kInc[8] = {0, 1, 2, 1, 0, 4, 4, 4};
    static constexpr s32 kDec[8] = {0, 0, 0, -1, -4, 1, 2, 3};
    if (!src) return -1;
    if (!capacity) return src_size == 1 && *src == 0 ? 0 : -1;
    if (!src_size) return -1;
    const u8* ip = src;
    const u8* const iend = src + src_size;
    u8* op = dst;
    u8* const oend = dst + capacity;
    const auto error = [&] { return static_cast<s32>(-(ip - src)) - 1; };
    for (;;) {
        const u32 token = *ip++;
        u64 length = token >> 4;
        const u8* match;
        u64 offset;
        if (length != 15 && op <= oend - 32 && ip < iend - 16) {
            Move<__m128i>(op, ip);
            op += length, ip += length;
            offset = Load<u16>(ip), ip += 2;
            match = op - offset;
            length = token & 15;
            if (length != 15 && offset >= 8 && match >= dst) {
                Move<u64>(op, match), Move<u64>(op + 8, match + 8), Move<u16>(op + 16, match + 16);
                op += length + 4;
                continue;
            }
        } else {
            if (length == 15) {
                if (ip >= iend - 15) return error();
                u32 more = 0, s;
                do more += s = *ip++;
                while (ip < iend - 15 && s == 255);
                length += more;
                if (length > ~reinterpret_cast<u64>(op) || length > ~reinterpret_cast<u64>(ip)) return error();
            }
            u8* const cpy = op + length;
            if (cpy > oend - 12 || ip + length > iend - 8) {
                if (ip + length != iend || cpy > oend) return error();
                std::memcpy(op, ip, length);
                return static_cast<s32>(cpy - dst);
            }
            WildCopy8(op, ip, cpy);
            ip += length, op = cpy;
            offset = Load<u16>(ip), ip += 2;
            match = op - offset;
            length = token & 15;
        }
        if (match < dst) return error();
        At<u32>(reinterpret_cast<u64>(op)) = 0;
        if (length == 15) {
            u32 more = 0, s;
            do {
                s = *ip++;
                if (ip > iend - 5) return error();
                more += s;
            } while (s == 255);
            length += more;
            if (length > ~reinterpret_cast<u64>(op)) return error();
        }
        length += 4;
        u8* const cpy = op + length;
        if (offset < 8) {
            op[0] = match[0], op[1] = match[1], op[2] = match[2], op[3] = match[3];
            match += kInc[offset];
            Move<u32>(op + 4, match);
            match -= kDec[offset];
        } else {
            Move<u64>(op, match);
            match += 8;
        }
        op += 8;
        if (cpy > oend - 12) {
            if (cpy > oend - 5) return error();
            if (op < oend - 7) {
                WildCopy8(op, match, oend - 7);
                match += (oend - 7) - op;
                op = oend - 7;
            }
            while (op < cpy) *op++ = *match++;
        } else {
            Move<u64>(op, match);
            if (length > 16) WildCopy8(op + 8, match + 8, cpy);
        }
        op = cpy;
    }
}
u64 RunLz4Decode(u64 n, const Block* r, u64 m) {
    return Loop<0>(n, r, m, [](auto& b) {
        return Fold(Lz4Decode(reinterpret_cast<const u8*>(b.arg[0]), reinterpret_cast<u8*>(b.arg[1]), static_cast<s32>(b.arg[2]), static_cast<s32>(b.arg[3])));
    });
}

#ifdef __clang__
template <Work::u64 (*kRun)(Work::Heap*)>
u64 RunWork(u64 n, const Block* r, u64 m) {
    static Work::Heap heap;
    return Loop<0>(n, r, m, [](auto&) { return kRun(&heap); });
}
#define WORK_ENTRY(name) {#name, &RunWork<&Work::Case##name>, reinterpret_cast<const void*>(&Work::Case##name), nullptr},
#endif

#define ENTRY(name, run, fn) {name, &run, reinterpret_cast<const void*>(&fn), nullptr}
const Entry kEntries[] = {
    ENTRY("null", RunNull, Null),
    ENTRY("yaz_stream", RunYazStream, YazStreamDecode),
    ENTRY("yaz_block", RunYazBlock, YazBlockDecode),
    ENTRY("string_equal", RunStringEqual, StringEqual),
    {"tile_copy", &RunTileCopy, reinterpret_cast<const void*>(&TileCopy), reinterpret_cast<const void*>(&TilePitch)},
    ENTRY("joint_matrices", RunJointMatrices, JointMatrices),
    ENTRY("tick_seconds", RunSeconds, Seconds),
    ENTRY("mutex_lock", RunMutexLock, MutexLock),
    ENTRY("mutex_unlock", RunMutexUnlock, MutexUnlock),
    ENTRY("reset_slots", RunResetSlots, ResetSlots),
    ENTRY("memset", RunMemset, SdkMemset),
    ENTRY("window_overlap", RunWindowOverlap, WindowOverlap),
    ENTRY("distance_field", RunDistanceField, DistanceField),
    ENTRY("mark_parts", RunMarkParts, MarkParts),
    ENTRY("any_part_dirty", RunAnyPartDirty, AnyPartDirty),
    ENTRY("queue_peek", RunQueuePeek, QueuePeek),
    ENTRY("memcpy", RunMemcpy, SdkMemcpy),
    ENTRY("bind_attributes", RunBindAttributes, BindAttributes),
    {"scene_node", &RunSceneNode, reinterpret_cast<const void*>(&SceneNodeUpdate), reinterpret_cast<const void*>(&SceneNodeUpdate)},
    ENTRY("fetch_attribute", RunFetchAttribute, FetchAttribute),
    ENTRY("tan_kernel", RunTanKernel, TanKernel),
    ENTRY("inflate_fast", RunInflateFast, InflateFast),
    ENTRY("adler32", RunAdler32, Adler32),
    ENTRY("copy_blocks8", RunCopyBlocks8, CopyBlocks8),
    ENTRY("lz4_decode", RunLz4Decode, Lz4Decode),
#ifdef __clang__
    WORK_LIST(WORK_ENTRY)
#endif
};

}  // namespace

const Table& NATIVE_REF_TABLE() {
    static const Table table{
#if defined(__clang__)
        "clang " __clang_version__,
#elif defined(_MSC_VER)
        "msvc",
#else
        "gcc " __VERSION__,
#endif
        &g_context, kEntries, sizeof(kEntries) / sizeof(kEntries[0])};
    return table;
}

}  // namespace NativeRef
