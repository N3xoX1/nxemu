// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Compares compiled guest functions with the same functions written in C++, in core cycles.
// Usage: aot-native-bench <corpus dir> [--only name] [--samples N] [--core N] [--csv file] [--dump dir] [--no-cold]
//        [--set games|work|all]
// The corpus holds the code of the games (<game>/map.txt: base, text size, file) and is not shipped.
#include "../harness.h"
#include "../production_tier.h"
#include "inflate_input.h"
#include "native_ref.h"
#include "workload_list.h"
#include "xbyak/xbyak.h"

#include <atomic>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <sstream>
#include <unordered_map>

#include <immintrin.h>
#ifdef _WIN32
#include <intrin.h>
#include <windows.h>
#else
#include <x86intrin.h>
#include <pthread.h>
#include <sched.h>
#endif

#ifndef C20_WORKLOAD
#define C20_WORKLOAD ""  // no clang or no lld
#endif

#ifdef C20_NO_CLANG
const NativeRef::Table& NativeRef::TableClang() {
    return TableHost();
}
const NativeRef::Table& NativeRef::TableScalar() {
    return TableHost();
}
#endif

namespace C20 {
namespace {

using namespace NxCpu::Aot;
using NativeRef::Block;

constexpr u64 kHeap = 0x10000000, kHeapSize = 8u << 20;
constexpr u64 kStack = 0x1F000000, kStackSize = 0x40000, kStackTop = kStack + kStackSize - 0x100;
constexpr u64 kTls = 0x1E000000, kThread = kTls + 0x1000;
constexpr u32 kThreadId = 0x1234;
constexpr u64 kWorkBase = 0x80004000;  // as in workload.ld
constexpr u64 kStubs = 0x800;  // guest helper functions, after the driver
constexpr u64 kHelperGap = 0x40;

enum class Ret { None, W, X, S };

struct Pointer {
    u64 addr;
    u64 guest;
};

struct Input {
    GuestMemory& mem;
    std::vector<Block> ring;
    std::vector<Pointer> native_pointers;  // guest function pointers the native code calls
    u64 heap = kHeap;
    u64 driver = 0;

    u64 Alloc(u64 size, u64 align = 16) {
        heap = (heap + align - 1) & ~(align - 1);
        const u64 at = heap;
        heap += size;
        return at;
    }
    template <typename T>
    void Put(u64 at, T v) {
        std::memcpy(mem.base + at, &v, sizeof(T));
    }
    Block& Add(std::initializer_list<u64> args) {
        Block& b = ring.emplace_back();
        std::memset(&b, 0, sizeof(b));
        std::copy(args.begin(), args.end(), b.arg);
        return b;
    }
    u64 Helper(int index) const { return driver + kStubs + kHelperGap * index; }
};

struct Case {
    const char* name;
    const char* game;
    u64 entry;
    double weight;  // percent of the samples of its game
    int args;
    bool farg;
    int resets;
    Ret ret;
    void (*setup)(Input&);
    std::vector<std::vector<u32>> helpers;  // code of the guest helper functions
};

bool IsWork(const Case& c) {
    return std::strcmp(c.game, "work") == 0;
}

using Rng = std::mt19937_64;

// ---- inputs ------------------------------------------------------------------------------------
// Where branches depend on the data, hundreds of inputs: the branch predictor learns a few of them by
// heart, which a game that unpacks a file once never sees, and how well depends on the address of
// each branch.

std::vector<u8> Text(Rng& rng, size_t size) {  // compresses about as game data does
    static const char* const kWords[] = {"model", "_actor", "/Field/", "texture", "00", "\0\0\0\0", "Bone", "\x3f\x80", "anim", "Mat"};
    std::vector<u8> out;
    while (out.size() < size) {
        if (rng() % 4 == 0) out.push_back(static_cast<u8>(rng()));
        else {
            const char* w = kWords[rng() % 10];
            out.insert(out.end(), w, w + std::max<size_t>(4, std::strlen(w)));
        }
    }
    out.resize(size);
    return out;
}

std::vector<u8> YazPack(const std::vector<u8>& in) {  // the body only, greedy
    std::vector<u8> out;
    size_t at = 0;
    while (at < in.size()) {
        const size_t flag_at = out.size();
        out.push_back(0);
        for (int bit = 7; bit >= 0 && at < in.size(); --bit) {
            size_t best = 0, from = 0;
            for (size_t d = 1; d <= std::min<size_t>(at, 4096); ++d) {
                size_t n = 0;
                while (n < 0x111 && at + n < in.size() && in[at + n] == in[at + n - d]) ++n;
                if (n > best) best = n, from = d;
            }
            if (best < 3) {
                out[flag_at] |= static_cast<u8>(1 << bit);
                out.push_back(in[at++]);
                continue;
            }
            const u32 d = static_cast<u32>(from - 1);
            if (best < 0x12) out.push_back(static_cast<u8>(((best - 2) << 4) | (d >> 8))), out.push_back(static_cast<u8>(d));
            else out.push_back(static_cast<u8>(d >> 8)), out.push_back(static_cast<u8>(d)), out.push_back(static_cast<u8>(best - 0x12));
            at += best;
        }
    }
    return out;
}

u32 BigEndian(u32 v) {
    return v << 24 | (v & 0xFF00) << 8 | (v >> 8 & 0xFF00) | v >> 24;
}

void SetupYaz(Input& in, bool stream) {
    Rng rng(11);
    for (int k = 0; k < 256; ++k) {
        const std::vector<u8> data = Text(rng, 1200 + rng() % 900), packed = YazPack(data);
        const u64 dst = in.Alloc(data.size() + 64), src = in.Alloc(packed.size() + 64);
        std::memcpy(in.mem.base + src + 16, packed.data(), packed.size());
        in.Put<u32>(src + 4, BigEndian(static_cast<u32>(data.size())));
        if (!stream) {
            in.Add({dst, src});
            continue;
        }
        const u64 ctx = in.Alloc(0x20);
        Block& b = in.Add({ctx, src + 16, packed.size()});
        b.reset[0] = {ctx, dst};
        b.reset[1] = {ctx + 8, data.size()};
        b.reset[2] = {ctx + 0x10, 0};
        b.reset[3] = {ctx + 0x18, 0};
    }
}

void SetupStrings(Input& in) {
    Rng rng(12);
    for (int k = 0; k < 256; ++k) {
        const u64 a = in.Alloc(64), b = in.Alloc(64);
        const u32 size = 4 + rng() % 28;
        for (u32 i = 0; i < size; ++i) in.mem.base[a + i] = in.mem.base[b + i] = static_cast<u8>('a' + rng() % 26);
        if (k % 4 != 0) in.mem.base[b + rng() % size] = '#';
        in.Add({a, b});
    }
}

void SetupTile(Input& in) {
    const u64 vtable = in.Alloc(0x40), set = in.Alloc(0x40), infos = in.Alloc(16 * 12), holder = in.Alloc(8);
    in.Put<u64>(set, vtable);
    in.Put<u64>(set + 8, holder);
    in.Put<u64>(set + 16, 64);
    in.Put<u64>(holder, infos);
    in.Put<u64>(vtable + 0x18, in.Helper(0));
    in.native_pointers.push_back({vtable + 0x18, in.Helper(0)});
    const u64 dst = in.Alloc(64 * 4 * 80, 64), src = in.Alloc(4096, 64);
    for (u32 i = 0; i < 1024; ++i) in.Put<u32>(src + 4 * i, i * 0x9E3779B9u);
    static constexpr u8 kKinds[8] = {8, 11, 14, 6, 9, 12, 15, 5};  // 8, 12, 16, 4, 8, 12, 16, 3 texels
    for (u32 k = 0; k < 8; ++k) {
        in.Put<u16>(infos + 12 * k + 4, static_cast<u16>(4 * k));
        in.Put<u8>(infos + 12 * k + 8, kKinds[k]);
        in.Add({set, dst, k, src + 64 * k, 2 + 4 * k, 8 + k % 3});
    }
}

void SetupJoints(Input& in) {
    Rng rng(13);
    const auto real = [&](float lo, float hi) { return lo + (hi - lo) * static_cast<float>(rng() % 65536) / 65536.0f; };
    static constexpr float kSin[5] = {2.3889859e-08f, 2.7525562e-06f, 0.00019840874f, 0.0083333310f, 0.16666667f};
    static constexpr float kCos[5] = {2.6051615e-07f, 2.4760495e-05f, 0.0013888378f, 0.041666638f, 0.5f};
    const u64 k = in.Alloc(16), s = in.Alloc(20), c = in.Alloc(20);
    const float pi[4] = {0.15915494f, 6.2831853f, 1.5707964f, 3.1415927f};
    for (int i = 0; i < 4; ++i) in.Put(k + 4 * i, pi[i]), in.Put<u64>(0x8136fea0 + 8 * i, k + 4 * i);
    for (int i = 0; i < 5; ++i) in.Put(s + 4 * i, kSin[i]), in.Put(c + 4 * i, kCos[i]);
    in.Put<u64>(0x8136fec0, s);
    in.Put<u64>(0x8136fec8, c);
    constexpr u32 kJoints = 24;
    const u64 anim = in.Alloc(0x80), pose = in.Alloc(0x20), src = in.Alloc(0x30 * kJoints + 16), index = in.Alloc(4 * kJoints), out = in.Alloc(0x60 * kJoints);
    in.Put<u16>(anim + 0x64, kJoints);
    in.Put<u64>(anim + 0x48, src);
    in.Put<u64>(anim + 0x58, index);
    in.Put<u64>(pose + 0x18, out);
    for (u32 i = 0; i < kJoints; ++i) {
        in.Put<u32>(src + 0x30 * i, static_cast<u32>(rng()));
        for (u32 j = 1; j < 11; ++j) in.Put(src + 0x30 * i + 4 * j, real(-7.0f, 7.0f));
        in.Put<u32>(index + 4 * i, i % 7 == 3 ? 0xFFFFFFFFu : (i * 5) % kJoints);
    }
    in.Add({anim, pose});
}

void SetupSeconds(Input& in) {
    Rng rng(14);
    in.Put<u64>(0x81b4a820, 0x82d4a2b0);  // the import, then the one it jumps to
    in.Put<u64>(0x8368f350, 0x82d4b71c);
    in.Put<u64>(0x83696ad0, kHeap);
    for (int k = 0; k < 16; ++k) {
        const u64 at = in.Alloc(8);
        in.Put<u64>(at, rng() >> (20 + k % 16));
        in.Add({0, at});
    }
}

void SetupThread(Input& in) {
    in.Put<u64>(kTls + 0x1f8, kThread);
    in.Put<u32>(kThread + 0x1b0, kThreadId);
}

void SetupMutex(Input& in, u32 before) {
    SetupThread(in);
    for (int k = 0; k < 8; ++k) {
        const u64 m = in.Alloc(8, 64);
        in.Add({m}).reset[0] = {m, before};
    }
}

void SetupSlots(Input& in) {
    Rng rng(15);
    constexpr u64 kEntries = 200;
    const u64 table = in.Alloc(0x100), module = in.Alloc(0x100), entries = in.Alloc(24 * kEntries), slots = in.Alloc(8 * kEntries);
    in.Put<u64>(table + 0x10, entries);
    in.Put<u64>(table + 0x20, slots);
    in.Put<u8>(table + 0x30, 1);
    in.Put<u64>(table + 0x38, 24 * kEntries);
    in.Put<u64>(table + 0xc8, 0x1000);
    in.Put<u64>(module + 0x20, 0x90000000);
    in.Put<u64>(module + 0xb8, 0x100000);
    for (u64 i = 0; i < kEntries; ++i) {
        in.Put<u64>(entries + 24 * i, 8 * i);
        in.Put<u32>(entries + 24 * i + 8, i % 16 == 5 ? 0x401 : 0x402);
        in.Put<u64>(slots + 8 * i, 0x8F000000 + rng() % 0x2000000);
    }
    in.Add({table, module});
}

void SetupMemset(Input& in) {
    static constexpr u64 kSizes[16] = {24, 64, 40, 256, 8, 96, 512, 32, 48, 128, 16, 72, 1024, 56, 80, 200};
    Rng rng(18);
    const u64 at = in.Alloc(2048, 64);
    for (int i = 0; i < 1024; ++i) {
        const u64 k = rng() % 16;
        in.Add({at + 8 * (k % 3), k % 5 == 0 ? 0xFFu : 0u, kSizes[k]});
    }
}

void SetupWindow(Input& in) {
    Rng rng(16);
    constexpr u32 kN = 32;
    u64 v[4];
    for (u64& p : v) {
        p = in.Alloc(4 * 256);
        for (u32 i = 0; i < 256; ++i) in.Put(p + 4 * i, -1.3f + 2.6f * static_cast<float>(rng() % 4096) / 4096.0f);
    }
    const u64 out = in.Alloc(4 * 4 * kN + 64);
    in.Put<u64>(kStackTop, kN);
    in.Put<u64>(kStackTop + 8, kN / 2);
    in.Add({out, v[0] + 512, v[1], v[2] + 512, v[3] + 512, 2, kN / 2, kN});
}

void SetupGlyph(Input& in) {
    in.Put<u64>(0x87be40f0, in.Helper(0));
    in.Put<u64>(0x87be3fd0, in.Helper(1));
    constexpr u32 kSize = 48;
    const u64 pixels = in.Alloc(kSize * kSize), out = in.Alloc(16 * 16), job = in.Alloc(0x40);
    for (u32 y = 0; y < kSize; ++y) {
        for (u32 x = 0; x < kSize; ++x) {
            const float dx = static_cast<float>(x) - 23.5f, dy = static_cast<float>(y) - 20.0f, d = std::sqrt(dx * dx + dy * dy * 1.4f);
            in.mem.base[pixels + y * kSize + x] = static_cast<u8>(std::clamp((std::fabs(d - 13.0f) - 3.0f) * -90.0f + 127.0f, 0.0f, 255.0f));
        }
    }
    const u32 words[6] = {kSize, 16, kSize, 16, 0, 0};
    for (int i = 0; i < 6; ++i) in.Put<u32>(job + 4 * i, words[i]);
    in.Put<u64>(job + 0x18, pixels);
    const u32 rest[5] = {kSize, 1, 16, 1, 6};
    for (int i = 0; i < 5; ++i) in.Put<u32>(job + 0x20 + 4 * i, rest[i]);
    in.Put(job + 0x34, 3.0f);
    in.Add({job, 0, 16, out});
}

void SetupParts(Input& in, bool scan) {
    Rng rng(17);
    for (int k = 0; k < 1024; ++k) {
        const u32 count = 8 + 6 * (k % 4);
        const u64 list = in.Alloc(0x90), parts = in.Alloc(64 * count, 64);
        in.Put<u32>(list + 0x80, count);
        in.Put<u64>(list + 0x88, parts);
        for (u32 i = 0; i < count; ++i) {
            const u64 p = parts + 64 * i;
            const u32 kind = rng() % 8;
            if (kind < 5) {
                const u32 children = rng() % 3;
                const u64 shape = in.Alloc(0x40), child = in.Alloc(40 * children + 8);
                in.Put<u8>(shape + 8, kind == 0 ? 2 : 0);
                in.Put<u32>(shape + 0x30, children);
                in.Put<u64>(shape + 0x38, child);
                for (u32 c = 0; c < children; ++c) in.Put<u8>(child + 40 * c, static_cast<u8>(rng() & 3));
                in.Put<u64>(p + 8, shape);
            }
            in.Put<u32>(p + 0x10, rng() % 6 == 0 ? 0x80000000u : 5u);
            in.Put<u16>(p + 0x14, rng() % 4 == 0 ? 0xFFFF : 3);
            in.Put<u32>(p + 0x38, rng() % 8);
            u32 flags = (kind < 5 ? 1u << 21 : 0) | (rng() % 8 == 0 ? 1u << 12 : 0);
            if (scan && rng() % 4 == 0) flags |= 1u << 16;
            in.Put<u32>(p + 0x3c, flags);
        }
        in.Add({list});
    }
}

void SetupQueue(Input& in) {
    SetupThread(in);
    for (int k = 0; k < 4; ++k) {
        const u64 q = in.Alloc(0x20, 64), items = in.Alloc(64), out = in.Alloc(8);
        in.Put<u64>(q, items);
        in.Put<u32>(q + 0xc, k == 3 ? 0 : 5);
        in.Put<u32>(q + 0x10, k);
        in.Put<u64>(items + 8 * k, 0x1111 * (k + 1));
        in.Add({out, q});
    }
}

void SetupMemcpy(Input& in) {
    static constexpr u64 kSizes[16] = {16, 48, 12, 64, 24, 100, 8, 256, 32, 4, 80, 700, 40, 20, 128, 2048};
    Rng rng(19);
    const u64 src = in.Alloc(4096, 64), dst = in.Alloc(4096, 64);
    for (u64 i = 0; i < 4096; ++i) in.mem.base[src + i] = static_cast<u8>(i * 7);
    for (int i = 0; i < 1024; ++i) {
        const u64 k = rng() % 16;
        in.Add({dst + k % 3 * 8, src + k % 4 * 4, kSizes[k]});
    }
}

void SetupAttributes(Input& in) {
    for (int k = 0; k < 4; ++k) {
        const u64 cmd = in.Alloc(0x20), out = in.Alloc(0x200), pairs = in.Alloc(16 * 8);
        in.Put<u64>(cmd + 8, out + 0x200);
        for (u32 i = 0; i < 16; ++i) in.Put<u32>(pairs + 8 * i, 16 + 4 * i), in.Put<u32>(pairs + 8 * i + 4, i % 5 == 3 ? 1 : 0);
        in.Add({cmd, u64(2 + 3 * k), pairs}).reset[0] = {cmd, out};
    }
}

void SetupScene(Input& in) {
    constexpr u64 kUpdate = 0x80599060;
    const u64 vtable = in.Alloc(0x100);
    in.Put<u64>(vtable + 0xd0, kUpdate);
    in.native_pointers.push_back({vtable + 0xd0, kUpdate});
    const auto matrix = [&](u64 at, float s) {
        for (int i = 0; i < 12; ++i) in.Put(at + 4 * i, (i % 5 == 0 ? 1.0f : 0.0f) * s + 0.01f * static_cast<float>(i));
    };
    const u64 params = in.Alloc(0x40), parent = in.Alloc(0x100);
    in.Put<u8>(params + 0x1d, 1);
    in.Put(params + 0x18, 1.0f);
    matrix(parent + 0x70, 1.0f);
    in.Put<u64>(params + 8, parent);
    const auto node = [&](u64 up, u8 flags) {
        const u64 o = in.Alloc(0x100), local = in.Alloc(0x40);
        in.Put<u64>(o, vtable);
        in.Put<u64>(o + 0x18, up);
        in.Put<u64>(o + 0x20, o + 0x20);
        in.Put<u64>(o + 0x28, o + 0x20);
        in.Put<u8>(o + 0x58, flags);
        in.Put<u8>(o + 0x59, 0x80);
        matrix(local, 1.5f);
        in.Put<u64>(o + 0xa0, local);
        return o;
    };
    const u64 root = node(parent, 0x22);
    u64 link = root + 0x28;
    for (int i = 0; i < 8; ++i) {
        const u64 child = node(root, 0x20);
        in.Put<u64>(link, child + 8);
        link = child + 0x10;
    }
    in.Put<u64>(link, root + 0x20);
    in.Add({root, in.Alloc(0x40), params, 0});
}

void SetupFetch(Input& in) {
    static constexpr u32 kFormats[8] = {46, 29, 37, 34, 42, 24, 18, 14};
    for (u32 k = 0; k < 8; ++k) {
        const u64 attribute = in.Alloc(0x120), buffer = in.Alloc(0x20), storage = in.Alloc(0x110), data = in.Alloc(512), out = in.Alloc(16);
        in.Put<u64>(attribute + 0x28, 16);
        in.Put<u64>(attribute + 0x40, buffer);
        in.Put<u64>(buffer + 0x10, storage);
        in.Put<u64>(storage + 0x100, data);
        in.Put<u32>(attribute + 0x110, kFormats[k]);
        in.Put<u32>(attribute + 0x114, 32);
        for (u32 i = 0; i < 128; ++i) in.Put<u32>(data + 4 * i, i * 0x9E3779B9u);
        in.Add({attribute, out, 0, k});
    }
}

void SetupTan(Input& in) {
    for (int k = 0; k < 16; ++k) in.Add({u64(k % 4 == 1)}).farg[0] = -0.75 + 0.09 * k;
}

void SetupAdler(Input& in) {
    Rng rng(21);
    const std::vector<u8> data = Text(rng, 0x4000);
    const u64 at = in.Alloc(data.size(), 64);
    std::memcpy(in.mem.base + at, data.data(), data.size());
    for (int k = 0; k < 64; ++k) in.Add({1, at + rng() % 0x1000, 200 + rng() % 0x2000});
}

void SetupInflate(Input& in) {
    Rng rng(22);
    const std::unique_ptr<InflateInput> made = std::make_unique<InflateInput>();
    for (int k = 0; k < 128;) {
        const std::vector<u8> data = Text(rng, 1500 + rng() % 2500);
        std::vector<u8> packed(8192);
        if (!MakeInflateInput(data.data(), static_cast<unsigned>(data.size()), packed.data(), static_cast<unsigned>(packed.size()), made.get())) continue;
        ++k;
        const u64 strm = in.Alloc(0x70), state = in.Alloc(0x1c00), src = in.Alloc(made->size + 16), codes = in.Alloc(sizeof(made->codes));
        const u64 room = data.size() + 300, dst = in.Alloc(room);
        std::memcpy(in.mem.base + src, packed.data(), made->size);
        std::memcpy(in.mem.base + codes, made->codes, sizeof(made->codes));
        in.Put<u64>(strm + 0x38, state);
        in.Put<u64>(state + 0x60, codes);
        in.Put<u64>(state + 0x68, codes + 4 * made->distance_table);
        in.Put<u32>(state + 0x70, made->length_bits);
        in.Put<u32>(state + 0x74, made->distance_bits);
        // The fast loop stops 5 bytes before the end: a game has the checksum there, and then other data
        const u64 left = made->size - made->consumed + 12;
        Block& b = in.Add({strm, room});
        b.reset[0] = {strm, src + made->consumed};
        b.reset[1] = {strm + 8, left};
        b.reset[2] = {strm + 0x18, dst};
        b.reset[3] = {strm + 0x20, room};
        b.reset[4] = {state + 0x48, made->hold};
        b.reset[5] = {state + 0x50, made->bits};
    }
}

void SetupBlocks8(Input& in) {
    Rng rng(23);
    const u64 src = in.Alloc(0x4000, 64), dst = in.Alloc(0x4000, 64);
    for (u64 i = 0; i < 0x4000; i += 8) in.Put<u64>(src + i, rng());
    for (int k = 0; k < 64; ++k) in.Add({src + rng() % 0x2000, dst + 8 * (rng() % 0x400), 0, 64u << (k % 2), k % 3 == 0 ? 16u : 8u});
}

std::vector<u8> Lz4Pack(const std::vector<u8>& in) {
    std::vector<u8> out;
    const auto length = [&](size_t n) {
        for (; n >= 255; n -= 255) out.push_back(255);
        out.push_back(static_cast<u8>(n));
    };
    size_t at = 0, literal = 0;
    while (at + 12 < in.size()) {
        size_t best = 0, from = 0;
        for (size_t d = 1; d <= std::min<size_t>(at, 4096); ++d) {
            size_t n = 0;
            while (at + n + 5 < in.size() && in[at + n] == in[at + n - d]) ++n;
            if (n > best) best = n, from = d;
        }
        if (best < 4) {
            ++at;
            continue;
        }
        const size_t count = at - literal, more = best - 4;
        out.push_back(static_cast<u8>(std::min<size_t>(count, 15) << 4 | std::min<size_t>(more, 15)));
        if (count >= 15) length(count - 15);
        out.insert(out.end(), in.begin() + literal, in.begin() + at);
        out.push_back(static_cast<u8>(from));
        out.push_back(static_cast<u8>(from >> 8));
        if (more >= 15) length(more - 15);
        literal = at += best;
    }
    const size_t count = in.size() - literal;
    out.push_back(static_cast<u8>(std::min<size_t>(count, 15) << 4));
    if (count >= 15) length(count - 15);
    out.insert(out.end(), in.begin() + literal, in.end());
    return out;
}

void SetupLz4(Input& in) {
    Rng rng(24);
    in.Put<u64>(0x848dc068, in.Helper(0));  // the import of memcpy, for the last literals
    for (int k = 0; k < 128; ++k) {
        const std::vector<u8> data = Text(rng, 1500 + rng() % 2500), packed = Lz4Pack(data);
        const u64 src = in.Alloc(packed.size()), dst = in.Alloc(data.size());
        std::memcpy(in.mem.base + src, packed.data(), packed.size());
        in.Add({src, dst, packed.size(), data.size()});
    }
}

#define WORK_X(name) #name,
constexpr const char* kWork[] = {WORK_LIST(WORK_X)};

const std::vector<Case>& Cases() {
    // Weight: share of the function in the samples of its game (aot-profiles, hot.txt for TOTK)
    static const std::vector<u32> kRet{0xD65F03C0};
    static const std::vector<Case> cases{
        {"null", "totk", 0, 0, 0, false, 0, Ret::None, [](Input& in) { in.Add({}); }, {kRet}},
        {"yaz_stream", "odyssey", 0x80980fd0, 10.1, 3, false, 4, Ret::W, [](Input& in) { SetupYaz(in, true); }, {}},
        {"yaz_block", "odyssey", 0x80981ae4, 5.8, 2, false, 0, Ret::W, [](Input& in) { SetupYaz(in, false); }, {}},
        {"string_equal", "odyssey", 0x80591280, 2.0, 2, false, 0, Ret::W, SetupStrings, {}},
        {"tile_copy", "odyssey", 0x8098ff10, 3.2, 6, false, 0, Ret::None, SetupTile, {{0x39404000, 0xD65F03C0}}},  // ldrb w0, [x0, #16]
        {"joint_matrices", "odyssey", 0x808f150c, 0.8, 2, false, 0, Ret::None, SetupJoints, {}},
        {"tick_seconds", "xc3", 0x8125316c, 19.6, 2, false, 0, Ret::S, SetupSeconds, {}},
        {"mutex_lock", "xc3", 0x82d52e04, 9.6, 1, false, 1, Ret::None, [](Input& in) { SetupMutex(in, 0); }, {}},
        {"mutex_unlock", "xc3", 0x82d52ee4, 10.1, 1, false, 1, Ret::None, [](Input& in) { SetupMutex(in, kThreadId); }, {}},
        {"reset_slots", "smtv", 0x88b997dc, 5.6, 2, false, 0, Ret::None, SetupSlots, {}},
        {"memset", "celeste", 0x855dda70, 6.5, 3, false, 0, Ret::None, SetupMemset, {}},
        {"window_overlap", "celeste", 0x82ccdfc0, 2.3, 8, false, 0, Ret::None, SetupWindow, {}},
        {"distance_field", "rabbids", 0x8008a2d0, 4.1, 4, false, 0, Ret::None, SetupGlyph, {{0x1E20C000, 0xD65F03C0}, {0x1E21C000, 0xD65F03C0}}},  // fabs, fsqrt
        {"mark_parts", "totk", 0x805a13d0, 1.8, 1, false, 0, Ret::None, [](Input& in) { SetupParts(in, false); }, {}},
        {"any_part_dirty", "totk", 0x805a12c0, 0.7, 1, false, 0, Ret::W, [](Input& in) { SetupParts(in, true); }, {}},
        {"queue_peek", "totk", 0x84290fa0, 0.6, 2, false, 0, Ret::W, SetupQueue, {}},
        {"memcpy", "totk", 0x847043c0, 1.7, 3, false, 0, Ret::None, SetupMemcpy, {}},
        {"bind_attributes", "totk", 0x8463fca0, 0.3, 3, false, 1, Ret::None, SetupAttributes, {}},
        {"scene_node", "totk", 0x80599060, 0.5, 4, false, 0, Ret::None, SetupScene, {}},
        {"fetch_attribute", "totk", 0x8036d33c, 1.5, 4, false, 0, Ret::None, SetupFetch, {}},
        {"tan_kernel", "totk", 0x846fb9d0, 2.3, 1, true, 0, Ret::S, SetupTan, {}},
        // Unreal: zlib is in all twelve games looked at
        {"inflate_fast", "smtv", 0x8093a770, 2.1, 2, false, 6, Ret::None, SetupInflate, {}},
        {"adler32", "smtv", 0x80937a18, 0.5, 3, false, 0, Ret::X, SetupAdler, {}},
        {"copy_blocks8", "smtv", 0x806bba50, 0.5, 5, false, 0, Ret::None, SetupBlocks8, {}},
        // Unity: no profile of such a game yet, the weight is a guess
        {"lz4_decode", "bdsp", 0x80adc600, 1.0, 4, false, 0, Ret::W, SetupLz4,
         {{0xB40000A2, 0x38401423, 0x38001403, 0xF1000442, 0x54FFFFA1, 0xD65F03C0}}},  // byte by byte
    };
    return cases;
}

// workload.inc: the entry is a place in the table at the start of the image
std::vector<Case> WorkCases() {
    std::vector<Case> out;
    for (const char* name : kWork) {
        out.push_back({name, "work", kWorkBase + 8 * out.size(), 1.0, 1, false, 0, Ret::X, [](Input& in) { in.Add({in.Alloc(0x40000, 64)}); }, {}});
    }
    return out;
}

// ---- guest side --------------------------------------------------------------------------------

struct Module {
    u64 base, text;
    std::string file;
};

std::vector<Module> ReadMap(const std::filesystem::path& dir) {
    std::vector<Module> out;
    if (dir.filename() == "work") {
        std::error_code ec;
        if (const u64 size = std::filesystem::file_size(C20_WORKLOAD, ec); !ec) out.push_back({kWorkBase, size, C20_WORKLOAD});
        return out;
    }
    std::ifstream f(dir / "map.txt");
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream s(line);
        Module m;
        if (s >> std::hex >> m.base >> m.text >> m.file) out.push_back(m);
    }
    return out;
}

// x19 calls left, x25 folded results, x26 ring, x27 offset, x28 block
std::vector<u32> Driver(const Case& c, u64 at, u64 target, size_t ring, u64& after_call) {
    std::vector<u32> code;
    const auto ldp = [](int a, int b, int n, int imm) { return 0xA9400000u | (u32(imm / 8) << 15) | (u32(b) << 10) | (u32(n) << 5) | u32(a); };
    code.push_back(0x8B1B035C);  // add x28, x26, x27
    for (int i = 0; i < c.resets; ++i) {
        code.push_back(ldp(16, 17, 28, 64 + 16 * i));
        code.push_back(0xF9000211);  // str x17, [x16]
    }
    for (int i = 0; i < c.args; i += 2) code.push_back(ldp(i, i + 1, 28, 8 * i));
    if (c.farg) code.push_back(0xFD400000u | u32(offsetof(Block, farg) / 8) << 10 | 28 << 5);  // ldr d0, [x28, #farg]
    const u64 pc = at + 4 * code.size();
    after_call = pc + 4;
    code.push_back(0x94000000u | (u32((target - pc) >> 2) & 0x3FFFFFF));
    if (c.ret == Ret::S) code.push_back(0x1E260000);       // fmov w0, s0
    else if (c.ret == Ret::W) code.push_back(0x2A0003E0);  // mov w0, w0
    else if (c.ret == Ret::None) code.push_back(0xAA1F03E0);
    code.push_back(0xCAC00000u | 25 << 16 | 7 << 10 | 25);  // eor x25, x0, x25, ror #7
    code.push_back(0x91000000u | 256 << 10 | 27 << 5 | 27);
    const int bits = std::countr_zero(ring);
    code.push_back(bits ? 0x92400000u | 56 << 16 | u32(bits - 1) << 10 | 27 << 5 | 27 : 0xAA1F03FB);
    code.push_back(0xF1000673);  // subs x19, x19, #1
    code.push_back(0x54000001u | ((u32(-s32(code.size())) & 0x7FFFF) << 5));
    code.push_back(0xD4000001);  // svc #0
    return code;
}

struct Prepared {
    const Case* c;
    std::vector<Module> modules;
    std::vector<Pointer> native_pointers;
    u64 driver = 0, ring = 0, mask = 0, target = 0;
    u64 after_call = 0;  // return address of the call in the driver
};

bool Prepare(const Case& c, const std::filesystem::path& corpus, GuestMemory& mem, Prepared& p) {
    p.c = &c;
    p.modules = ReadMap(corpus / c.game);
    if (p.modules.empty()) return false;
    if (!mem.Commit(kHeap, kHeapSize) || !mem.Commit(kStack, kStackSize) || !mem.Commit(kTls, 0x4000)) return false;
    // A BL reaches 128 MiB: below the images, or above the ones that end far away
    p.driver = c.entry > 0x86000000 ? 0x8F000000 : 0x7F000000;
    if (!mem.Commit(p.driver, 0x1000)) return false;
    for (const Module& m : p.modules) {
        const std::filesystem::path file = corpus / c.game / m.file;
        if (!mem.Commit(m.base, std::filesystem::file_size(file)) || !mem.LoadFile(file.string(), m.base)) return false;
    }
    Input in{mem};
    in.driver = p.driver;
    for (size_t i = 0; i < c.helpers.size(); ++i) {
        for (size_t k = 0; k < c.helpers[i].size(); ++k) mem.Write32(in.Helper(int(i)) + 4 * k, c.helpers[i][k]);
    }
    c.setup(in);
    if (!std::has_single_bit(in.ring.size())) return false;
    p.native_pointers = in.native_pointers;
    p.ring = in.Alloc(sizeof(Block) * in.ring.size(), 4096);
    std::memcpy(mem.base + p.ring, in.ring.data(), sizeof(Block) * in.ring.size());
    p.mask = sizeof(Block) * in.ring.size() - 1 & ~u64{sizeof(Block) - 1};
    p.target = !c.entry ? in.Helper(0) : IsWork(c) ? *reinterpret_cast<const u64*>(mem.base + c.entry) : c.entry;
    const std::vector<u32> code = Driver(c, p.driver, p.target, in.ring.size(), p.after_call);
    for (size_t i = 0; i < code.size(); ++i) mem.Write32(p.driver + 4 * i, code[i]);
    return in.heap < kHeap + kHeapSize;
}

GuestState StartState(const Prepared& p, u64 count, GuestMemory& mem) {
    GuestState st{};
    st.pc = p.driver;
    st.sp = kStackTop;
    st.x[19] = count;
    st.x[26] = p.ring;
    st.tpidrro = kTls;
    st.write_track_map = reinterpret_cast<u64>(mem.write_track.data());
    st.wt_l2_offset = kWriteTrackL2;
    st.wt_l1_offset = kWriteTrackL1;
    st.wt_pages = kPages;
    return st;
}

// ---- the timed loop ----------------------------------------------------------------------------

// Calls the compiled function as compiled code does, from a loop as light as the native one. Timed from
// the guest driver, a short function would pay for the guest state that loop keeps.
class Caller : public Xbyak::CodeGenerator {
public:
    Caller(const Prepared& p, const u8* target) : CodeGenerator(4096) {
        using namespace Xbyak::util;
        const Case& c = *p.c;
        const Xbyak::Reg64 pinned[4] = {rbx, rbp, rsi, rdi};
        const auto state = [this](size_t offset) { return qword[r15 + static_cast<int>(offset)]; };
        const auto x = [&](int n) { return state(offsetof(GuestState, x) + 8 * n); };
        // Only x19 (r8) and d8 (xmm11) survive a call: calls left and offset in the ring, folded results
        sub(rsp, 24);
        mov(rax, p.ring);
        mov(qword[rsp], rax);
        mov(rax, reinterpret_cast<u64>(target));
        mov(qword[rsp + 8], rax);
        shl(r8, 32);
        or_(r8, x(27));
        vmovq(xmm11, x(25));
        Xbyak::Label again, lost;
        align(32);
        L(again);
        mov(eax, r8d);
        add(rax, qword[rsp]);
        for (int i = 0; i < c.resets; ++i) {
            mov(rcx, qword[r14 + rax + 64 + 16 * i]);
            mov(rdx, qword[r14 + rax + 72 + 16 * i]);
            mov(qword[r14 + rcx], rdx);
        }
        for (int i = 0; i < c.args; ++i) {
            if (i < 4) {
                mov(pinned[i], qword[r14 + rax + 8 * i]);
            } else {
                mov(rcx, qword[r14 + rax + 8 * i]);
                mov(x(i), rcx);
            }
        }
        if (c.farg) vmovsd(xmm12, qword[r14 + rax + static_cast<int>(offsetof(Block, farg))]);
        mov(r13d, static_cast<u32>(p.after_call));
        call(qword[rsp + 8]);
        mov(ecx, static_cast<u32>(p.after_call));
        cmp(rax, rcx);
        jne(lost, T_NEAR);
        vmovq(rcx, xmm11);
        rorx(rcx, rcx, 7);
        if (c.ret == Ret::S) vmovd(eax, xmm12);
        else if (c.ret == Ret::W) mov(eax, ebx);
        else if (c.ret == Ret::None) xor_(eax, eax);
        else mov(rax, rbx);
        xor_(rax, rcx);
        vmovq(xmm11, rax);
        lea(ecx, ptr[r8 + sizeof(Block)]);
        and_(ecx, static_cast<u32>(p.mask));
        shr(r8, 32);
        dec(r8);
        mov(rax, r8);
        shl(r8, 32);
        or_(r8, rcx);
        test(rax, rax);
        jnz(again, T_NEAR);
        vmovq(x(25), xmm11);
        mov(state(offsetof(GuestState, pc)), 0);
        L(lost);  // pc still holds the driver: Run fails
        xor_(eax, eax);
        add(rsp, 24);
        ret();
    }
    bool Run(ProductionTier& tier, GuestState& st) const {
        tier.Execute(st, getCode(), 64);
        return st.pc == 0;
    }
};

class Engine {
public:
    using Code = ProductionTier::Code;

    Engine(const Prepared& p, GuestMemory& mem, const ProductionTier::Options& options) : m_mem(mem), m_tier(mem, options) {
        for (const Module& m : p.modules) m_tier.AddModule(m.base, m.text, true);
        m_tier.AddModule(p.driver, 0x1000);
    }

    // Compiles what the first runs miss, as the core loop does. False when a pc never compiles.
    bool Warm(const Prepared& p, const std::function<void()>& restore) {
        for (int round = 0; round < 40 && m_tier.Ready(); ++round) {
            restore();
            GuestState st = StartState(p, 64, m_mem);
            if (Run(p, st)) return true;
            if (!m_tier.Entry(st.pc)) {
                std::printf("  no native code for %llx (exit %u)\n", (unsigned long long)st.pc, st.exit);
                return false;
            }
        }
        return false;
    }
    // One entry to the final SVC. Otherwise st.pc is the pc without native code.
    bool Run(const Prepared&, GuestState& st) {
        const u8* entry = m_tier.Tier().Lookup(st.pc);
        if (!entry) return false;
        const u64 next = m_tier.Execute(st, entry, 64);
        if (st.exit == AotExitSvc) return st.x[19] == 0;
        if (st.exit == AotExitNone && next) st.pc = next;
        return false;
    }
    bool Time(const Prepared& p, GuestState& st) {
        if (!m_caller) m_caller = std::make_unique<Caller>(p, m_tier.Entry(p.target));
        return m_caller->Run(m_tier, st);
    }
    void FlushCode() {
        for (const Code& c : Codes()) {
            const u8* host = Start(c);
            for (size_t i = 0; i < c.bytes.size() + 64; i += 64) _mm_clflush(host + i);
        }
    }
    void Dump(const std::string& prefix) const {
        for (const Code& c : Codes()) {
            char name[32];
            std::snprintf(name, sizeof(name), "-%llx.bin", (unsigned long long)c.pc);
            std::ofstream(prefix + name, std::ios::binary).write(reinterpret_cast<const char*>(c.bytes.data()), static_cast<std::streamsize>(c.bytes.size()));
        }
    }
    void SampleTargets() { m_tier.Tier().SampleTargets(); }
    void MarkHot(u64 pc) { m_tier.Tier().MarkHot(pc); }
    const std::vector<Code>& Codes() const { return m_tier.Codes(); }
    const u8* Start(const Code& code) { return m_tier.Tier().Lookup(code.pc) - code.entry_offset; }

private:
    GuestMemory& m_mem;
    ProductionTier m_tier;
    std::unique_ptr<Caller> m_caller;
};

// ---- instructions run --------------------------------------------------------------------------

#ifdef _WIN32
// Counts the instructions `run` executes, one trap for each
class Tracer {
public:
    template <typename F>
    static std::unordered_map<u64, u64> Count(F&& run) {
        s_counts.clear();
        void* const handler = AddVectoredExceptionHandler(1, &Step);
        s_on = true;
        __writeeflags(__readeflags() | kTrapFlag);
        run();
        s_on = false;
        RemoveVectoredExceptionHandler(handler);
        return std::move(s_counts);
    }

private:
    static constexpr u32 kTrapFlag = 0x100;
    static LONG CALLBACK Step(EXCEPTION_POINTERS* e) {
        if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
        ++s_counts[e->ContextRecord->Rip];
        if (s_on) e->ContextRecord->EFlags |= kTrapFlag;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    static inline std::unordered_map<u64, u64> s_counts;
    static inline volatile bool s_on = false;
};
#endif

// ---- measuring ---------------------------------------------------------------------------------

u64 Tsc() {
    unsigned aux;
    const u64 t = __rdtscp(&aux);
    _mm_lfence();
    return t;
}

// TSC ticks per core cycle: a chain of CRC32, 3 cycles each on every x86-64 we target
double TicksPerCycle() {
    static volatile u64 sink = 1;
    u64 x = sink;
    const u64 t0 = Tsc();
    for (int i = 0; i < 1500; ++i) {
        x = _mm_crc32_u64(x, x), x = _mm_crc32_u64(x, x), x = _mm_crc32_u64(x, x), x = _mm_crc32_u64(x, x);
    }
    const u64 t1 = Tsc();
    sink = x;
    return static_cast<double>(t1 - t0) / (1500.0 * 4 * 3);
}

// NaN when the clock moved during the sample. `prepare` runs last before the clock starts.
template <typename F, typename P = void (*)()>
double Cycles(F&& run, P&& prepare = [] {}) {
    const double before = TicksPerCycle();
    prepare();
    const u64 t0 = Tsc();
    run();
    const u64 t1 = Tsc();
    const double after = TicksPerCycle();
    if (std::fabs(before - after) > 0.03 * before) return NAN;
    return static_cast<double>(t1 - t0) * 2 / (before + after);
}

struct Stat {
    double median = 0, low = 0, high = 0;  // 95 % interval of the median
    size_t n = 0;
};
Stat Median(std::vector<double> v) {
    std::erase_if(v, [](double x) { return !std::isfinite(x); });
    if (v.empty()) return {};
    std::sort(v.begin(), v.end());
    const double n = static_cast<double>(v.size()), half = 0.98 * std::sqrt(n);
    const auto at = [&](double i) { return v[static_cast<size_t>(std::clamp(i, 0.0, n - 1))]; };
    return {at(n / 2), at(n / 2 - half), at(n / 2 + half), v.size()};
}

void PinThread(int core) {
#ifdef _WIN32
    SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << core);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#else
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#endif
}

struct Row {
    std::string name;
    double weight = 0;
    Stat aot, aot_aa, native, ratio, ratio_scalar, ratio_host;
    double cold_aot = 0, cold_native = 0;
    size_t code_bytes = 0, guest_insts = 0;
    double compile_ms = 0;
};

struct Args {
    bool strict = false;
    std::filesystem::path corpus;
    std::string only, csv, dump, without, trace, set = "games";
    int samples = 300, core = 6;
    bool cold = true, list = false;
    bool learned = false;  // compile like a second start, which knows where indirect calls go
};

const NativeRef::Entry* Find(const NativeRef::Table& t, const std::string& name) {
    for (size_t i = 0; i < t.count; ++i) {
        if (name == t.entries[i].name) return &t.entries[i];
    }
    return nullptr;
}

int RunCase(const Case& c, const Args& args, Row& row) {
    // Dynarmic runs in the arena of the fuzzer, the other two at the real guest addresses
    Prepared p, ref_p;
    GuestMemory mem, ref_mem;
    if (!ref_mem.Init() || !mem.InitIdentity() || !Prepare(c, args.corpus, mem, p) || !Prepare(c, args.corpus, ref_mem, ref_p)) {
        std::printf("%-16s no corpus or no memory at the guest addresses\n", c.name);
        mem.Release();
        ref_mem.Release();
        return 1;
    }
    struct Cleanup {
        GuestMemory &a, &b;
        ~Cleanup() { a.Release(), b.Release(); }
    } cleanup{mem, ref_mem};
    // Only the small regions change: heap, stack, thread
    const auto capture = [](const GuestMemory& m) {
        std::vector<std::vector<u8>> out;
        for (size_t i = 0; i < 3; ++i) out.emplace_back(m.base + m.regions[i].base, m.base + m.regions[i].base + m.regions[i].size);
        return out;
    };
    const std::vector<std::vector<u8>> clean = capture(mem);
    const std::function<void()> restore = [&] {
        for (size_t i = 0; i < 3; ++i) std::memcpy(mem.base + mem.regions[i].base, clean[i].data(), clean[i].size());
    };
    // Same results: 64 calls on each side
    constexpr u64 kCheckCalls = 64;
    DynarmicRunner dynarmic(ref_mem);
    GuestState want = StartState(ref_p, kCheckCalls, ref_mem);
    if (const std::string e = dynarmic.Run(want); !e.empty()) {
        std::printf("%-16s Dynarmic: %s\n", c.name, e.c_str());
        return 1;
    }
    const std::vector<std::vector<u8>> want_mem = capture(ref_mem);
    // Replaced by a host version, which does not save registers below the stack pointer
    const std::string_view name = c.name;
    const bool replaced = !args.strict && (name == "tick_seconds" || name == "mutex_lock" || name == "mutex_unlock");
    const auto differs = [&](u64 fold, u64 got_sp, bool stack, bool live_stack_only) -> std::string {
        char buf[128];
        if (fold != want.x[25]) {
            std::snprintf(buf, sizeof(buf), "result %llx, not %llx", (unsigned long long)fold, (unsigned long long)want.x[25]);
            return buf;
        }
        if (stack && got_sp != want.sp) {
            std::snprintf(buf, sizeof(buf), "sp %llx, not %llx", (unsigned long long)got_sp, (unsigned long long)want.sp);
            return buf;
        }
        const std::vector<std::vector<u8>> got = capture(mem);
        for (size_t i = 0; i < 3; ++i) {
            if (i == 1 && !stack) continue;
            size_t start = 0;
            if (i == 1 && live_stack_only && got_sp > mem.regions[1].base) {
                start = static_cast<size_t>(std::min<u64>(got[1].size(), got_sp - mem.regions[1].base));
            }
            for (size_t k = start; k < got[i].size(); ++k) {
                if (got[i][k] != want_mem[i][k]) {
                    std::snprintf(buf, sizeof(buf), "memory at %llx", (unsigned long long)(mem.regions[i].base + k));
                    return buf;
                }
            }
        }
        return {};
    };
    ProductionTier::Options options{.recomp = !args.strict, .keep_code = true};
    if (args.learned) {
        std::error_code ec;
        options.cache_dir = std::filesystem::temp_directory_path() / "nxemu_native_bench" / c.name;
        std::filesystem::remove_all(options.cache_dir, ec);
        {
            Engine first(p, mem, options);
            std::atomic<int> rounds{0};
            std::thread sampler([&] {  // at any moment of the runs, like the workers of the emulator
                for (std::minstd_rand rng; rounds < 200; ++rounds) {
                    const std::chrono::steady_clock::time_point until = std::chrono::steady_clock::now() + std::chrono::microseconds(20 + rng() % 200);
                    while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
                    first.SampleTargets();
                }
            });
            while (first.Warm(p, restore) && rounds < 200) {}
            rounds = 200;
            sampler.join();
            first.MarkHot(p.target);
            for (const Engine::Code& code : first.Codes()) {
                if (code.pc != p.driver) first.MarkHot(code.pc);
            }
        }
        // The recipe alone: the code is compiled again, and kept for the measures
        for (const std::filesystem::directory_entry& f : std::filesystem::directory_iterator(options.cache_dir, ec)) {
            if (f.path().extension() != ".nxaotr") std::filesystem::remove_all(f.path(), ec);
        }
    }
    Engine a(p, mem, options);
    options.no_write_marks = args.without == "marks";
    options.no_nan_checks = args.without == "nan";
    Engine b(p, mem, options);
    if (!a.Warm(p, restore) || !b.Warm(p, restore)) {
        std::printf("%-16s does not run natively from end to end\n", c.name);
        return 1;
    }
    restore();
    GuestState got = StartState(p, kCheckCalls, mem);
    if (!a.Run(p, got)) return 1;
    if (const std::string d = differs(got.x[25], got.sp, true, replaced); !d.empty()) {
        std::printf("%-16s AOT differs from Dynarmic: %s\n", c.name, d.c_str());
        return 1;
    }
    // The stack keeps what the callee saved, which is not the same in this loop
    for (Engine* e : {&a, &b}) {
        restore();
        got = StartState(p, kCheckCalls, mem);
        if (std::string d; !e->Time(p, got) || !(d = differs(got.x[25], got.sp, false, replaced)).empty()) {
            std::printf("%-16s the timed loop differs: %s\n", c.name, d.c_str());
            return 1;
        }
    }
    struct Native {
        const NativeRef::Table* table;
        const NativeRef::Entry* entry;
    };
    std::vector<Native> natives;
    for (const NativeRef::Table* t : {&NativeRef::TableClang(), &NativeRef::TableScalar(), &NativeRef::TableHost()}) {
        t->context->tls = kTls;
        std::memcpy(t->context->stack_arg, mem.base + kStackTop, 16);
        natives.push_back({t, Find(*t, c.name)});
        // The workload needs the vectors of clang
        if (!natives.back().entry && IsWork(c)) natives.back() = natives.front();
        if (!natives.back().entry) return 1;
    }
    const Block* ring = reinterpret_cast<const Block*>(p.ring);
    const auto run_native = [&](const Native& n, u64 count) {
        for (const Pointer& q : p.native_pointers) mem.Write64(q.addr, reinterpret_cast<u64>(n.entry->callee));
        return n.entry->run(count, ring, p.mask);
    };
    const auto guest_pointers = [&] {
        for (const Pointer& q : p.native_pointers) mem.Write64(q.addr, q.guest);
    };
    for (const Native& n : natives) {
        restore();
        const u64 fold = run_native(n, kCheckCalls);
        guest_pointers();
        // The native workload has a heap of its own, with native pointers
        if (IsWork(c) && fold == want.x[25]) {
            if (natives.back().entry == n.entry) break;
            continue;
        }
        if (const std::string d = differs(fold, 0, false, false); !d.empty()) {
            std::printf("%-16s native (%s) differs from Dynarmic: %s\n", c.name, n.table->compiler, d.c_str());
            return 1;
        }
    }

    if (!args.dump.empty()) a.Dump((std::filesystem::path(args.dump) / c.name).string());

#ifdef _WIN32
    if (!args.trace.empty()) {
        // name, then for each function of the guest: pc, code, how often each offset ran
        const u64 calls = std::min<u64>(16, p.mask / sizeof(Block) + 1);
        restore();
        guest_pointers();
        if (IsWork(c)) {  // its first call builds the data
            GuestState st = StartState(p, 1, mem);
            a.Time(p, st);
        }
        const std::unordered_map<u64, u64> ours = Tracer::Count([&] {
            GuestState st = StartState(p, calls, mem);
            a.Time(p, st);
        });
        u64 native = 0;
        for (const auto& [rip, n] : Tracer::Count([&] { run_native(natives[0], calls); })) native += n;
        std::ofstream f(std::filesystem::path(args.trace) / (std::string(c.name) + ".trace"));
        f << c.name << ' ' << c.weight << ' ' << calls << ' ' << native << '\n';
        for (const Engine::Code& code : a.Codes()) {
            const u64 start = reinterpret_cast<u64>(a.Start(code));
            f << std::hex << code.pc << ' ' << std::dec << code.guest_insts << ' ' << (code.pc == p.driver) << ' ';
            for (u8 b : code.bytes) f << "0123456789abcdef"[b >> 4] << "0123456789abcdef"[b & 15];
            for (size_t i = 0; i < code.bytes.size(); ++i) {
                if (const std::unordered_map<u64, u64>::const_iterator it = ours.find(start + i); it != ours.end()) f << ' ' << i << ':' << it->second;
            }
            f << '\n';
        }
        std::printf("%-16s traced\n", c.name);
        return 0;
    }
#endif

    // Warm: about 60 us per sample, engines interleaved, order reversed every other round
    restore();
    const auto run_aot = [&](Engine& e, u64 count) {
        GuestState st = StartState(p, count, mem);
        if (!e.Time(p, st)) std::abort();
    };
    const u64 ring_size = p.mask / sizeof(Block) + 1;
    run_aot(a, 4096);
    const double one = Cycles([&] { run_aot(a, 4096); }) / 4096;
    const u64 count = std::max<u64>(1, static_cast<u64>(300000 / (std::isfinite(one) ? one : 1000) / static_cast<double>(ring_size))) * ring_size;
    std::vector<double> va, vn, ratio, ratio_aa, ratio_scalar, ratio_host;
    for (int s = 0; s < args.samples; ++s) {
        double t[5];
        for (int k = 0; k < 5; ++k) {
            const int which = s & 1 ? 4 - k : k;
            if (which < 2) {
                guest_pointers();
                Engine& e = which ? b : a;
                t[which] = Cycles([&] { run_aot(e, count); });
            } else {
                t[which] = Cycles([&] { run_native(natives[which - 2], count); });
            }
            t[which] /= static_cast<double>(count);
        }
        va.push_back(t[0]), vn.push_back(t[2]), ratio_aa.push_back(t[1] / t[0]);
        ratio.push_back(t[0] / t[2]), ratio_scalar.push_back(t[0] / t[3]), ratio_host.push_back(t[0] / t[4]);
    }
    row.name = c.name;
    row.weight = c.weight;
    row.aot = Median(va);
    row.native = Median(vn);
    row.ratio = Median(ratio);
    row.aot_aa = Median(ratio_aa);
    row.ratio_scalar = Median(ratio_scalar);
    row.ratio_host = Median(ratio_host);

    // Cold: one call with the code of the function out of every cache, the data warm
    if (args.cold) {
        std::vector<double> ca, cn;
        for (int s = 0; s < args.samples; ++s) {
            guest_pointers();
            run_aot(a, ring_size);
            ca.push_back(Cycles([&] { run_aot(a, 1); }, [&] {
                a.FlushCode();
                _mm_mfence();
            }));
            run_native(natives[0], ring_size);
            cn.push_back(Cycles([&] { run_native(natives[0], 1); }, [&] {
                const NativeRef::Entry& e = *natives[0].entry;
                for (const void* f : {e.fn, e.callee, reinterpret_cast<const void*>(e.run)}) {
                    for (size_t i = 0; f && i < 4096; i += 64) _mm_clflush(static_cast<const u8*>(f) + i);
                }
                _mm_mfence();
            }));
        }
        guest_pointers();
        row.cold_aot = Median(ca).median;
        row.cold_native = Median(cn).median;
    }
    for (const Engine::Code& code : a.Codes()) {
        if (code.pc == p.driver) continue;
        row.code_bytes += code.bytes.size();
        row.guest_insts += code.guest_insts;
        row.compile_ms += code.ms;
    }
    std::printf("%-16s %5.1f%% | AOT %9.1f  native %9.1f cycles | x%.2f [%.2f %.2f] | scalar x%.2f host x%.2f | A/A %.3f [%.3f %.3f] | %zu insts %zu B %.2f ms", c.name,
                c.weight, row.aot.median, row.native.median, row.ratio.median, row.ratio.low, row.ratio.high, row.ratio_scalar.median, row.ratio_host.median,
                row.aot_aa.median, row.aot_aa.low, row.aot_aa.high, row.guest_insts, row.code_bytes, row.compile_ms);
    if (args.cold) std::printf(" | cold %.0f / %.0f", row.cold_aot, row.cold_native);
    std::printf("\n");
    return 0;
}

}  // namespace
}  // namespace C20

int main(int argc, char** argv) {
    using namespace C20;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) {
        std::fprintf(stderr, "usage: aot-native-bench <corpus dir> [--only name] [--samples N] [--core N] [--csv file] [--dump dir] [--no-cold]\n"
                             "       [--strict]  without the fast versions of memcpy, memset and the like (a setting of the emulator)\n"
                             "       [--without marks|nan]  the second engine (A/A) runs without these checks\n"
                             "       [--trace dir]  count the instructions run instead (Windows)\n");
        return 2;
    }
    Args args;
    args.corpus = argv[1];
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--no-cold") args.cold = false;
        else if (a == "--learned") args.learned = true;
        else if (a == "--strict") args.strict = true;
        else if (a == "--only" && i + 1 < argc) args.only = argv[++i];
        else if (a == "--samples" && i + 1 < argc) args.samples = std::atoi(argv[++i]);
        else if (a == "--core" && i + 1 < argc) args.core = std::atoi(argv[++i]);
        else if (a == "--without" && i + 1 < argc) args.without = argv[++i];
        else if (a == "--dump" && i + 1 < argc) args.dump = argv[++i];
        else if (a == "--trace" && i + 1 < argc) args.trace = argv[++i];
        else if (a == "--set" && i + 1 < argc) args.set = argv[++i];
        else if (a == "--csv" && i + 1 < argc) args.csv = argv[++i];
        else {
            std::fprintf(stderr, "unknown argument %s\n", a.c_str());
            return 2;
        }
    }
    std::printf("native: %s, the same without vectorization (scalar), %s (host)\n", NativeRef::TableClang().compiler, NativeRef::TableHost().compiler);
    PinThread(args.core);
    std::vector<Row> rows;
    int failed = 0;
    Row null_row;
    std::vector<Case> cases = Cases();
    if (args.set == "work") cases.resize(1);
    if (args.set != "games") {
        const std::vector<Case> work = WorkCases();
        cases.insert(cases.end(), work.begin(), work.end());
    }
    for (const Case& c : cases) {
        if (!args.only.empty() && args.only != c.name && c.weight != 0) continue;
        Row row;
        if (RunCase(c, args, row) != 0) ++failed;
        else if (c.weight == 0) null_row = row;
        else rows.push_back(row);
    }
    if (rows.empty()) return 1;
    // Weighted: the time of the profile is AOT time, so the native time is the sum of weight / ratio
    const auto summary = [&](const char* what, auto&& ratio_of) {
        std::vector<double> v;
        double weight = 0, native = 0;
        for (const Row& r : rows) {
            v.push_back(ratio_of(r));
            weight += r.weight;
            native += r.weight / v.back();
        }
        std::sort(v.begin(), v.end());
        const double median = (v[v.size() / 2] + v[(v.size() - 1) / 2]) / 2;
        std::printf("%-28s median x%.2f, weighted by profile x%.2f\n", what, median, weight / native);
    };
    std::printf("\n%zu functions, %d failed\n", rows.size(), failed);
    summary("warm, against clang", [](const Row& r) { return r.ratio.median; });
    summary("warm, against clang scalar", [](const Row& r) { return r.ratio_scalar.median; });
    summary("warm, against host compiler", [](const Row& r) { return r.ratio_host.median; });
    if (args.cold) summary("cold, against clang", [](const Row& r) { return r.cold_aot / r.cold_native; });
    if (!args.csv.empty()) {
        std::ofstream f(args.csv);
        f << "name,weight,aot,native,ratio,ratio_low,ratio_high,ratio_scalar,ratio_host,aa,aa_low,aa_high,insts,bytes,compile_ms,cold_aot,cold_native\n";
        rows.insert(rows.begin(), null_row);
        for (const Row& r : rows) {
            f << r.name << ',' << r.weight << ',' << r.aot.median << ',' << r.native.median << ',' << r.ratio.median << ',' << r.ratio.low << ','
              << r.ratio.high << ',' << r.ratio_scalar.median << ',' << r.ratio_host.median << ',' << r.aot_aa.median << ',' << r.aot_aa.low << ',' << r.aot_aa.high << ','
              << r.guest_insts << ',' << r.code_bytes << ',' << r.compile_ms << ',' << r.cold_aot << ',' << r.cold_native << '\n';
        }
    }
    return failed ? 1 : 0;
}
