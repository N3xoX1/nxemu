// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// End-to-end verification of the production A64 -> x86-64 AOT tier:
//   1. Real ARM64 loop + guest memory load/store + WriteTrackMap (L0/L2/L1)
//   2. Direct call slot fallback stub (AotExitUnsupported) -> background compile -> native patched call
//   3. 2nd-boot ASLR disk cache reload with slot relocations (0 compiles)
#include "aot_compiler.h"
#include "aot_fp_helpers.h"
#include "aot_ir_types.h"
#include "aot_runtime.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif

#ifdef C20_STANDALONE
namespace Dynarmic::Common {
void DumpDisassembledX64(const void*, size_t) {}
std::vector<std::string> DisassembleX64(const void*, size_t) { return {}; }
}  // namespace Dynarmic::Common
#endif

using namespace NxCpu::Aot;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            std::exit(1);                                                                   \
        }                                                                                   \
    } while (0)

namespace {

uint64_t NXEMU_AOT_CALLBACK TestClock(AotGuestState* state, uint32_t num) noexcept {
    if (num != 0x1E) return 0;
    return state->svc_ctx ? *reinterpret_cast<uint64_t*>(state->svc_ctx) : 0x1122334455667788ull;
}

AotModuleKey MakeKey(uint8_t tag) {
    AotModuleKey k;
    for (size_t i = 0; i < k.build_id.size(); ++i) {
        k.build_id[i] = static_cast<uint8_t>(tag ^ (i * 17u));
    }
    k.nso_hash = 0xCAFEBABE00000000ull | tag;
    return k;
}

void WriteU32(std::vector<uint8_t>& mem, uint64_t addr, uint32_t v) {
    std::memcpy(mem.data() + addr, &v, sizeof(v));
}

void WriteU64(std::vector<uint8_t>& mem, uint64_t addr, uint64_t v) {
    std::memcpy(mem.data() + addr, &v, sizeof(v));
}

uint64_t ReadU64(const std::vector<uint8_t>& mem, uint64_t addr) {
    uint64_t v = 0;
    std::memcpy(&v, mem.data() + addr, sizeof(v));
    return v;
}

void LoadTestProgram(std::vector<uint8_t>& mem, uint64_t base) {
    // caller @ base + 0x100: calls callee @ base + 0x200, then adds 100
    const uint32_t caller[] = {
        0xA9BF7BFDu,  // stp x29, x30, [sp, #-16]!
        0x9400003Fu,  // bl +0xFC (-> base + 0x200)
        0x91019000u,  // add x0, x0, #100
        0xA8C17BFDu,  // ldp x29, x30, [sp], #16
        0xD65F03C0u,  // ret
    };
    for (size_t i = 0; i < std::size(caller); ++i) {
        WriteU32(mem, base + 0x100 + i * 4, caller[i]);
    }

    // callee @ base + 0x200: x0 = x0 * 3 + x1
    const uint32_t callee[] = {
        0x8B000400u,  // add x0, x0, x0, lsl #1
        0x8B010000u,  // add x0, x0, x1
        0xD65F03C0u,  // ret
    };
    for (size_t i = 0; i < std::size(callee); ++i) {
        WriteU32(mem, base + 0x200 + i * 4, callee[i]);
    }

    // sum_and_store @ base + 0x300: sum x1 u64s from [x0], store to [x2], return sum in x0
    const uint32_t sum_fn[] = {
        0xD2800003u,  // mov x3, #0
        0xB40000A1u,  // cbz x1, +0x14 (-> +0x18)
        0xF8408404u,  // ldr x4, [x0], #8
        0x8B040063u,  // add x3, x3, x4
        0xF1000421u,  // subs x1, x1, #1
        0x54FFFFA1u,  // b.ne -0x0C (-> +0x08)
        0xF9000043u,  // str x3, [x2]
        0xAA0303E0u,  // mov x0, x3
        0xD65F03C0u,  // ret
    };
    for (size_t i = 0; i < std::size(sum_fn); ++i) {
        WriteU32(mem, base + 0x300 + i * 4, sum_fn[i]);
    }
}

#ifdef _MSC_VER
#define AOT_TEST_NOINLINE __declspec(noinline)
#else
#define AOT_TEST_NOINLINE __attribute__((noinline))
#endif

// Separate compiled functions, each returning to the next PC in X30. Compare
// one host round trip per function with a single bounded native chain.
AOT_TEST_NOINLINE void TestDispatch(const std::filesystem::path& dir) {
    constexpr uint64_t base = 0x100100000ull;
    constexpr int count = 16;
    std::vector<uint8_t> mem(0x20000);
    for (int j = 0; j < count; ++j) {
        WriteU32(mem, 16 * j, 0x910043DEu);     // add x30, x30, #16
        WriteU32(mem, 16 * j + 4, 0x91000400u); // add x0, x0, #1
        WriteU32(mem, 16 * j + 8, 0xD65F03C0u); // ret
    }
    WriteU32(mem, 0x100, 0xD4000841u); // svc #66
    WriteU32(mem, 0x200, 0xA9BF7BFDu); // stp x29, x30, [sp,#-16]!
    WriteU32(mem, 0x204, 0xD63F0060u); // blr x3
    WriteU32(mem, 0x208, 0xA8C17BFDu); // ldp x29, x30, [sp],#16
    WriteU32(mem, 0x20C, 0xD65F03C0u);
    for (uint32_t off : {0x300u, 0x10300u}) {
        WriteU32(mem, off, off == 0x300 ? 0x91000400u : 0x91000800u);
        WriteU32(mem, off + 4, 0xD65F03C0u);
    }
    auto read = [&](uint64_t pc) -> std::optional<uint32_t> {
        if (pc - base > mem.size() - 4) return std::nullopt;
        uint32_t w;
        std::memcpy(&w, mem.data() + (pc - base), 4);
        return w;
    };
    AotCompilerOptions opts = AotCompilerOptions::Recomp();
    opts.preempt_check = opts.fastmem_traps = true;
    BackgroundTierOptions cfg;
    cfg.cache_dir = dir / "dispatch";
    cfg.hot_threshold = 1;
    cfg.worker_threads = 1;
    AotCompiler compiler(opts);
    AotBackgroundTier tier(cfg, compiler.MakeCompileCallback(read, [](uint64_t) { return false; }));
    CHECK(AotCompiler::InstallTrampoline(tier));
    tier.RegisterModule(base, mem.size(), MakeKey(0x42));
    for (int j = 0; j <= count; ++j) tier.LookupOrProfile(base + 16 * j);
    for (uint32_t off : {0x200u, 0x300u, 0x10300u}) tier.LookupOrProfile(base + off);
    tier.WaitIdle();
    CHECK(tier.GetStats().dispatch_entries == count + 4);
    const uint8_t* entry = tier.Lookup(base);
    AotGuestState st{};
    st.x[30] = base;
    CHECK(AotCompiler::Execute(tier, st, mem.data(), entry, count + 1) == 0);
    CHECK(st.x[0] == count && st.exit == AotExitSvc && st.svc_number == 66 && st.pc == base + 0x104);

    for (int chain : {1, count}) {
        constexpr int rounds = 100000;
        st.x[0] = 0;
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        for (int i = 0; i < rounds; ++i) {
            uint64_t pc = st.x[30] = base;
            for (int j = 0; j < count; j += chain) {
                pc = AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(pc), chain);
            }
            CHECK(pc == base + 16 * count);
        }
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
        CHECK(st.x[0] == rounds * count);
        std::printf("chain %d: %.2f ns/function\n", chain, ns / (rounds * count));
    }
    // Same dispatch index, two full PCs. One core must take the collision path.
    auto run = [&](uint64_t off, uint64_t increment, uint64_t sp) {
        AotGuestState state{};
        state.x[3] = base + off;
        state.x[30] = 0x12340000;
        state.sp = sp;
        for (int i = 0; i < 20000; ++i) {
            CHECK(AotCompiler::Execute(tier, state, mem.data(), tier.Lookup(base + 0x200)) == 0x12340000);
            CHECK(state.x[0] == (i + 1) * increment);
        }
    };
    std::thread a(run, 0x300, 1, 0x7000), b(run, 0x10300, 2, 0x8000);
    a.join();
    b.join();
    CHECK(tier.InvalidateRange(base + 0x44, 4) == 1);
    st.x[0] = 0;
    st.x[30] = base;
    CHECK(AotCompiler::Execute(tier, st, mem.data(), entry, count) == base + 0x40);
    CHECK(st.x[0] == 4 && tier.Lookup(base + 0x40) == nullptr);
    std::printf("PASS TestDispatch\n");
}

AOT_TEST_NOINLINE void TestPromotionAndExclusiveSpills(const std::filesystem::path& dir) {
    constexpr uint64_t base = 0x81000000;
    std::vector<uint8_t> mem(0x4000);
    // X9 is defined on every exit and hot in the loop. Its initial value
    // must survive a halt before the first guest instruction.
    WriteU32(mem, 0x1000, 0x6EA24420u); // ushl v0.4s,v1.4s,v2.4s
    WriteU32(mem, 0x1004, 0x4EA49C03u); // mul v3.4s,v0.4s,v4.4s
    WriteU32(mem, 0x1008, 0x4E649C06u); // mul v6.8h,v0.8h,v4.8h
    WriteU32(mem, 0x100C, 0xD53B0025u); // mrs x5,ctr_el0
    WriteU32(mem, 0x1010, 0xD53B4407u); // mrs x7,fpcr
    WriteU32(mem, 0x1014, 0xD65F03C0u);
    WriteU32(mem, 0x1100, 0xD50B7420u); // dc zva,x0
    WriteU32(mem, 0x1104, 0xD65F03C0u);
    WriteU32(mem, 0x1200, 0xD2820008u); // mov x8,#0x1000
    WriteU32(mem, 0x1204, 0xD61F0100u); // br x8
    WriteU32(mem, 0x1300, 0xD61F0100u); // br x8
    WriteU32(mem, 0x600, 0x91000409u); // add x9,x0,#1
    WriteU32(mem, 0x604, 0x91000529u); // add x9,x9,#1
    WriteU32(mem, 0x608, 0xD1000400u); // sub x0,x0,#1
    WriteU32(mem, 0x60C, 0xB5FFFFC0u); // cbnz x0,0x604
    WriteU32(mem, 0x610, 0xD65F03C0u);
    WriteU32(mem, 0x700, 0xB4001000u); // cbz x0,0x900
    WriteU32(mem, 0x704, 0x91000400u); // add x0,x0,#1
    WriteU32(mem, 0x708, 0xD65F03C0u);
    WriteU32(mem, 0x800, 0x14000040u); // b 0x900
    WriteU32(mem, 0x900, 0xD65F03C0u); // ret
    WriteU32(mem, 0x904, 0x97FFFFFFu); // backward BL marks 0x900 as a separate function
    // Fuzz seed 9006, cases 6176 and 1683. Failed STXR must preserve spill slots.
    WriteU32(mem, 0xA00, 0xA9046FFCu); // stp x28,x27,[sp,#64]
    WriteU32(mem, 0xA04, 0x880D7D4Cu); // stxr w13,w12,[x10]
    WriteU32(mem, 0xA08, 0x9B3B72E8u); // smaddl x8,w23,w27,x28
    WriteU32(mem, 0xA0C, 0xD65F03C0u);
    WriteU32(mem, 0xE00, 0x91000421u); // add x1,x1,#1
    WriteU32(mem, 0xE04, 0xB4000040u); // cbz x0,0xE0C
    WriteU32(mem, 0xE08, 0xD65F03C0u);
    WriteU32(mem, 0xE0C, 0x91000421u); // belongs to the discarded block
    WriteU32(mem, 0xE10, 0x1E212800u);
    WriteU32(mem, 0xE14, 0xD65F03C0u);
    WriteU32(mem, 0xC00, 0x1E212800u); // fadd s0,s0,s1
    WriteU32(mem, 0xC04, 0xD65F03C0u);
    WriteU32(mem, 0xD00, 0x17FFFFC0u); // tailcall 0xC00
    WriteU32(mem, 0xD04, 0x97FFFFBFu); // mark 0xC00 as a function
    WriteU32(mem, 0xB00, 0xEB09011Fu); // cmp x8,x9
    WriteU32(mem, 0xB04, 0x88097EE8u); // stxr w9,w8,[x23]
    WriteU32(mem, 0xB08, 0x54000020u); // b.eq +4
    WriteU32(mem, 0xB0C, 0xD65F03C0u);
    auto read = [&](uint64_t pc) -> std::optional<uint32_t> {
        if (pc - base > mem.size() - 4) return std::nullopt;
        uint32_t w;
        std::memcpy(&w, mem.data() + (pc - base), 4);
        return w;
    };
    BackgroundTierOptions cfg;
    cfg.cache_dir = dir / "promotion";
    cfg.hot_threshold = 16;
    cfg.worker_threads = 1;
    AotCompilerOptions opts = AotCompilerOptions::Strict();
    opts.preempt_check = opts.fastmem_traps = true;
    AotCompiler compiler(opts);
    AotBackgroundTier tier(cfg, compiler.MakeCompileCallback(read, {}));
    CHECK(AotCompiler::InstallTrampoline(tier));
    tier.RegisterModule(base, mem.size(), MakeKey(0x43), IndexCallTargets(mem.data(), mem.size()));
    for (unsigned i = 0; i < cfg.hot_threshold; ++i) {
        for (int off : {0x600, 0x700, 0x800, 0xA00, 0xB00, 0xC00, 0xD00}) tier.LookupOrProfile(base + off);
    }
    tier.WaitIdle();
    CHECK(tier.GetStats().dispatch_entries == 7);
    AotGuestState st{};
    uint8_t marks[4]{};
    st.write_track_map = reinterpret_cast<uint64_t>(marks);
    st.x[30] = 0x1234;
    st.sp = 0x1000;
    st.x[0] = 5;
    st.fpcr = 0x03000000;
    for (int off : {0xC00, 0xD00}) {
        CHECK(!AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + off)));
        CHECK(st.exit == AotExitFpcr && st.pc == base + 0xC00);
    }
    st.x[9] = 0x1122334455667788ull;
    st.halt = 1;
    CHECK(!AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x600)));
    CHECK(st.exit == AotExitPreempt && st.pc == base + 0x600);
    CHECK(st.x[9] == 0x1122334455667788ull && st.x[0] == 5);
    st.halt = 0;
    CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x600)) == 0x1234);
    CHECK(st.x[9] == 11 && st.x[0] == 0);
    st.fpcr = 0;
    CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0xD00)) == 0x1234);
    st.x[0] = 1;
    CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x700)) == 0x1234);
    CHECK(st.x[0] == 2);
    st.x[0] = 0;
    CHECK(!AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x700)));
    CHECK(st.exit == AotExitUnsupported && st.pc == base + 0x900);
    CHECK(!AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x800)));
    CHECK(st.exit == AotExitUnsupported && st.pc == base + 0x900);
    tier.LookupOrProfile(st.pc, true);
    tier.WaitIdle();
    CHECK(!tier.Lookup(st.pc));
    tier.LookupOrProfile(st.pc, true);
    tier.WaitIdle();
    CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x800)) == 0x1234);
    st.x[10] = 0x2000;
    st.x[23] = 3;
    st.x[27] = 4;
    st.x[28] = 0x1234567887654321ull;
    CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0xA00)) == 0x1234);
    CHECK(st.x[13] == 1 && st.x[8] == st.x[28] + 12 && marks[1] && !marks[2]);
    st.x[8] = 2;
    st.x[9] = 1;
    st.x[23] = 0x2000;
    CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0xB00)) == 0x1234);
    CHECK(st.x[9] == 1 && st.nzcv == 0x20000000 && !marks[2]);
    for (unsigned i = 0; i < cfg.hot_threshold; ++i) {
        for (int off : {0x1000, 0x1100, 0x1200, 0x1300}) tier.LookupOrProfile(base + off);
    }
    tier.WaitIdle();
    CHECK(tier.Lookup(base + 0x1000) && tier.Lookup(base + 0x1100) && tier.Lookup(base + 0x1200));
    st.fpcr = 0x01000000;
    for (unsigned n = 0; n < 256; n += 4) {
        uint32_t src[4]{0x81234567, 0xFEDCBA98, 0xFFFFFFFF, 0x80000001};
        uint32_t scale[4]{0x12345678, 4, 0xFFFFFFFF, 7};
        uint32_t shifts[4], result[4], product[4];
        for (unsigned j = 0; j < 4; ++j) shifts[j] = 0x12340000u + n + j;
        std::memcpy(st.v[1], src, 16);
        std::memcpy(st.v[2], shifts, 16);
        std::memcpy(st.v[4], scale, 16);
        CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x1000)) == 0x1234);
        CHECK(st.x[5] == 0x8444c004 && st.x[7] == st.fpcr);
        std::memcpy(result, st.v[0], 16);
        std::memcpy(product, st.v[3], 16);
        uint16_t half[8];
        std::memcpy(half, st.v[6], 16);
        for (unsigned j = 0; j < 4; ++j) {
            const int shift = static_cast<int8_t>(shifts[j]);
            const uint32_t v = shift <= -32 || shift >= 32 ? 0u :
                           shift < 0 ? src[j] >> -shift : src[j] << shift;
            CHECK(result[j] == v && product[j] == v * scale[j]);
            CHECK(half[2*j] == uint16_t(v * scale[j]));
            CHECK(half[2*j+1] == uint16_t((v >> 16) * (scale[j] >> 16)));
        }
    }
    st.x[0] = 0x2071;
    std::memset(mem.data() + 0x203F, 0xAA, 66);
    marks[2] = 0;
    CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x1100)) == 0x1234);
    CHECK(marks[2] && mem[0x203F] == 0xAA && mem[0x2080] == 0xAA);
    for (unsigned i = 0x2040; i < 0x2080; ++i) CHECK(mem[i] == 0);
    CHECK(!AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x1200)));
    CHECK(st.exit == AotExitIndirect && st.pc == 0x1000);
    st.x[8] = base + 0x900;
    CHECK(!AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x1300), 1));
    CHECK(st.exit == AotExitIndirect && st.pc == st.x[8]);
    CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x1300), 2) == 0x1234);
    st.x[8] = base + 0x1300;
    CHECK(!AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(base + 0x1300), 64));
    CHECK(st.exit == AotExitIndirect && st.pc == st.x[8] && st.chain_left == 1);
    {
        // A region budget may split at a branch, never in the middle of
        // a straight-line block. Resolve, revoke and recheck the new edge.
        for (unsigned i = 0; i < 256; ++i) WriteU32(mem, 0x1400 + 4*i, 0x91000421u);
        WriteU32(mem, 0x1800, 0xB4000040u); // cbz x0,+8
        WriteU32(mem, 0x1804, 0xD65F03C0u);
        WriteU32(mem, 0x1808, 0xD65F03C0u);
        AotCompilerOptions small = opts;
        small.compact_regions = true;
        CHECK(small.ToIrOptionFlags() != opts.ToIrOptionFlags());
        BackgroundTierOptions regions = cfg;
        regions.hot_threshold = 1;
        regions.cache_dir = dir / "regions";
        regions.cache_config.ir_options = small.ToIrOptionFlags();
        AotBackgroundTier split(regions, AotCompiler(small).MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(split));
        split.RegisterModule(base, mem.size(), MakeKey(0x66), IndexCallTargets(mem.data(), mem.size()));
        split.LookupOrProfile(base + 0x1400);
        split.WaitIdle();
        const uint8_t* entry = split.Lookup(base + 0x1400);
        st.x[0] = st.x[1] = 0;
        CHECK(entry && !AotCompiler::Execute(split, st, mem.data(), entry));
        CHECK(st.x[1] == 256 && st.exit == AotExitUnsupported && st.pc == base + 0x1808);
        split.LookupOrProfile(st.pc, true);
        split.WaitIdle();
        CHECK(AotCompiler::Execute(split, st, mem.data(), entry) == 0x1234 && st.x[1] == 512);
        CHECK(split.InvalidateRange(base + 0x1808, 4) == 1);
        CHECK(split.Lookup(base + 0x1400) == entry);
        CHECK(!AotCompiler::Execute(split, st, mem.data(), entry));
        CHECK(st.exit == AotExitUnsupported && st.pc == base + 0x1808 && st.x[1] == 768);
    }
    {
        WriteU32(mem, 0x1900, 0xaa1e03f4); // mov x20,x30
        WriteU32(mem, 0x1904, 0x9400003f); // bl 1a00
        WriteU32(mem, 0x1908, 0x91000400); // add x0,x0,#1
        WriteU32(mem, 0x190c, 0xaa1403fe); // mov x30,x20
        WriteU32(mem, 0x1910, 0xd65f03c0);
        WriteU32(mem, 0x1a00, 0x91000400);
        WriteU32(mem, 0x1a04, 0xd65f03c0);
        BackgroundTierOptions join = cfg;
        join.cache_dir = dir / "join";
        join.hot_threshold = 1;
        join.cache_config.ir_options = opts.ToIrOptionFlags() | IrOptShareRegions;
        AotBackgroundTier shared(join, compiler.MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(shared));
        shared.RegisterModule(base, mem.size(), MakeKey(0x67), IndexCallTargets(mem.data(), mem.size()));
        for (int off : {0x1908, 0x1a00, 0x1900}) {
            shared.LookupOrProfile(base + off);
            shared.WaitIdle();
            CHECK(shared.Lookup(base + off));
        }
        const uint8_t* caller = shared.Lookup(base + 0x1900);
        st.x[0] = 0;
        CHECK(AotCompiler::Execute(shared, st, mem.data(), caller) == 0x1234 && st.x[0] == 2);
        CHECK(shared.InvalidateRange(base + 0x1908, 4) == 1);
        CHECK(shared.Lookup(base + 0x1900) == caller);
        CHECK(!AotCompiler::Execute(shared, st, mem.data(), caller));
        CHECK(st.pc == base + 0x1908 && st.exit == AotExitUnsupported && st.x[0] == 3);
        WriteU32(mem, 0x1908, 0x91000800); // add x0,x0,#2
        shared.LookupOrProfile(st.pc, true);
        shared.WaitIdle();
        st.x[30] = 0x1234;
        CHECK(AotCompiler::Execute(shared, st, mem.data(), caller) == 0x1234 && st.x[0] == 6);
    }
    {
        // Enter the post-call block directly with a different caller state.
        // On the second boot the prologue and block addresses must relocate.
        AotCompilerOptions multi = opts;
        multi.resume_entries = true;
        BackgroundTierOptions settings = cfg;
        settings.cache_dir = dir / "resume";
        settings.hot_threshold = 1;
        settings.cache_config.ir_options = multi.ToIrOptionFlags();
        for (unsigned boot = 0; boot < 2; ++boot) {
            AotBackgroundTier resumed(settings, AotCompiler(multi).MakeCompileCallback(read, {}));
            CHECK(AotCompiler::InstallTrampoline(resumed));
            const uint64_t loaded = base + boot * 0x100000ull;
            CHECK(resumed.RegisterModule(loaded, mem.size(), MakeKey(0x75), {}) == boot * 2);
            for (int off : {0x1900, 0x1908, 0x600, 0x604}) {
                resumed.LookupOrProfile(loaded + off);
                resumed.WaitIdle();
                CHECK(resumed.Lookup(loaded + off));
            }
            CHECK(resumed.GetStats().compiled_ok == 2 * (1 - boot));
            const uint8_t* adapter = resumed.Lookup(loaded + 0x1908);
            AotGuestState state{};
            state.x[0] = 33;
            state.x[20] = 0x4321;
            state.x[30] = 0xdead;
            state.halt = 1;
            CHECK(!AotCompiler::Execute(resumed, state, mem.data(), adapter));
            CHECK(state.exit == AotExitPreempt && state.pc == loaded + 0x1908 && state.x[0] == 33);
            state.halt = 0;
            CHECK(AotCompiler::Execute(resumed, state, mem.data(), adapter) == 0x4321);
            CHECK(state.x[0] == 35 && state.x[20] == 0x4321);
            // The primary entry initializes X9, the secondary must reload
            // the caller's X9 and execute the loop without that definition.
            state.x[0] = 3;
            state.x[9] = 87;
            CHECK(AotCompiler::Execute(resumed, state, mem.data(), resumed.Lookup(loaded + 0x604)) == 0x4321);
            CHECK(state.x[0] == 0 && state.x[9] == 90);
            if (!boot) {
                CHECK(resumed.FlushToDisk() == 1);
            } else {
                CHECK(resumed.InvalidateRange(loaded + 0x190c, 4) == 1);
                CHECK(resumed.InvalidateRange(loaded + 0x600, 4) == 1);
                CHECK(!resumed.Lookup(loaded + 0x600) && !resumed.Lookup(loaded + 0x604));
                CHECK(!resumed.Lookup(loaded + 0x1900) && !resumed.Lookup(loaded + 0x1908));
            }
        }
    }
    {
        // Scan, find, strcmp, memcmp, fill, forward and reverse byte loops.
        const std::vector<std::vector<uint32_t>> bodies{
            {0x38401404, 0x35ffffe4},
            {0x38401404, 0x6b01009f, 0x54000040, 0x35ffffa4},
            {0x38401404, 0x38401425, 0x6b05009f, 0x54000041, 0x35ffff84},
            {0x38401404, 0x38401425, 0x6b05009f, 0x54000061, 0xf1000442, 0x54ffff61},
            {0x38001401, 0xf1000442, 0x54ffffc1},
            {0x38401424, 0x38001404, 0xf1000442, 0x54ffffa1},
            {0x385ffc24, 0x381ffc04, 0xf1000442, 0x54ffffa1},
        };
        AotCompilerOptions fast = opts;
        fast.hle_mem = true;
        BackgroundTierOptions conf = cfg;
        conf.hot_threshold = 1;
        conf.cache_dir = dir / "loops";
        AotCompiler simd(fast);
        AotBackgroundTier vec(conf, simd.MakeCompileCallback(read, {}));
        AotBackgroundTier ref(conf, compiler.MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(vec) && AotCompiler::InstallTrampoline(ref));
        for (AotBackgroundTier* t : {&vec, &ref}) t->RegisterModule(base, 0x2000, MakeKey(0x68), {});
        unsigned off = 0x1b00;
        unsigned kind = 0;
        for (const std::vector<uint32_t>& body : bodies) {
            HotFunctionJob job{};
            job.module_base = base;
            job.module_size = 0x2000;
            job.guest_pc = base + off;
            for (uint32_t w : body) { WriteU32(mem, off, w); off += 4; }
            WriteU32(mem, off, 0xd65f03c0);
            off += 4;
            AotEntry a, b;
            CHECK(simd.CompileFunction(job, read, {}, 0, a));
            CHECK(compiler.CompileFunction(job, read, {}, 0, b));
            if (DetectHostIsaFlags() & IsaAvx2) CHECK(a.trap_sites.size() > b.trap_sites.size());
            else CHECK(a.trap_sites.size() == b.trap_sites.size());
            for (AotBackgroundTier* t : {&vec, &ref}) {
                t->LookupOrProfile(job.guest_pc);
                t->WaitIdle();
                CHECK(t->Lookup(job.guest_pc));
            }
            for (unsigned n : {1, 31, 32, 33, 65, 111}) {
                for (int delta : {0, 1, -3, 4096, 2048}) {
                    AotGuestState x{};
                    x.x[30] = 0x1234;
                    unsigned dst = delta ? 0x2200 : 0x2ff0;
                    unsigned src = dst + delta;
                    for (unsigned i = 0x2000; i < mem.size(); ++i) mem[i] = 1 + (i & 63);
                    mem[dst + n] = 0;
                    if (kind == 1) mem[dst + n / 2] = 99;
                    if ((kind == 2 || kind == 3) && delta == 2048) mem[src + n / 2] ^= 0x80;
                    x.x[0] = dst + (kind == 6 ? n : 0);
                    x.x[1] = kind == 1 || kind == 4 ? 99 : src + (kind == 6 ? n : 0);
                    if (kind == 1 && delta == 2048) x.x[1] += 256;
                    x.x[2] = n;
                    x.nzcv = 0xb0000000;
                    AotGuestState y = x;
                    uint8_t mx[4]{}, my[4]{};
                    x.write_track_map = reinterpret_cast<uint64_t>(mx);
                    y.write_track_map = reinterpret_cast<uint64_t>(my);
                    std::vector<uint8_t> data = mem;
                    CHECK(AotCompiler::Execute(ref, x, data.data(), ref.Lookup(job.guest_pc)) == 0x1234);
                    CHECK(AotCompiler::Execute(vec, y, mem.data(), vec.Lookup(job.guest_pc)) == 0x1234);
                    CHECK(mem == data && !std::memcmp(mx, my, sizeof(mx)));
                    CHECK(x.nzcv == y.nzcv && !std::memcmp(x.x, y.x, sizeof(x.x)));
                }
            }
            if (std::getenv("C20_BENCH_BYTES")) {
                constexpr const char* names[]{"scan", "find", "strcmp", "memcmp", "fill", "forward", "reverse"};
                const auto bench = [&](AotBackgroundTier& t, unsigned len) {
                    const uint8_t* const entry = t.Lookup(job.guest_pc);
                    std::memset(mem.data() + 0x2000, 7, 0x2000);
                    mem[0x2000 + len] = mem[0x3000 + len] = 0;
                    AotGuestState state{};
                    state.write_track_map = reinterpret_cast<uint64_t>(marks);
                    state.x[30] = 0x1234;
                    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
                    constexpr unsigned reps = 5000;
                    for (unsigned i = 0; i < reps; ++i) {
                        state.x[0] = 0x2000 + (kind == 6 ? len : 0);
                        state.x[1] = kind == 1 || kind == 4 ? 99 : state.x[0] + 4096;
                        state.x[2] = len;
                        CHECK(AotCompiler::Execute(t, state, mem.data(), entry) == 0x1234);
                    }
                    return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / reps;
                };
                for (unsigned len : {8, 2048}) {
                    const double scalar = bench(ref, len);
                    const double vector = bench(vec, len);
                    std::printf("bytes %-7s %4u scalar %.1f ns SIMD %.1f ns speedup %.2f\n",
                                names[kind], len, scalar, vector, scalar / vector);
                }
            }
            ++kind;
        }
    }
    {
        // A rare path reads FPSR. The side exit must precede all effects of
        // its block, and must preserve writes committed by its predecessor.
        WriteU32(mem, 0x1d00, 0x91000409); // add x9,x0,#1
        WriteU32(mem, 0x1d04, 0xb4000040); // cbz x0,+8
        WriteU32(mem, 0x1d08, 0xd65f03c0);
        WriteU32(mem, 0x1d0c, 0x91000529); // add x9,x9,#1
        WriteU32(mem, 0x1d10, 0xd53b442a); // mrs x10,fpsr
        WriteU32(mem, 0x1d14, 0xd65f03c0);
        BackgroundTierOptions conf = cfg;
        conf.cache_dir = dir / "fpsr";
        conf.hot_threshold = 1;
        AotBackgroundTier exits(conf, compiler.MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(exits));
        exits.RegisterModule(base, mem.size(), MakeKey(0x69), {});
        exits.LookupOrProfile(base + 0x1d00);
        exits.LookupOrProfile(base + 0x1d0c);
        exits.WaitIdle();
        const uint8_t* entry = exits.Lookup(base + 0x1d00);
        CHECK(entry && !exits.Lookup(base + 0x1d0c));
        st.x[0] = 2;
        st.x[30] = 0x1234;
        CHECK(AotCompiler::Execute(exits, st, mem.data(), entry) == 0x1234 && st.x[9] == 3);
        st.x[0] = 0;
        CHECK(!AotCompiler::Execute(exits, st, mem.data(), entry));
        CHECK(st.exit == AotExitUnsupported && st.pc == base + 0x1d0c && st.x[9] == 1);
    }
    {
        constexpr uint64_t stride = AotDispatchTable::kFastCount * 4;
        BackgroundTierOptions conf = cfg;
        conf.cache_dir = dir / "collision";
        conf.hot_threshold = 1;
        auto alias = [&](uint64_t pc) { return read(base + (pc - base) % stride); };
        AotBackgroundTier two(conf, compiler.MakeCompileCallback(alias, {}));
        CHECK(AotCompiler::InstallTrampoline(two));
        two.RegisterModule(base, stride + mem.size(), MakeKey(0x70), {});
        for (uint64_t pc : {base + 0x1300, base + stride + 0x900, base + 0x900}) {
            two.LookupOrProfile(pc);
            two.WaitIdle();
            CHECK(two.Lookup(pc));
        }
        st.x[8] = base + 0x900;
        st.x[30] = 0x1234;
        const uint8_t* jump = two.Lookup(base + 0x1300);
        CHECK(AotCompiler::Execute(two, st, mem.data(), jump, 2) == 0x1234);
        CHECK(two.InvalidateRange(st.x[8], 4) == 1);
        CHECK(!AotCompiler::Execute(two, st, mem.data(), jump, 2));
        CHECK(st.exit == AotExitIndirect && st.pc == st.x[8]);
        st.x[8] += stride;
        CHECK(AotCompiler::Execute(two, st, mem.data(), jump, 2) == 0x1234);
    }
    {
        AotCompilerOptions continuous = opts;
        continuous.run_until_exit = true;
        BackgroundTierOptions conf = cfg;
        conf.cache_config.ir_options = continuous.ToIrOptionFlags();
        conf.hot_threshold = 1;
        conf.cache_dir = dir / "continuous";
        AotBackgroundTier run(conf, AotCompiler(continuous).MakeCompileCallback(read, {}));
        CHECK(run.RunUntilExit() && AotCompiler::InstallTrampoline(run));
        run.RegisterModule(base, mem.size(), MakeKey(0x71), {});
        run.LookupOrProfile(base + 0x1300); // BR X8
        run.LookupOrProfile(base + 0x900);  // RET
        run.WaitIdle();
        for (int off : {0x900, 0x1300}) {
            AotGuestState state{};
            state.x[8] = state.x[30] = base + off;
            const uint8_t* entry = run.Lookup(base + off);
            CHECK(entry);
            std::thread stop([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(3));
                std::atomic_ref<uint32_t>(state.halt).store(1, std::memory_order_release);
            });
            const uint64_t next = AotCompiler::Execute(run, state, mem.data(), entry);
            CHECK(std::atomic_ref<uint32_t>(state.halt).load(std::memory_order_acquire));
            stop.join();
            CHECK((next ? next : state.pc) == base + off);
        }
    }
    {
        WriteU32(mem, 0x1e00, 0xaa1e03f4); // mov x20,x30
        WriteU32(mem, 0x1e04, 0x9400003f); // bl 1f00
        WriteU32(mem, 0x1e08, 0xaa1403fe); // mov x30,x20
        WriteU32(mem, 0x1e0c, 0xd65f03c0);
        WriteU32(mem, 0x1f00, 0xd341fc00); // lsr x0,x0,#1
        WriteU32(mem, 0x1f04, 0x9b017c00); // mul x0,x0,x1
        for (int i = 0; i < 6; ++i) WriteU32(mem, 0x1f08 + i * 4, 0x91000400);
        WriteU32(mem, 0x1f20, 0xd65f03c0);
        AotCompilerOptions group = opts;
        group.inline_leaves = true;
        BackgroundTierOptions conf = cfg;
        conf.cache_dir = dir / "group";
        conf.hot_threshold = 1;
        conf.cache_config.ir_options = group.ToIrOptionFlags();
        AotBackgroundTier grouped(conf, AotCompiler(group).MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(grouped));
        grouped.RegisterModule(base, mem.size(), MakeKey(0x72), IndexCallTargets(mem.data(), mem.size()));
        grouped.LookupOrProfile(base + 0x1e00);
        grouped.WaitIdle();
        const uint8_t* entry = grouped.Lookup(base + 0x1e00);
        CHECK(entry && !grouped.Lookup(base + 0x1f00));
        st.x[0] = 9;
        st.x[1] = 7;
        st.x[30] = 0x1234;
        CHECK(AotCompiler::Execute(grouped, st, mem.data(), entry) == 0x1234 && st.x[0] == 34);
        CHECK(grouped.InvalidateRange(base + 0x1f1c, 4) == 1);
        CHECK(!grouped.Lookup(base + 0x1e00));

        // Two separate memory leaves plus the continuation share one SSA
        // region. The caller must see the stored result and the final LR.
        WriteU32(mem, 0x1e08, 0x9400004e); // bl 1f40
        WriteU32(mem, 0x1e0c, 0xaa1403fe);
        WriteU32(mem, 0x1e10, 0xd65f03c0);
        WriteU32(mem, 0x1f00, 0xa9400c02); // ldp x2,x3,[x0]
        WriteU32(mem, 0x1f04, 0x8b030042); // add x2,x2,x3
        WriteU32(mem, 0x1f08, 0xd65f03c0);
        WriteU32(mem, 0x1f40, 0xf9000802); // str x2,[x0,16]
        WriteU32(mem, 0x1f44, 0xd65f03c0);
        WriteU32(mem, 0x40, 20);
        WriteU32(mem, 0x44, 0);
        WriteU32(mem, 0x48, 22);
        WriteU32(mem, 0x4c, 0);
        group.group_leaves = true;
        conf.cache_dir = dir / "memgroup";
        conf.cache_config.ir_options = group.ToIrOptionFlags();
        AotBackgroundTier cluster(conf, AotCompiler(group).MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(cluster));
        cluster.RegisterModule(base, mem.size(), MakeKey(0x78), IndexCallTargets(mem.data(), mem.size()));
        cluster.LookupOrProfile(base + 0x1e00);
        cluster.WaitIdle();
        AotGuestState state{};
        uint8_t dirty[4]{};
        state.write_track_map = reinterpret_cast<uint64_t>(dirty);
        state.x[0] = 0x40;
        state.x[30] = 0x4321;
        CHECK(AotCompiler::Execute(cluster, state, mem.data(), cluster.Lookup(base + 0x1e00)) == 0x4321);
        CHECK(state.x[2] == 42 && read(base + 0x50) == 42 && dirty[0] == 1);
        CHECK(!cluster.Lookup(base + 0x1f00) && !cluster.Lookup(base + 0x1f40));
        CHECK(cluster.InvalidateRange(base + 0x1f40, 4) == 1);
        CHECK(!cluster.Lookup(base + 0x1e00));

        // A fused import must reread the pointer, even when the caller
        // remains cached. Also verify the guest scratch registers on miss.
        WriteU32(mem, 0x1e08, 0xaa1403fe);
        WriteU32(mem, 0x1e0c, 0xd65f03c0);
        const uint32_t pages = -uint32_t((base + 0x1f00) >> 12) & 0x1fffff;
        WriteU32(mem, 0x1f00, 0x90000010 | ((pages & 3) << 29) | ((pages >> 2) << 5));
        WriteU32(mem, 0x1f04, 0xf9404211); // ldr x17,[x16,128]
        WriteU32(mem, 0x1f08, 0x91020210); // add x16,x16,128
        WriteU32(mem, 0x1f0c, 0xd61f0220); // br x17
        WriteU32(mem, 0x1f80, 0x91000400);
        WriteU32(mem, 0x1f84, 0xd65f03c0);
        WriteU32(mem, 0x1fa0, 0x91000800);
        WriteU32(mem, 0x1fa4, 0xd65f03c0);
        group.group_imports = group.run_until_exit = true;
        conf.cache_dir = dir / "imports";
        conf.cache_config.ir_options = group.ToIrOptionFlags();
        AotBackgroundTier imports(conf, AotCompiler(group).MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(imports));
        imports.RegisterModule(base, mem.size(), MakeKey(0x79), IndexCallTargets(mem.data(), mem.size()));
        for (int off : {0x1e00, 0x1f80, 0x1fa0}) imports.LookupOrProfile(base + off);
        imports.WaitIdle();
        const uint8_t* caller = imports.Lookup(base + 0x1e00);
        CHECK(caller && !imports.Lookup(base + 0x1f00));
        for (int off : {0x1f80, 0x1fa0, 0x1fc0}) {
            state = {};
            state.x[30] = 0x1234;
            const uint64_t dst = base + off;
            std::memcpy(mem.data() + 128, &dst, 8);
            uint64_t pc = AotCompiler::Execute(imports, state, mem.data(), caller);
            CHECK(state.x[16] == 128 && state.x[17] == dst);
            if (off == 0x1fc0) {
                CHECK(!pc && state.pc == dst && state.exit == AotExitIndirect);
                CHECK(state.x[30] == base + 0x1e08);
            } else {
                CHECK(pc == 0x1234 && state.x[0] == (off == 0x1f80 ? 1 : 2));
            }
        }
        CHECK(imports.InvalidateRange(base + 0x1f04, 4) == 1);
        CHECK(!imports.Lookup(base + 0x1e00));

        // Two PC-relative constants selected by EQ and a subsequent direct
        // BR. Neither destination is separately published in the tier.
        WriteU32(mem, 0x1d00, 0x10000101); // adr x1, +32
        WriteU32(mem, 0x1d04, 0x10000122); // adr x2, +36
        WriteU32(mem, 0x1d08, 0xf100001f); // cmp x0, #0
        WriteU32(mem, 0x1d0c, 0x9a820023); // csel x3, x1, x2, eq
        WriteU32(mem, 0x1d10, 0xd61f0060); // br x3
        WriteU32(mem, 0x1d20, 0x10000084); // adr x4, +16
        WriteU32(mem, 0x1d24, 0xd61f0080); // br x4
        WriteU32(mem, 0x1d28, 0x91000800);
        WriteU32(mem, 0x1d2c, 0xd65f03c0);
        WriteU32(mem, 0x1d30, 0x91000400);
        WriteU32(mem, 0x1d34, 0xd65f03c0);
        group.local_branch = true;
        conf.cache_dir = dir / "localbr";
        conf.cache_config.ir_options = group.ToIrOptionFlags();
        CHECK(conf.cache_config.ir_options & IrOptLocalBranch);
        auto read_block = [&](uint64_t addr, void* dst, size_t size) -> bool {
            if (addr + size <= mem.size()) {
                std::memcpy(dst, mem.data() + addr, size);
                return true;
            }
            if (addr >= base && addr - base + size <= mem.size()) {
                std::memcpy(dst, mem.data() + (addr - base), size);
                return true;
            }
            return false;
        };
        AotBackgroundTier branches(conf, AotCompiler(group).MakeCompileCallback(read, {}, 0, read_block));
        CHECK(AotCompiler::InstallTrampoline(branches));
        branches.RegisterModule(base, mem.size(), MakeKey(0x7a), IndexCallTargets(mem.data(), mem.size()));
        branches.LookupOrProfile(base + 0x1d00);
        branches.WaitIdle();
        const uint8_t* br = branches.Lookup(base + 0x1d00);
        CHECK(br);
        for (unsigned x : {0u, 1u}) {
            state = {};
            state.x[0] = x;
            state.x[30] = 0x1234;
            CHECK(AotCompiler::Execute(branches, state, mem.data(), br) == 0x1234);
            CHECK(state.x[0] == (x ? 3 : 1));
            CHECK(state.x[3] == base + (x ? 0x1d28 : 0x1d20));
        }
        CHECK(branches.InvalidateRange(base + 0x1d30, 4) == 1);
        CHECK(!branches.Lookup(base + 0x1d00));

        // Negative case: NZCV modified between CSEL and BR must NOT fold into Cond.
        WriteU32(mem, 0x1b80, 0x100000c1); // adr x1, +24 (-> 0x1b98)
        WriteU32(mem, 0x1b84, 0x100000e2); // adr x2, +28 (-> 0x1ba0)
        WriteU32(mem, 0x1b88, 0xf100001f); // cmp x0, #0
        WriteU32(mem, 0x1b8c, 0x9a820023); // csel x3, x1, x2, eq
        WriteU32(mem, 0x1b90, 0xb1000400); // adds x0, x0, #1 (clobbers NZCV!)
        WriteU32(mem, 0x1b94, 0xd61f0060); // br x3
        branches.LookupOrProfile(base + 0x1b80);
        branches.WaitIdle();
        const uint8_t* br_clobber = branches.Lookup(base + 0x1b80);
        CHECK(br_clobber);
        for (unsigned x : {0u, 1u}) {
            state = {};
            state.x[0] = x;
            state.x[30] = 0x1234;
            CHECK(AotCompiler::Execute(branches, state, mem.data(), br_clobber) == 0);
            CHECK(state.exit == AotExitIndirect);
            CHECK(state.pc == base + (x == 0 ? 0x1b98 : 0x1ba0));
            CHECK(state.x[0] == x + 1);
        }

        // Guarded local jump table (CMP/B.HI + ADRP/ADD + ADR + LDRB + ADD + BR) + runtime table mutation check
        const uint32_t jt_pages = -uint32_t((base + 0x1c08) >> 12) & 0x1fffff;
        WriteU32(mem, 0x1c00, 0x7100081f); // cmp w0, #2
        WriteU32(mem, 0x1c04, 0x540001c8); // b.hi +0x38 (-> 0x1c3c default)
        WriteU32(mem, 0x1c08, 0x90000001 | ((jt_pages & 3) << 29) | ((jt_pages >> 2) << 5)); // adrp x1, page 0
        WriteU32(mem, 0x1c0c, 0x91010021); // add x1, x1, #0x40 (-> guest addr 0x40 table)
        WriteU32(mem, 0x1c10, 0x100000a2); // adr x2, +0x14 (-> 0x1c24 base)
        WriteU32(mem, 0x1c14, 0x38606823); // ldrb w3, [x1, x0]
        WriteU32(mem, 0x1c18, 0x8b030842); // add x2, x2, x3, lsl #2
        WriteU32(mem, 0x1c1c, 0xd61f0040); // br x2
        WriteU32(mem, 0x1c24, 0xd2800140); // mov x0, #10
        WriteU32(mem, 0x1c28, 0xd65f03c0); // ret
        WriteU32(mem, 0x1c2c, 0xd2800280); // mov x0, #20
        WriteU32(mem, 0x1c30, 0xd65f03c0); // ret
        WriteU32(mem, 0x1c34, 0xd28003c0); // mov x0, #30
        WriteU32(mem, 0x1c38, 0xd65f03c0); // ret
        WriteU32(mem, 0x1c3c, 0xd2800c60); // mov x0, #99
        WriteU32(mem, 0x1c40, 0xd65f03c0); // ret
        mem[0x40] = 0;
        mem[0x41] = 2;
        mem[0x42] = 4;
        mem[0x43] = 0;
        branches.LookupOrProfile(base + 0x1c00);
        branches.WaitIdle();
        const uint8_t* jt = branches.Lookup(base + 0x1c00);
        CHECK(jt);
        const uint64_t expected_jt[4] = {10, 20, 30, 99};
        for (uint64_t x = 0; x < 4; ++x) {
            state = {};
            state.x[0] = x;
            state.x[30] = 0x1234;
            CHECK(AotCompiler::Execute(branches, state, mem.data(), jt) == 0x1234);
            CHECK(state.exit == AotExitNone);
            CHECK(state.x[0] == expected_jt[x]);
        }
        // Mutate jump table in guest RAM at runtime -> guard MUST fall back dynamically to new target!
        mem[0x41] = 10; // base + 0x1c24 + 40 = base + 0x1c4c (not in compiled local targets)
        state = {};
        state.x[0] = 1;
        state.x[30] = 0x1234;
        CHECK(AotCompiler::Execute(branches, state, mem.data(), jt) == 0);
        CHECK(state.exit == AotExitIndirect);
        CHECK(state.pc == base + 0x1c4c);
        // Invalidating a switch case invalidates the owning function
        CHECK(branches.InvalidateRange(base + 0x1c34, 4) == 1);
        CHECK(!branches.Lookup(base + 0x1c00));
    }
    {
        // Seed 9204, iteration 5682. ADDV clears the upper lanes. A
        // subsequent 0/0 must produce the positive ARM default NaN.
        WriteU32(mem, 0x1c00, 0x4eb1b800); // addv s0,v0.4s
        WriteU32(mem, 0x1c04, 0x6e20fc20); // fdiv v0.4s,v1.4s,v0.4s
        WriteU32(mem, 0x1c08, 0xd65f03c0);
        BackgroundTierOptions conf = cfg;
        conf.cache_dir = dir / "nan";
        conf.hot_threshold = 1;
        AotBackgroundTier nan(conf, compiler.MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(nan));
        nan.RegisterModule(base, mem.size(), MakeKey(0x73), {});
        nan.LookupOrProfile(base + 0x1c00);
        nan.WaitIdle();
        AotGuestState state{};
        state.x[30] = 0x1234;
        state.v[0][0] = 0x3f800000;
        state.v[1][0] = 0xbf80000080000000ull;
        const uint8_t* entry = nan.Lookup(base + 0x1c00);
        CHECK(entry && AotCompiler::Execute(nan, state, mem.data(), entry) == 0x1234);
        CHECK(state.v[0][0] == 0xff80000080000000ull && state.v[0][1] == 0x7fc000007fc00000ull);
    }
    {
        // Force a loop-local X9 pin, then change X8 and X9 in the callee.
        // The post-call merge must keep the callee's X9 on the untaken path.
        WriteU32(mem, 0x1b00, 0xaa1e03f4); // mov x20,x30
        WriteU32(mem, 0x1b04, 0x91000529); // add x9,x9,1
        WriteU32(mem, 0x1b08, 0xd1000421); // sub x1,x1,1
        WriteU32(mem, 0x1b0c, 0xb5ffffc1); // cbnz x1,1b04
        WriteU32(mem, 0x1b10, 0x9400001c); // bl 1b80
        WriteU32(mem, 0x1b14, 0xb4000040); // cbz x0,1b1c
        WriteU32(mem, 0x1b18, 0x91000509); // add x9,x8,1
        WriteU32(mem, 0x1b1c, 0xaa1403fe); // mov x30,x20
        WriteU32(mem, 0x1b20, 0xd65f03c0);
        WriteU32(mem, 0x1b80, 0x91000908); // add x8,x8,2
        WriteU32(mem, 0x1b84, 0x91000d29); // add x9,x9,3
        WriteU32(mem, 0x1b88, 0xd65f03c0);
        WriteU32(mem, 0x1bc0, 0x91000508); // add x8,x8,1
        WriteU32(mem, 0x1bc4, 0xd63f0060); // blr x3
        WriteU32(mem, 0x1bc8, 0xd65f0280); // ret x20
        AotCompilerOptions pins = opts;
        pins.call_liveness = pins.pin_x8 = true;
        BackgroundTierOptions settings = cfg;
        settings.hot_threshold = 1;
        settings.cache_dir = dir / "pins";
        settings.cache_config.ir_options = pins.ToIrOptionFlags();
        AotBackgroundTier calls(settings, AotCompiler(pins).MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(calls));
        calls.RegisterModule(base, mem.size(), MakeKey(0x77), {});
        for (int off : {0x1b00, 0x1b80, 0x1bc0}) {
            calls.LookupOrProfile(base + off);
            calls.WaitIdle();
            CHECK(calls.Lookup(base + off));
        }
        for (int input : {0, 1}) {
            AotGuestState state{};
            state.x[0] = input;
            state.x[1] = 4;
            state.x[8] = 40;
            state.x[9] = 10;
            state.x[30] = 0x1234;
            CHECK(AotCompiler::Execute(calls, state, mem.data(), calls.Lookup(base + 0x1b00)) == 0x1234);
            CHECK(state.x[8] == 42 && state.x[9] == (input ? 43 : 17));
            state.x[3] = base + (input ? 0x1a80 : 0x1b80);
            uint64_t pc = AotCompiler::Execute(calls, state, mem.data(), calls.Lookup(base + 0x1bc0));
            if (input) {
                CHECK(!pc && state.exit == AotExitIndirect && state.pc == state.x[3]);
                CHECK(state.x[8] == 43 && state.x[30] == base + 0x1bc8);
            } else {
                CHECK(pc == 0x1234 && state.x[8] == 45 && state.x[9] == 20);
            }
        }
    }
    {
        // X9 is hot before BL, untouched between BL and BLR, and read
        // afterwards. Neither shared exit may overwrite the callee's value.
        WriteU32(mem, 0x2100, 0xaa1e03f4); // mov x20,x30
        WriteU32(mem, 0x2104, 0x91000529); // add x9,x9,1
        WriteU32(mem, 0x2108, 0xd1000421); // sub x1,x1,1
        WriteU32(mem, 0x210c, 0xb5ffffc1); // cbnz x1,2104
        WriteU32(mem, 0x2110, 0x9400001c); // bl 2180
        WriteU32(mem, 0x2114, 0xd63f0060); // blr x3
        WriteU32(mem, 0x2118, 0x91000520); // add x0,x9,1
        WriteU32(mem, 0x211c, 0xd65f0280); // ret x20
        WriteU32(mem, 0x2180, 0x91000d29); // add x9,x9,3
        WriteU32(mem, 0x2184, 0xd65f0080); // ret x4
        WriteU32(mem, 0x21a0, 0x91001529); // add x9,x9,5
        WriteU32(mem, 0x21a4, 0xd65f00a0); // ret x5
        AotCompilerOptions pins = opts;
        pins.call_liveness = pins.resume_entries = pins.inline_leaves = pins.group_leaves = true;
        BackgroundTierOptions settings = cfg;
        settings.hot_threshold = 1;
        settings.cache_dir = dir / "call-boundaries";
        settings.cache_config.ir_options = pins.ToIrOptionFlags();
        AotBackgroundTier calls(settings, AotCompiler(pins).MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(calls));
        calls.RegisterModule(base, mem.size(), MakeKey(0x79), IndexCallTargets(mem.data(), mem.size()));
        for (int off : {0x2100, 0x2180, 0x21a0, 0x2118}) {
            calls.LookupOrProfile(base + off);
            calls.WaitIdle();
            CHECK(calls.Lookup(base + off));
        }
        CHECK(calls.GetStats().compiled_ok == 3); // the fourth PC uses a resume adapter
        for (unsigned mode = 0; mode < 4; ++mode) {
            AotGuestState state{};
            state.x[1] = 4;
            state.x[3] = mode == 3 ? base + 0x21c0 : base + 0x21a0;
            state.x[4] = mode == 1 ? 0x4321 : base + 0x2114;
            state.x[5] = mode == 2 ? 0x5678 : base + 0x2118;
            state.x[9] = 10;
            state.x[30] = 0x1234;
            const uint64_t pc = AotCompiler::Execute(calls, state, mem.data(), calls.Lookup(base + 0x2100));
            CHECK(state.x[9] == (mode == 1 || mode == 3 ? 17 : 22));
            CHECK(state.x[30] == (mode == 1 ? base + 0x2114 : base + 0x2118));
            if (!mode) {
                CHECK(pc == 0x1234 && state.x[0] == 23);
            } else if (mode == 3) {
                CHECK(!pc && state.exit == AotExitIndirect && state.pc == state.x[3]);
            } else {
                CHECK(!pc && state.exit == AotExitReturnMismatch && state.pc == state.x[mode + 3]);
            }
        }
        AotGuestState resumed{};
        resumed.x[9] = 200;
        resumed.x[20] = 0x9878;
        CHECK(AotCompiler::Execute(calls, resumed, mem.data(), calls.Lookup(base + 0x2118)) == 0x9878);
        CHECK(resumed.x[0] == 201 && resumed.x[9] == 200);
    }
    {
        // Both paths share the increment of X1. Only fallthrough changes X0.
        WriteU32(mem, 0x1c20, 0xb4000040); // cbz x0,+8
        WriteU32(mem, 0x1c24, 0x91000400);
        WriteU32(mem, 0x1c28, 0x91000421);
        WriteU32(mem, 0x1c2c, 0xd65f03c0);
        AotCompilerOptions join = opts;
        join.join_suffixes = true;
        BackgroundTierOptions settings = cfg;
        settings.cache_dir = dir / "suffix";
        settings.hot_threshold = 1;
        settings.cache_config.ir_options = join.ToIrOptionFlags();
        AotCompiler joined(join);
        HotFunctionJob job{};
        job.module_base = base;
        job.module_size = mem.size();
        job.guest_pc = base + 0x1c20;
        AotEntry entry;
        CHECK(joined.CompileFunction(job, read, {}, 0, entry));
        CHECK(entry.guest_inst_count == 4);
        AotBackgroundTier suffix(settings, joined.MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(suffix));
        suffix.RegisterModule(base, mem.size(), MakeKey(0x76), {});
        suffix.LookupOrProfile(job.guest_pc);
        suffix.WaitIdle();
        for (int input : {0, 7}) {
            AotGuestState state{};
            state.x[0] = input;
            state.x[30] = 0x1234;
            CHECK(AotCompiler::Execute(suffix, state, mem.data(), suffix.Lookup(job.guest_pc)) == 0x1234);
            CHECK(state.x[0] == (input ? 8 : 0) && state.x[1] == 1);
        }
    }
    opts.integer_regions = true;
    cfg.cache_dir = dir / "integer";
    cfg.hot_threshold = 1;
    cfg.cache_config.ir_options = opts.ToIrOptionFlags();
    AotCompiler regions(opts);
    AotBackgroundTier partial(cfg, regions.MakeCompileCallback(read, {}));
    CHECK(AotCompiler::InstallTrampoline(partial));
    partial.RegisterModule(base, mem.size(), MakeKey(0x43));
    partial.LookupOrProfile(base + 0xE00);
    partial.LookupOrProfile(base + 0xC00);
    partial.LookupOrProfile(base + 0x600);
    partial.WaitIdle();
    CHECK(!partial.Lookup(base + 0xC00));
    CHECK(!partial.Lookup(base + 0xE00));
    CHECK(partial.Lookup(base + 0x600));
    std::printf("PASS TestPromotionAndExclusiveSpills\n");
}

AOT_TEST_NOINLINE void RunAllTests(const std::filesystem::path& dir) {
    TestPromotionAndExclusiveSpills(dir);
    TestDispatch(dir);
    constexpr uint64_t kMemSize = 8ull << 20;  // 8 MiB guest RAM
    std::vector<uint8_t> guest_mem(kMemSize, 0);

    constexpr uint64_t kBase1 = 0x100000;
    constexpr uint64_t kModSize = 0x10000;
    LoadTestProgram(guest_mem, kBase1);

    // Prepare array of 8 u64s at 0x20000 and output slot at 0x30000 (page 0x30)
    constexpr uint64_t kArrAddr = 0x20000;
    constexpr uint64_t kOutAddr = 0x30000;
    uint64_t expected_sum = 0;
    for (uint64_t i = 0; i < 8; ++i) {
        const uint64_t val = (i + 1) * 1000 + i;
        WriteU64(guest_mem, kArrAddr + i * 8, val);
        expected_sum += val;
    }

    // WriteTrackMap: L0 (2048 pages for 8 MiB), L2 at +2048, L1 at +2100
    std::vector<uint8_t> wt_map(4096, 0);
    constexpr uint32_t kWtL2 = 2048;
    constexpr uint32_t kWtL1 = 2100;

    AotCompilerOptions comp_opts = AotCompilerOptions::Recomp();
    comp_opts.hw_write_track = false;  // test software WriteTrackMap path

    BackgroundTierOptions tier_opts;
    tier_opts.cache_dir = dir;
    tier_opts.cache_config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 1, comp_opts.ToAbiId(), comp_opts.ToIrOptionFlags());
    tier_opts.hot_threshold = 4;
    tier_opts.worker_threads = 1;

    auto read_code = [&](uint64_t pc) -> std::optional<uint32_t> {
        if (pc + 4 > guest_mem.size()) return std::nullopt;
        uint32_t w = 0;
        std::memcpy(&w, guest_mem.data() + pc, sizeof(w));
        return w;
    };

    AotCompiler compiler(comp_opts);
    const AotModuleKey key = MakeKey(0xA7);
    size_t page_reads = 0;
    tier_opts.read_code_block = [&](uint64_t pc, void* dst, size_t bytes) {
        if (bytes > guest_mem.size() || pc > guest_mem.size() - bytes) return false;
        if (bytes == 4096) ++page_reads;
        std::memcpy(dst, guest_mem.data() + pc, bytes);
        return true;
    };

    {
        AotBackgroundTier tier(tier_opts, compiler.MakeCompileCallback(read_code, {}, 0, tier_opts.read_code_block));
        CHECK(AotCompiler::InstallTrampoline(tier));
        CHECK(tier.RegisterModule(kBase1, kModSize, key) == 0);

        // ---- Test 1: Loop + Guest Memory + WriteTrackMap ----
        const uint64_t sum_pc = kBase1 + 0x300;
        for (uint32_t i = 0; i < tier_opts.hot_threshold; ++i) {
            CHECK(tier.LookupOrProfile(sum_pc) == nullptr);
        }
        tier.WaitIdle();
        const uint8_t* sum_host = tier.Lookup(sum_pc);
        CHECK(sum_host != nullptr && page_reads == 1);

        AotGuestState st{};
        st.x[0] = kArrAddr;
        st.x[1] = 8;
        st.x[2] = kOutAddr;
        st.x[30] = 0xDEAD0000ull;  // LR return address
        st.sp = 0x80000;
        st.pc = sum_pc;
        st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
        st.wt_l2_offset = kWtL2;
        st.wt_l1_offset = kWtL1;

        const uint64_t ret_pc = AotCompiler::Execute(tier, st, guest_mem.data(), sum_host);
        CHECK(st.exit == AotExitNone);
        CHECK(ret_pc == 0xDEAD0000ull);
        CHECK(st.x[0] == expected_sum);
        CHECK(ReadU64(guest_mem, kOutAddr) == expected_sum);
        const uint64_t out_page = kOutAddr >> 12;
        CHECK(wt_map[out_page] == 1);
        CHECK(wt_map[kWtL2 + (out_page >> 9)] == 1);
        CHECK(wt_map[kWtL1 + (out_page >> 18)] == 1);

        // ---- Test 2: Caller -> Uncompiled Callee Fallback, Then Patched Native Call ----
        const uint64_t caller_pc = kBase1 + 0x100;
        const uint64_t callee_pc = kBase1 + 0x200;
        for (uint32_t i = 0; i < tier_opts.hot_threshold; ++i) {
            CHECK(tier.LookupOrProfile(caller_pc) == nullptr);
        }
        tier.WaitIdle();
        const uint8_t* caller_host = tier.Lookup(caller_pc);
        CHECK(caller_host != nullptr);
        CHECK(tier.Lookup(callee_pc) == nullptr);

        // 2a: Callee not compiled yet -> must hit fallback stub cleanly
        AotGuestState st2{};
        st2.x[0] = 17;
        st2.x[1] = 5;
        st2.x[30] = 0xBEEF0000ull;
        st2.sp = 0x80000;
        st2.pc = caller_pc;
        st2.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
        st2.wt_l2_offset = kWtL2;
        st2.wt_l1_offset = kWtL1;

        const uint64_t ret2a = AotCompiler::Execute(tier, st2, guest_mem.data(), caller_host);
        CHECK(ret2a == 0);
        CHECK(st2.exit == AotExitUnsupported);
        CHECK(st2.pc == callee_pc);
        CHECK(st2.x[0] == 17);
        CHECK(st2.x[1] == 5);
        CHECK(st2.x[30] == caller_pc + 8);  // BL return address

        // 2b: Promote and compile callee -> slot table atomically patches caller's slot!
        for (uint32_t i = 0; i < tier_opts.hot_threshold; ++i) {
            (void)tier.LookupOrProfile(callee_pc);
        }
        tier.WaitIdle();
        CHECK(tier.Lookup(callee_pc) != nullptr);

        // 2c: Re-execute caller -> full native AOT caller -> callee -> caller return!
        AotGuestState st2c{};
        st2c.x[0] = 17;
        st2c.x[1] = 5;
        st2c.x[30] = 0xBEEF0000ull;
        st2c.sp = 0x80000;
        st2c.pc = caller_pc;
        st2c.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
        st2c.wt_l2_offset = kWtL2;
        st2c.wt_l1_offset = kWtL1;

        const uint64_t ret2c = AotCompiler::Execute(tier, st2c, guest_mem.data(), caller_host);
        CHECK(st2c.exit == AotExitNone);
        CHECK(ret2c == 0xBEEF0000ull);
        CHECK(st2c.x[0] == (17 * 3 + 5) + 100);
        CHECK(st2c.sp == 0x80000);

        CHECK(tier.FlushToDisk() == 1);
        tier.Shutdown();
    }

    // ---- Test 3: 2nd-Boot ASLR Reload (0 compiles, relocated call slots) ----
    {
        constexpr uint64_t kBase2 = 0x500000;  // shifted ASLR base!
        LoadTestProgram(guest_mem, kBase2);

        uint32_t compile_calls = 0;
        auto forbid_compile = [&](const HotFunctionJob&, AotEntry&) -> bool {
            ++compile_calls;
            return false;
        };

        AotBackgroundTier tier2(tier_opts, forbid_compile);
        CHECK(AotCompiler::InstallTrampoline(tier2));
        const size_t restored = tier2.RegisterModule(kBase2, kModSize, key);
        CHECK(restored == 3);  // sum_fn, caller, callee
        CHECK(compile_calls == 0);

        const uint8_t* caller2 = tier2.Lookup(kBase2 + 0x100);
        CHECK(caller2 != nullptr);

        AotGuestState st3{};
        st3.x[0] = 42;
        st3.x[1] = 9;
        st3.x[30] = 0xCAFE0000ull;
        st3.sp = 0x80000;
        st3.pc = kBase2 + 0x100;
        st3.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
        st3.wt_l2_offset = kWtL2;
        st3.wt_l1_offset = kWtL1;

        const uint64_t ret3 = AotCompiler::Execute(tier2, st3, guest_mem.data(), caller2);
        CHECK(st3.exit == AotExitNone);
        CHECK(ret3 == 0xCAFE0000ull);
        CHECK(st3.x[0] == (42 * 3 + 9) + 100);
        CHECK(compile_calls == 0);
        tier2.Shutdown();

        // Simulate a runtime patch outside the original module hash.
        guest_mem[kBase2 + 0x104] ^= 1;
        AotBackgroundTier patched(tier_opts, forbid_compile);
        CHECK(patched.RegisterModule(kBase2, kModSize, key) == 2);
        CHECK(!patched.Lookup(kBase2 + 0x100));
        guest_mem[kBase2 + 0x104] ^= 1;
    }

    std::printf("PASS TestLoopAndWriteTracking + TestCallSlotFallbackAndPatching + TestSecondBootAslrReload\n");

    // ---- Test 4: Cooperative Preemption + Test 5: Real Fastmem Hardware Fault Recovery + Test 6: ClearAll ----
#if defined(_WIN32) || (defined(__linux__) && defined(__x86_64__))
    {
#ifdef _WIN32
        uint8_t* va_mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMemSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        CHECK(va_mem != nullptr);
        DWORD old_prot = 0;
        CHECK(VirtualProtect(va_mem + 0x40000, 0x1000, PAGE_NOACCESS, &old_prot));
#else
        uint8_t* va_mem = static_cast<uint8_t*>(mmap(nullptr, kMemSize, PROT_READ | PROT_WRITE,
                                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        CHECK(va_mem != MAP_FAILED);
        CHECK(mprotect(va_mem + 0x40000, 0x1000, PROT_NONE) == 0);
#endif

        // 1) Long loop at base + 0x400: while (x0 != 0) { x0 -= 1; x1 += 1; } ret
        const uint32_t spin_fn[] = {
            0xB4000080u,  // cbz x0, +0x10 (-> ret)
            0xD1000400u,  // sub x0, x0, #1
            0x91000421u,  // add x1, x1, #1
            0xB5FFFFC0u,  // cbnz x0, -0x08 (-> sub)
            0xD65F03C0u,  // ret
        };
        for (size_t i = 0; i < std::size(spin_fn); ++i) {
            std::memcpy(va_mem + kBase1 + 0x400 + i * 4, &spin_fn[i], 4);
        }

        // 2) Faulting load+store at base + 0x500: ldr x2, [x0]; add x2, x2, #7; str x2, [x1]; mov x0, x2; ret
        const uint32_t fault_rw[] = {
            0xF9400002u,  // ldr x2, [x0]
            0x91001C42u,  // add x2, x2, #7
            0xF9000022u,  // str x2, [x1]
            0xAA0203E0u,  // mov x0, x2
            0xD65F03C0u,  // ret
        };
        for (size_t i = 0; i < std::size(fault_rw); ++i) {
            std::memcpy(va_mem + kBase1 + 0x500 + i * 4, &fault_rw[i], 4);
        }

        AotCompilerOptions prod_opts = AotCompilerOptions::Recomp();
        prod_opts.hw_write_track = true;
        prod_opts.preempt_check = true;
        prod_opts.fastmem_traps = true;

        BackgroundTierOptions prod_tier_opts;
        prod_tier_opts.cache_dir = dir / "prod";
        prod_tier_opts.cache_config =
            MakeDefaultHostConfig(CodegenId::OwnSsaV1, 1, prod_opts.ToAbiId(), prod_opts.ToIrOptionFlags());
        prod_tier_opts.hot_threshold = 2;
        prod_tier_opts.worker_threads = 1;

        auto read_va = [&](uint64_t pc) -> std::optional<uint32_t> {
            if (pc + 4 > kMemSize) return std::nullopt;
            uint32_t w = 0;
            std::memcpy(&w, va_mem + pc, 4);
            return w;
        };

        AotCompiler prod_comp(prod_opts);
        AotBackgroundTier prod_tier(prod_tier_opts,
                                    prod_comp.MakeCompileCallback(read_va, [](uint64_t) { return false; }, 0));
        CHECK(AotCompiler::InstallTrampoline(prod_tier));
        CHECK(prod_tier.RegisterModule(kBase1, kModSize, MakeKey(0xB8)) == 0);

        const uint64_t spin_pc = kBase1 + 0x400;
        const uint64_t fault_pc = kBase1 + 0x500;
        for (uint32_t i = 0; i < prod_tier_opts.hot_threshold; ++i) {
            (void)prod_tier.LookupOrProfile(spin_pc);
            (void)prod_tier.LookupOrProfile(fault_pc);
        }
        prod_tier.WaitIdle();
        const uint8_t* spin_host = prod_tier.Lookup(spin_pc);
        const uint8_t* fault_host = prod_tier.Lookup(fault_pc);
        CHECK(spin_host != nullptr);
        CHECK(fault_host != nullptr);

        // Test 4: Preempt long loop cleanly from another thread
        AotGuestState st4{};
        st4.x[0] = 0xFFFFFFFFull;  // huge iteration count
        st4.x[1] = 0;
        st4.x[30] = 0xDEAD1000ull;
        st4.sp = 0x80000;
        st4.pc = spin_pc;
        std::thread interrupter([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            std::atomic_ref<uint32_t>(st4.halt).store(1, std::memory_order_release);
        });
        const uint64_t ret4 = AotCompiler::Execute(prod_tier, st4, va_mem, spin_host);
        interrupter.join();
        CHECK(ret4 == 0);
        CHECK(st4.exit == AotExitPreempt);
        CHECK(st4.x[1] > 0);
        CHECK(st4.x[0] + st4.x[1] == 0xFFFFFFFFull);  // exact loop invariant preserved!

        // Test 5: Recover a read and a write on a protected page via the OS fault handler
        struct SoftMemCtx {
            uint64_t read_val = 0x123456789ABCDEF0ull;
            uint64_t written_addr = 0;
            uint64_t written_val = 0;
            uint32_t read_faults = 0;
            uint32_t write_faults = 0;
        } soft_ctx;
        auto soft_fallback = [](AotGuestState* st, uint64_t vaddr, uint64_t info, uint64_t* buf) -> uint32_t {
            SoftMemCtx* ctx = reinterpret_cast<SoftMemCtx*>(st->mem_ctx);
            const bool is_write = (info & 0x100u) != 0;
            if (!is_write) {
                ++ctx->read_faults;
                buf[0] = ctx->read_val;
            } else {
                ++ctx->write_faults;
                ctx->written_addr = vaddr;
                ctx->written_val = buf[0];
            }
            return 0;
        };
        AotGuestState st5{};
        st5.x[0] = 0x40000;
        st5.x[1] = 0x40008;
        st5.x[30] = 0xDEAD2000ull;
        st5.sp = 0x80000;
        st5.pc = fault_pc;
        st5.mem_ctx = reinterpret_cast<uint64_t>(&soft_ctx);
        st5.mem_fallback = reinterpret_cast<uint64_t>(+soft_fallback);
        const uint64_t ret5 = AotCompiler::Execute(prod_tier, st5, va_mem, fault_host);
        CHECK(st5.exit == AotExitNone);
        CHECK(ret5 == 0xDEAD2000ull);
        CHECK(soft_ctx.read_faults == 1);
        CHECK(soft_ctx.write_faults == 1);
        CHECK(soft_ctx.written_addr == 0x40008);
        CHECK(soft_ctx.written_val == 0x123456789ABCDEF7ull);
        CHECK(st5.x[0] == 0x123456789ABCDEF7ull);

        // Test 6: ClearAll() revokes everything cleanly
        prod_tier.ClearAll();
        CHECK(prod_tier.Lookup(spin_pc) == nullptr);
        CHECK(prod_tier.Lookup(fault_pc) == nullptr);

        prod_tier.Shutdown();
#ifdef _WIN32
        CHECK(VirtualFree(va_mem, 0, MEM_RELEASE));
#else
        CHECK(munmap(va_mem, kMemSize) == 0);
#endif
        std::printf("PASS TestPreemption + TestFastmemFaultRecovery + TestClearAll\n");
    }
#endif
}

// ---- Series 27 tests: O(1) RIP-rel jump table, fast direct SVC, GFNI/AVX2 RBIT, REV16, cross-page write-track ----
AOT_TEST_NOINLINE void TestSeries27Features(const std::filesystem::path& dir) {
    constexpr uint32_t kWtL2 = 2048;
    constexpr uint32_t kWtL1 = 2100;
    {
        constexpr uint64_t kMemSize = 0x100000;
        std::vector<uint8_t> mem_buf(kMemSize, 0);
        uint8_t* mem = mem_buf.data();
        constexpr uint64_t kModBase = 0x10000;
        constexpr uint64_t kModSize = 0x10000;
        const auto put32 = [&](uint64_t addr, uint32_t w) { std::memcpy(mem + addr, &w, 4); };
        const auto read_va = [&](uint64_t pc) -> std::optional<uint32_t> {
            if (pc + 4 > kMemSize) return std::nullopt;
            uint32_t w = 0;
            std::memcpy(&w, mem + pc, 4);
            return w;
        };
        const auto read_blk = [&](uint64_t pc, void* dst, size_t sz) -> bool {
            if (pc + sz > kMemSize) return false;
            std::memcpy(dst, mem + pc, sz);
            return true;
        };

        // 1) Dense 8-case switch (exercises O(1) RIP-relative 32-bit jump table)
        // Table at 0x10040: 8 uint8_t offsets (in instructions from base 0x10140)
        // Entry at 0x10100:
        //   cmp x0, #7              (f1001c1f)
        //   b.hi +0x5c -> 0x10160   (540002e8)  ; default: mov x0, #99; ret
        //   adrp x1, 0x10000        (90000001)
        //   add x1, x1, #0x40       (91010021)
        //   ldrb w2, [x1, x0]       (38606822)
        //   adr x3, 0x10140         (10000163)  ; PC=0x10114, +0x2c = 0x10140 -> imm=0x2c: immlo=0, immhi=11 -> 10000163
        //   add x3, x3, x2, lsl #3  (8b020c63)  ; each case is 8 bytes (2 insts) -> shift 3!
        //   br x3                   (d61f0060)
        // Cases at 0x10140 + k*8 (k=0..7): mov x0, #(10+k); ret
        // Default at 0x10180: mov x0, #99; ret
        for (uint8_t k = 0; k < 8; ++k) mem[0x10040 + k] = k;
        put32(0x10100, 0xf1001c1fu);  // cmp x0, #7
        put32(0x10104, 0x540003e8u);  // b.hi 0x10180 (+0x7c = 31*4 -> imm19=31 -> 31<<5=0x3e0)
        put32(0x10108, 0x90000001u);  // adrp x1, 0x10000
        put32(0x1010c, 0x91010021u);  // add x1, x1, #0x40
        put32(0x10110, 0x38606822u);  // ldrb w2, [x1, x0]
        put32(0x10114, 0x10000163u);  // adr x3, 0x10140 (+0x2c)
        put32(0x10118, 0x8b020c63u);  // add x3, x3, x2, lsl #3
        put32(0x1011c, 0xd61f0060u);  // br x3
        for (uint32_t k = 0; k < 8; ++k) {
            put32(0x10140 + k * 8, 0xd2800000u | ((10u + k) << 5));  // mov x0, #(10+k)
            put32(0x10144 + k * 8, 0xd65f03c0u);                     // ret
        }
        put32(0x10180, 0xd2800c60u);  // mov x0, #99
        put32(0x10184, 0xd65f03c0u);  // ret

        // 2) Fast direct SVC 0x10 (GetCurrentProcessorNumber) and SVC 0x1E (GetSystemTick)
        put32(0x10200, 0xd4000201u);  // svc #0x10
        put32(0x10204, 0xd65f03c0u);  // ret
        put32(0x10210, 0xd40003c1u);  // svc #0x1e
        put32(0x10214, 0xd65f03c0u);  // ret

        // 3) VectorReverseBits (RBIT V0.16B, V0.16B) + ByteReverseHalf (REV16 W0, W0)
        put32(0x10220, 0x6e605800u);  // rbit v0.16b, v0.16b
        put32(0x10224, 0x5ac00400u);  // rev16 w0, w0
        put32(0x10228, 0xd65f03c0u);  // ret

        // 4) Cross-page 8-byte store for WriteTrack fast-path (checks page and page + 1)
        put32(0x10240, 0xf9000001u);  // str x1, [x0]
        put32(0x10244, 0xd65f03c0u);  // ret

        // 5) Indirect BLR caller -> targets via shared dispatch table (preserve X30 in X19)
        put32(0x10260, 0xaa1e03f3u);  // mov x19, x30
        put32(0x10264, 0xd63f0020u);  // blr x1
        put32(0x10268, 0x91000400u);  // add x0, x0, #1
        put32(0x1026c, 0xaa1303feu);  // mov x30, x19
        put32(0x10270, 0xd65f03c0u);  // ret

        AotCompilerOptions s27_opts = AotCompilerOptions::Strict();
        s27_opts.preempt_check = true;
        s27_opts.fastmem_traps = true;
        s27_opts.local_branch = true;
        s27_opts.hw_write_track = false;

        BackgroundTierOptions s27_tier_opts;
        s27_tier_opts.cache_dir = dir / "s27";
        s27_tier_opts.cache_config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 20, s27_opts.ToAbiId(), s27_opts.ToIrOptionFlags());
        s27_tier_opts.hot_threshold = 2;
        s27_tier_opts.worker_threads = 1;
        s27_tier_opts.read_code_block = read_blk;

        AotCompiler s27_comp(s27_opts);
        AotBackgroundTier s27_tier(s27_tier_opts,
                                   s27_comp.MakeCompileCallback(read_va, [](uint64_t) { return false; }, 0, read_blk));
        CHECK(AotCompiler::InstallTrampoline(s27_tier));
        CHECK(s27_tier.RegisterModule(kModBase, kModSize, MakeKey(0x27)) == 0);

        const uint64_t pcs[] = {0x10100, 0x10200, 0x10210, 0x10220, 0x10240, 0x10260};
        for (uint64_t p : pcs) {
            for (int k = 0; k < 2; ++k) (void)s27_tier.LookupOrProfile(p);
        }
        s27_tier.WaitIdle();
        for (uint64_t p : pcs) CHECK(s27_tier.Lookup(p) != nullptr);

        std::vector<uint8_t> wt_map(0x200, 1);

        // Verify dense O(1) jump table for all 8 cases + out-of-bounds default
        for (uint64_t cidx = 0; cidx <= 9; ++cidx) {
            AotGuestState st{};
            st.x[0] = cidx;
            st.x[30] = 0xDEAD2700ull;
            st.sp = 0x80000;
            st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
            const uint64_t ret = AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(0x10100));
            CHECK(st.exit == AotExitNone);
            CHECK(ret == 0xDEAD2700ull);
            CHECK(st.x[0] == (cidx < 8 ? 10 + cidx : 99));
        }

        // Verify fast direct SVC 0x10 & 0x1E (and fallback when fast_svc == 0)
        {
            AotGuestState st{};
            st.x[30] = 0xDEAD2710ull;
            st.sp = 0x80000;
            st.core_index = 2;
            st.fast_svc = &TestClock;
            st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
            CHECK(AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(0x10200)) == 0xDEAD2710ull);
            CHECK(st.exit == AotExitNone);
            CHECK(st.x[0] == 2);
            CHECK(AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(0x10210)) == 0xDEAD2710ull);
            CHECK(st.exit == AotExitNone);
            CHECK(st.x[0] == 0x1122334455667788ull);
            // Fallback when fast_svc == 0
            st.fast_svc = 0;
            CHECK(AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(0x10210)) == 0);
            CHECK(st.exit == AotExitSvc);
            CHECK(st.svc_number == 0x1Eu);
            CHECK(st.pc == 0x10214);
        }

        // Verify RBIT V0.16B + REV16 W0
        {
            AotGuestState st{};
            st.x[0] = 0x12345678ull;
            st.v[0][0] = 0x0102040810204080ull;
            st.v[0][1] = 0x1337C0DECAFEBABEull;
            st.x[30] = 0xDEAD2720ull;
            st.sp = 0x80000;
            st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
            CHECK(AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(0x10220)) == 0xDEAD2720ull);
            CHECK(st.exit == AotExitNone);
            CHECK(st.x[0] == 0x34127856ull);
            auto rev_byte = [](uint8_t b) {
                uint8_t r = 0;
                for (int i = 0; i < 8; ++i) r = static_cast<uint8_t>((r << 1) | ((b >> i) & 1));
                return r;
            };
            uint64_t exp0 = 0, exp1 = 0;
            for (int b = 0; b < 8; ++b) {
                exp0 |= uint64_t{rev_byte(static_cast<uint8_t>(0x0102040810204080ull >> (8 * b)))} << (8 * b);
                exp1 |= uint64_t{rev_byte(static_cast<uint8_t>(0x1337C0DECAFEBABEull >> (8 * b)))} << (8 * b);
            }
            CHECK(st.v[0][0] == exp0);
            CHECK(st.v[0][1] == exp1);
        }

        // Verify cross-page WriteTrack fast-path marks BOTH pages (page 0x50 and 0x51)
        {
            std::fill(wt_map.begin(), wt_map.end(), 1);
            wt_map[0x50] = 0;
            wt_map[0x51] = 0;
            AotGuestState st{};
            st.x[0] = 0x50FFC;  // straddles page 0x50 (4 bytes) and page 0x51 (4 bytes)
            st.x[1] = 0xDEADBEEFCAFEBABEull;
            st.x[30] = 0xDEAD2740ull;
            st.sp = 0x80000;
            st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
            CHECK(AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(0x10240)) == 0xDEAD2740ull);
            CHECK(st.exit == AotExitNone);
            CHECK(wt_map[0x50] == 1);
            CHECK(wt_map[0x51] == 1);
        }

        // Verify BLR dispatch + revocation
        {
            AotGuestState st{};
            st.x[0] = 5;
            st.x[1] = 0x10100;  // BLR into the 8-case switch function!
            st.x[30] = 0xDEAD2760ull;
            st.sp = 0x80000;
            st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
            CHECK(AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(0x10260)) == 0xDEAD2760ull);
            CHECK(st.exit == AotExitNone);
            CHECK(st.x[0] == 16);  // switch(5) = 15, +1 = 16
            // Revoke target and confirm entry is revoked so BLR exits cleanly
            s27_tier.InvalidateRange(0x10100, 4);
            st.x[0] = 5;
            st.x[1] = 0x10100;
            CHECK(AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(0x10260)) == 0);
            CHECK(st.exit == AotExitIndirect);
            CHECK(st.pc == 0x10100);
        }

        // Regression: XMM-backed GPR pins (solo + paired lanes 0/1) with narrow STRB/STRH/STRW
        // Must never emit 32-bit vmovd for 1/2-byte stores (corrupting neighbor bytes) or lane 0 for lane 1 STRW.
        {
            const uint32_t narrow_fn[] = {
                // 4x ldp/stp x10,x11 + 4x ldr/str x12 to guarantee paired (x10,x11) and solo (x12) XMM-GPR pins
                0xA9402C0Au, 0xA9002C2Au,
                0xA9402C0Au, 0xA9002C2Au,
                0xA9402C0Au, 0xA9002C2Au,
                0xA9402C0Au, 0xA9002C2Au,
                0xF940080Cu, 0xF900082Cu,
                0xF940080Cu, 0xF900082Cu,
                0xF940080Cu, 0xF900082Cu,
                0xF940080Cu, 0xF900082Cu,
                // Narrow stores using forwarded values from XMM-backed GPRs (lanes 0, 1, and solo)
                0x3900004Au,  // strb w10, [x2, #0]
                0x7900084Au,  // strh w10, [x2, #4]
                0x3900204Bu,  // strb w11, [x2, #8]
                0x7900184Bu,  // strh w11, [x2, #12]
                0xB900104Bu,  // str  w11, [x2, #16]
                0x3900604Cu,  // strb w12, [x2, #24]
                0x7900384Cu,  // strh w12, [x2, #28]
                0xD65F03C0u,  // ret
            };
            const uint64_t narrow_pc = 0x102A0;
            for (size_t i = 0; i < std::size(narrow_fn); ++i) {
                std::memcpy(mem + narrow_pc + i * 4, &narrow_fn[i], 4);
            }
            for (uint32_t i = 0; i < 2; ++i) {
                (void)s27_tier.LookupOrProfile(narrow_pc);
            }
            s27_tier.WaitIdle();
            CHECK(s27_tier.Lookup(narrow_pc) != nullptr);

            const uint64_t src = 0x52000;
            const uint64_t dst = 0x52040;
            const uint64_t out = 0x52080;
            const uint64_t v10 = 0x1122334455667788ull;
            const uint64_t v11 = 0x99AABBCCDDEEFF12ull;
            const uint64_t v12 = 0xCAFEBABE1337C0DEull;
            std::memcpy(mem + src + 0, &v10, 8);
            std::memcpy(mem + src + 8, &v11, 8);
            std::memcpy(mem + src + 16, &v12, 8);
            std::memset(mem + out, 0xAA, 32);

            AotGuestState st{};
            st.x[0] = src;
            st.x[1] = dst;
            st.x[2] = out;
            st.x[30] = 0xDEAD2780ull;
            st.sp = 0x80000;
            st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
            CHECK(AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(narrow_pc)) == 0xDEAD2780ull);
            CHECK(st.exit == AotExitNone);

            // Check exact written bytes and untouched 0xAA sentinels
            CHECK(mem[out + 0] == 0x88 && mem[out + 1] == 0xAA && mem[out + 2] == 0xAA && mem[out + 3] == 0xAA);
            CHECK(mem[out + 4] == 0x88 && mem[out + 5] == 0x77 && mem[out + 6] == 0xAA && mem[out + 7] == 0xAA);
            CHECK(mem[out + 8] == 0x12 && mem[out + 9] == 0xAA && mem[out + 10] == 0xAA && mem[out + 11] == 0xAA);
            CHECK(mem[out + 12] == 0x12 && mem[out + 13] == 0xFF && mem[out + 14] == 0xAA && mem[out + 15] == 0xAA);
            uint32_t w11_out = 0;
            std::memcpy(&w11_out, mem + out + 16, 4);
            CHECK(w11_out == 0xDDEEFF12u);
            CHECK(mem[out + 20] == 0xAA && mem[out + 21] == 0xAA && mem[out + 22] == 0xAA && mem[out + 23] == 0xAA);
            CHECK(mem[out + 24] == 0xDE && mem[out + 25] == 0xAA && mem[out + 26] == 0xAA && mem[out + 27] == 0xAA);
            CHECK(mem[out + 28] == 0xDE && mem[out + 29] == 0xC0 && mem[out + 30] == 0xAA && mem[out + 31] == 0xAA);
        }

        // Regression: MRS x0, CNTPCT_EL0 must use the 19.2 MHz wall-clock callback (fast_svc 0x1E), not raw rdtsc
        {
            const uint32_t cntpct_fn[] = {
                0xD53BE020u,  // mrs x0, cntpct_el0
                0xD65F03C0u,  // ret
            };
            const uint64_t cntpct_pc = 0x10320;
            for (size_t i = 0; i < std::size(cntpct_fn); ++i) {
                std::memcpy(mem + cntpct_pc + i * 4, &cntpct_fn[i], 4);
            }
            for (uint32_t i = 0; i < 2; ++i) {
                (void)s27_tier.LookupOrProfile(cntpct_pc);
            }
            s27_tier.WaitIdle();
            CHECK(s27_tier.Lookup(cntpct_pc) != nullptr);

            uint64_t fake_ticks = 0x000000123456789Aull;
            AotGuestState st{};
            st.x[30] = 0xDEAD2790ull;
            st.sp = 0x80000;
            st.svc_ctx = reinterpret_cast<uint64_t>(&fake_ticks);
            st.fast_svc = &TestClock;
            CHECK(AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(cntpct_pc)) == 0xDEAD2790ull);
            CHECK(st.exit == AotExitNone);
            CHECK(st.x[0] == fake_ticks);
        }

        // Regression: FPFixedU64ToDouble/Single (UCVTF) must allocate scratch GPRs BEFORE the internal
        // `js big_u` branch; otherwise under GPR pressure (local pins + live loop bound), ScratchGpr()
        // evicts a live value to a stack slot only inside the negative branch, leaving garbage on the
        // positive path (Absolum infinite loop in 0x8025dbd0).
        {
            const uint32_t ucvtf_loop_fn[] = {
                // Warm up x8 and x9 so ChoosePins assigns both as local GPR pins (r11, r10),
                // leaving only 4 free GPRs (rax, rcx, rdx, r9) for the loop body.
                0xAA1F03E8u,  // mov x8, xzr
                0xD2801509u,  // mov x9, #0xa8
                0xAA1F03EAu,  // mov x10, xzr
                0x1100066Bu,  // add w11, w19, #1
                0x9102636Cu,  // add x12, x27, #0x98
                0xD283D70Du,  // mov x13, #0x1eb8
                0xF2BD70ADu,  // movk x13, #0xeb85, lsl #16
                0xF2D70A2Du,  // movk x13, #0xb851, lsl #32
                0xF2E7F5CDu,  // movk x13, #0x3fae, lsl #48
                // Loop header (+0x24): x11, x10, x13, x14 all live across ucvtf d0, x14
                0xF84A858Eu,  // ldr x14, [x12], #0xa8
                0x9100054Au,  // add x10, x10, #1
                0x9E6701A1u,  // fmov d1, x13
                0xEB0A017Fu,  // cmp x11, x10
                0x9B0A7DCEu,  // mul x14, x14, x10
                0x9E6301C0u,  // ucvtf d0, x14
                0x1E610800u,  // fmul d0, d0, d1
                0x9E79000Eu,  // fcvtzu x14, d0
                0x8B0E0108u,  // add x8, x8, x14
                0x8B090108u,  // add x8, x8, x9  (keeps x9 hot in loop -> pinned to r10)
                0x91000529u,  // add x9, x9, #1  (keeps x9 hot in loop -> pinned to r10)
                0x54FFFE81u,  // b.ne #-0x30 (back to ldr x14)
                0xAA0803E0u,  // mov x0, x8
                0xD65F03C0u,  // ret
            };
            const uint64_t ucvtf_pc = 0x10400;
            for (size_t i = 0; i < std::size(ucvtf_loop_fn); ++i) {
                std::memcpy(mem + ucvtf_pc + i * 4, &ucvtf_loop_fn[i], 4);
            }
            for (uint32_t i = 0; i < 2; ++i) (void)s27_tier.LookupOrProfile(ucvtf_pc);
            s27_tier.WaitIdle();
            CHECK(s27_tier.Lookup(ucvtf_pc) != nullptr);

            for (uint64_t k = 0; k < 4; ++k) {
                const uint64_t v = 1000 + k * 500;
                std::memcpy(mem + 0x30000 + 0x98 + k * 0xa8, &v, 8);
            }
            AotGuestState st{};
            st.x[19] = 3;
            st.x[27] = 0x30000;
            st.x[30] = 0xDEAD27B0ull;
            st.sp = 0x80000;
            st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
            std::thread wd([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                std::atomic_ref<uint32_t>(st.halt).store(1, std::memory_order_release);
            });
            const uint64_t r = AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(ucvtf_pc));
            wd.join();
            CHECK(r == 0xDEAD27B0ull);
            CHECK(st.exit == AotExitNone);
            CHECK(st.x[10] == 4 && st.x[11] == 4);
        }

        // Regression: Pass D (stp_mem_pair) must not re-pair a store k2 that already hosts a
        // fused pair from k1; otherwise `stp x22, x21, [x29, #-0x58]; mov x22, xzr; stur x20, [x29, #-0x48]`
        // skips k2 and silently drops the [x29, #-0x58] store of x22 (Atelier Yumia 0x820890a0).
        {
            const uint32_t stp_triple_fn[] = {
                0xA93AD7B6u,  // stp x22, x21, [x29, #-0x58]
                0xAA1F03F6u,  // mov x22, xzr
                0xF81B83B4u,  // stur x20, [x29, #-0x48]
                0xD65F03C0u,  // ret
            };
            const uint64_t stp_pc = 0x10480;
            for (size_t i = 0; i < std::size(stp_triple_fn); ++i) {
                std::memcpy(mem + stp_pc + i * 4, &stp_triple_fn[i], 4);
            }
            for (uint32_t i = 0; i < 2; ++i) (void)s27_tier.LookupOrProfile(stp_pc);
            s27_tier.WaitIdle();
            CHECK(s27_tier.Lookup(stp_pc) != nullptr);

            const uint64_t fp = 0x40100;
            const uint64_t sentinel = 0xBADBADBADBADBADBull;
            std::memcpy(mem + fp - 0x58, &sentinel, 8);
            std::memcpy(mem + fp - 0x50, &sentinel, 8);
            std::memcpy(mem + fp - 0x48, &sentinel, 8);
            AotGuestState st{};
            st.x[20] = 0x2020202020202020ull;
            st.x[21] = 0x2121212121212121ull;
            st.x[22] = 0x2222222222222222ull;
            st.x[29] = fp;
            st.x[30] = 0xDEAD27C0ull;
            st.sp = 0x80000;
            st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
            CHECK(AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(stp_pc)) == 0xDEAD27C0ull);
            CHECK(st.exit == AotExitNone);
            uint64_t v22 = 0, v21 = 0, v20 = 0;
            std::memcpy(&v22, mem + fp - 0x58, 8);
            std::memcpy(&v21, mem + fp - 0x50, 8);
            std::memcpy(&v20, mem + fp - 0x48, 8);
            CHECK(v22 == 0x2222222222222222ull);
            CHECK(v21 == 0x2121212121212121ull);
            CHECK(v20 == 0x2020202020202020ull);
            CHECK(st.x[22] == 0);
        }

        // Regression: mem64_to_xmm_gpr (and ldp_pair) advance the write to the XMM-backed GPR pin
        // from A64SetX (u) to A64ReadMemory64 (k). If an earlier A64GetX(gg) has a live alias with
        // last[j] > k (e.g. `ldr x20, [x20, #8]` or interleaved store of old x20), writing X(hx) at k
        // clobbered the live alias (Super Mario Bros. Wonder boot crash).
        {
            const uint32_t mem64_xmm_fn[] = {
                // Warm up solo copy64_score on x20 (>= 4 copy64 ops, 0 other ops)
                0xF9400014u,  // ldr x20, [x0, #0]
                0xF9000034u,  // str x20, [x1, #0]
                0xF9400414u,  // ldr x20, [x0, #8]
                0xF9000434u,  // str x20, [x1, #8]
                // Post-index load into x20 using x20 as base? No, test live alias:
                // ldr x20, [x0, #16] + str x20, [x1, #16]
                0xF9400814u,  // ldr x20, [x0, #16]
                0xF9000834u,  // str x20, [x1, #16]
                // Store old x20 after reading new x20 via ldr/stp pattern
                0xF9400C14u,  // ldr x20, [x0, #24]
                0xF9000C34u,  // str x20, [x1, #24]
                0xD65F03C0u,  // ret
            };
            const uint64_t mx_pc = 0x104C0;
            for (size_t i = 0; i < std::size(mem64_xmm_fn); ++i) {
                std::memcpy(mem + mx_pc + i * 4, &mem64_xmm_fn[i], 4);
            }
            for (uint32_t i = 0; i < 2; ++i) (void)s27_tier.LookupOrProfile(mx_pc);
            s27_tier.WaitIdle();
            CHECK(s27_tier.Lookup(mx_pc) != nullptr);

            const uint64_t src = 0x41000, dst = 0x42000;
            for (uint64_t k = 0; k < 4; ++k) {
                const uint64_t val = 0x1111000000000000ull + k;
                std::memcpy(mem + src + k * 8, &val, 8);
            }
            AotGuestState st{};
            st.x[0] = src;
            st.x[1] = dst;
            st.x[30] = 0xDEAD27D0ull;
            st.sp = 0x80000;
            st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
            CHECK(AotCompiler::Execute(s27_tier, st, mem, s27_tier.Lookup(mx_pc)) == 0xDEAD27D0ull);
            CHECK(st.exit == AotExitNone);
            for (uint64_t k = 0; k < 4; ++k) {
                uint64_t got = 0;
                std::memcpy(&got, mem + dst + k * 8, 8);
                CHECK(got == 0x1111000000000000ull + k);
            }
            CHECK(st.x[20] == 0x1111000000000003ull);
        }

        // HLE memset recognizer & native AVX2/AVX-512 emitter:
        // Verify a multi-block AArch64 NEON memset(x0=dst, w1=byte, x2=len) matches IrInterp::BehavesAsMemset,
        // runs natively with exact write-track marks across lengths/alignments, and rejects non-byte fill routines.
        {
            const uint32_t neon_memset_fn[] = {
                0x4E010C20u,  // dup v0.16b, w1
                0xAA0003E3u,  // mov x3, x0
                0xAA0203E4u,  // mov x4, x2
                0xF101009Fu,  // cmp x4, #64
                0x540000C3u,  // b.lo tail
                0xAC810060u,  // stp q0, q0, [x3], #32
                0xAC810060u,  // stp q0, q0, [x3], #32
                0xF1010084u,  // subs x4, x4, #64
                0xF101009Fu,  // cmp x4, #64
                0x54FFFF82u,  // b.hs loop64
                0xB4000084u,  // cbz x4, done
                0x38001461u,  // strb w1, [x3], #1
                0xF1000484u,  // subs x4, x4, #1
                0x54FFFFC1u,  // b.ne tail_loop
                0xD65F03C0u,  // ret
            };
            const uint64_t ms_pc = 0x10500;
            for (size_t i = 0; i < std::size(neon_memset_fn); ++i) {
                std::memcpy(mem + ms_pc + i * 4, &neon_memset_fn[i], 4);
            }
            // Directly confirm HleMemsetEligible + BehavesAsMemset matched
            {
                Internal::SlotTable st_slots;
                Internal::FunctionIR fn_ir = Internal::BuildFunction(ms_pc, 0, read_va, st_slots, [](uint64_t) { return false; });
                CHECK(fn_ir.error.empty());
                AotCompilerOptions co = AotCompilerOptions::Recomp();
                co.hw_write_track = false;
                co.preempt_check = true;
                co.fastmem_traps = true;
                Internal::CompiledBlob blob;
                CHECK(Internal::CompileFunctionX64(std::move(fn_ir), co, blob).empty());
                CHECK(blob.hle_memcpy);  // true when HLE memcpy or HLE memset fast path was emitted
            }
            // Negative test: dup v0.2d, x1 (0x4E080C20) is a 64-bit fill, NOT byte memset -> must be rejected
            {
                const uint64_t bad_pc = 0x10560;
                uint32_t bad_fn[15];
                std::memcpy(bad_fn, neon_memset_fn, sizeof(bad_fn));
                bad_fn[0] = 0x4E080C20u;  // dup v0.2d, x1
                for (size_t i = 0; i < std::size(bad_fn); ++i) {
                    std::memcpy(mem + bad_pc + i * 4, &bad_fn[i], 4);
                }
                Internal::SlotTable st_slots;
                Internal::FunctionIR fn_ir = Internal::BuildFunction(bad_pc, 0, read_va, st_slots, [](uint64_t) { return false; });
                CHECK(fn_ir.error.empty());
                AotCompilerOptions co = AotCompilerOptions::Recomp();
                co.hw_write_track = false;
                Internal::CompiledBlob blob;
                CHECK(Internal::CompileFunctionX64(std::move(fn_ir), co, blob).empty());
                CHECK(!blob.hle_memcpy);
            }

            // This routine returns immediately for lengths >= 2048. Every old
            // sample passed because the largest tested length was only 1025.
            {
                const uint64_t special_pc = 0x105C0;
                const uint32_t prefix[] = {0xF120005Fu, 0x54000202u}; // cmp x2,#2048; b.hs extra_ret
                const uint32_t ret = 0xD65F03C0u;
                std::memcpy(mem + special_pc, prefix, sizeof(prefix));
                std::memcpy(mem + special_pc + sizeof(prefix), neon_memset_fn, sizeof(neon_memset_fn));
                std::memcpy(mem + special_pc + sizeof(prefix) + sizeof(neon_memset_fn), &ret, sizeof(ret));
                Internal::SlotTable slots;
                Internal::FunctionIR fn_ir = Internal::BuildFunction(special_pc, 0, read_va, slots, [](uint64_t) { return false; });
                CHECK(fn_ir.error.empty());
                Internal::CompiledBlob blob;
                CHECK(Internal::CompileFunctionX64(std::move(fn_ir), AotCompilerOptions::Recomp(), blob).empty());
                CHECK(!blob.hle_memcpy);
            }

            // Execute through a tier with hle_mem=true across lengths & alignments + verify write-track marks
            AotCompilerOptions hle_opts = AotCompilerOptions::Recomp();
            hle_opts.hw_write_track = false;
            hle_opts.preempt_check = true;
            hle_opts.fastmem_traps = true;
            BackgroundTierOptions hle_tier_opts;
            hle_tier_opts.hot_threshold = 2;
            hle_tier_opts.cache_dir = dir / "hle_memset_cache";
            hle_tier_opts.cache_config = MakeDefaultHostConfig(
                CodegenId::OwnSsaV1, 27, hle_opts.ToAbiId(), hle_opts.ToIrOptionFlags());
            AotCompiler hle_comp(hle_opts);
            AotBackgroundTier hle_tier(hle_tier_opts, hle_comp.MakeCompileCallback(read_va, {}, 0, read_blk));
            CHECK(AotCompiler::InstallTrampoline(hle_tier));
            AotModuleKey hle_key{};
            hle_key.build_id[0] = 0x27;
            hle_key.nso_hash = 0x27272727ull;
            hle_tier.RegisterModule(kModBase, kModSize, hle_key);
            for (uint32_t i = 0; i < 2; ++i) (void)hle_tier.LookupOrProfile(ms_pc);
            hle_tier.WaitIdle();
            CHECK(hle_tier.Lookup(ms_pc) != nullptr);

            const uint64_t test_lens[] = {0, 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 48, 64, 65, 127, 128, 129, 256, 513, 4099};
            const uint64_t test_offs[] = {0, 3, 7};
            for (uint64_t len : test_lens) {
                for (uint64_t off : test_offs) {
                    const uint64_t buf_base = 0x50000;
                    const uint64_t guard = 64;
                    const uint64_t dst = buf_base + guard + off;
                    std::memset(mem + buf_base, 0xEE, len + 2 * guard + 16);
                    std::fill(wt_map.begin(), wt_map.end(), uint8_t{0});
                    AotGuestState st{};
                    st.x[0] = dst;
                    st.x[1] = 0xDEAD005Aull;  // non-zero upper bits; must fill with 0x5A
                    st.x[2] = len;
                    st.x[19] = 0x19191919ull;
                    st.x[30] = 0xDEAD27E0ull;
                    st.sp = 0x80000;
                    st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                    st.wt_l2_offset = static_cast<uint32_t>(kWtL2);
                    st.wt_l1_offset = static_cast<uint32_t>(kWtL1);
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, hle_tier.Lookup(ms_pc)) == 0xDEAD27E0ull);
                    CHECK(st.exit == AotExitNone);
                    CHECK(st.x[0] == dst);
                    CHECK(st.x[19] == 0x19191919ull);
                    CHECK(st.sp == 0x80000);
                    for (uint64_t k = 0; k < guard + off; ++k) CHECK(mem[buf_base + k] == 0xEE);
                    for (uint64_t k = 0; k < len; ++k) CHECK(mem[dst + k] == 0x5A);
                    for (uint64_t k = 0; k < guard; ++k) CHECK(mem[dst + len + k] == 0xEE);
                    if (len > 0) {
                        for (uint64_t pg = dst >> 12; pg <= (dst + len - 1) >> 12; ++pg) {
                            CHECK(wt_map[pg] != 0);
                            CHECK(wt_map[kWtL2 + (pg >> 9)] != 0);
                            CHECK(wt_map[kWtL1 + (pg >> 18)] != 0);
                        }
                    }
                }
            }
            hle_tier.Shutdown();
        }

        // ---- Test: Unmapped high-address store swallowed by MemFallback must not OOB WriteTrackWithMap,
        //            plus LDXR X0,[X0] aliasing & LDXR/STXR size-mismatch safety ----
        {
            // Function 1: str x1, [x0]; ret
            const uint64_t oob_pc = 0x10700;
            const uint32_t oob_fn[] = {
                0xF9000001u,  // str x1, [x0]
                0xD65F03C0u,  // ret
            };
            for (size_t i = 0; i < std::size(oob_fn); ++i) std::memcpy(mem + oob_pc + i * 4, &oob_fn[i], 4);
            // Function 2: mov x3, x0; ldxr x0, [x0]; stxr w2, x1, [x3]; ret
            const uint64_t alias_pc = 0x10720;
            const uint32_t alias_fn[] = {
                0xAA0003E3u,  // mov x3, x0
                0xC85F7C00u,  // ldxr x0, [x0]  (va == dst aliasing!)
                0xC8027C61u,  // stxr w2, x1, [x3]
                0xD65F03C0u,  // ret
            };
            for (size_t i = 0; i < std::size(alias_fn); ++i) std::memcpy(mem + alias_pc + i * 4, &alias_fn[i], 4);
            // Function 3: ldxr w0, [x3]; stxr w2, x1, [x3]; ret  (size mismatch -> must fail with w2==1!)
            const uint64_t mismatch_pc = 0x10740;
            const uint32_t mismatch_fn[] = {
                0x885F7C60u,  // ldxr w0, [x3]
                0xC8027C61u,  // stxr w2, x1, [x3]
                0xD65F03C0u,  // ret
            };
            for (size_t i = 0; i < std::size(mismatch_fn); ++i) std::memcpy(mem + mismatch_pc + i * 4, &mismatch_fn[i], 4);
            // Function 4: frsqrts v0.4s, v1.4s, v2.4s; ret  (intermediate a*b > FLT_MAX but (3-a*b)/2 finite!)
            const uint64_t rsqrts_pc = 0x10760;
            const uint32_t rsqrts_fn[] = {
                0x4EA2FC20u,  // frsqrts v0.4s, v1.4s, v2.4s
                0xD65F03C0u,  // ret
            };
            for (size_t i = 0; i < std::size(rsqrts_fn); ++i) std::memcpy(mem + rsqrts_pc + i * 4, &rsqrts_fn[i], 4);
            // Function 5: page_base_reg + EvictGpr(0) (STXR/UDIV) + subsequent LDP from same ADRP page!
            // ADRP x9, 0x52000 (from PC=0x10780 -> page delta +0x42 = 0x42<<12; immlo=2, immhi=0x10)
            const uint64_t pbase_pc = 0x10780;
            const uint32_t pbase_fn[] = {
                0xD0000209u,  // adrp x9, #0x52000 (PC=0x10780 -> 0x10000 + 0x42000 = 0x52000)
                0xF9400120u,  // ldr x0, [x9, #0]       (allocates page_base_reg = rax)
                0x880BFD2Au,  // stxr w11, w10, [x9]    (calls EvictGpr(0)!)
                0x9AC10800u,  // udiv x0, x0, x1        (calls EvictGpr(0) & EvictGpr(2)!)
                0xAD411126u,  // ldp q6, q4, [x9, #0x20] (must still use 0x52000, NOT clobbered rax!)
                0xD65F03C0u,  // ret
            };
            for (size_t i = 0; i < std::size(pbase_fn); ++i) std::memcpy(mem + pbase_pc + i * 4, &pbase_fn[i], 4);
            // Function 6: FMA tininess-before-rounding under FPCR.FZ=1 (2^-126 - 2^-151 -> +0.0, NOT +FLT_MIN!)
            const uint64_t fma_fz_pc = 0x107A0;
            const uint32_t fma_fz_fn[] = {
                0x1F020C20u,  // fmadd s0, s1, s2, s3  (s0 = s3 + s1 * s2)
                0x4E22CC24u,  // fmla v4.4s, v1.4s, v2.4s
                0xD65F03C0u,  // ret
            };
            for (size_t i = 0; i < std::size(fma_fz_fn); ++i) std::memcpy(mem + fma_fz_pc + i * 4, &fma_fz_fn[i], 4);

            // Function 7: ADDV S16, V16.4S (VectorReduceAdd32 returns U128; spilling through GPR corrupted bits 64..127)
            const uint64_t addv_pc = 0x107C0;
            const uint32_t addv_fn[] = {
                0x4EB1BA10u,  // addv s16, v16.4s
                0x4FA6188Bu,  // fmla v11.4s, v4.4s, v6.s[3]
                0x8B364F89u,  // add x9, x28, w22, uxtw #3
                0x0A680788u,  // bic w8, w28, w8, lsr #1
                0x9A890149u,  // csel x9, x10, x9, eq
                0x4B0B012Au,  // sub w10, w9, w11
                0x2A095969u,  // orr w9, w11, w9, lsl #22
                0x8B000E10u,  // add x16, x16, x0, lsl #3
                0x8B0A018Au,  // add x10, x12, x10
                0x4EB01E12u,  // mov v18.16b, v16.16b
                0xD65F03C0u,  // ret
            };
            for (size_t i = 0; i < std::size(addv_fn); ++i) std::memcpy(mem + addv_pc + i * 4, &addv_fn[i], 4);

            // Function 8: VectorZeroUpper under high XMM register pressure (dangling non-pinned XMM alias)
            const uint64_t vzu_pc = 0x10800;
            const uint32_t vzu_fn[] = {
                0x1E2B28A5u,  // fadd s5, s5, s11
                0x4E24CEA0u,  // fmla v0.4s, v21.4s, v4.4s
                0x0E1404D6u,  // dup v22.2s, v6.s[2]
                0x1E214021u,  // fneg s1, s1
                0x1E203842u,  // fsub s2, s2, s0
                0x1E2238E0u,  // fsub s0, s7, s2
                0x1E2128E4u,  // fadd s4, s7, s1
                0x0E21CC45u,  // fmla v5.2s, v2.2s, v1.2s
                0x6E180652u,  // mov v18.d[1], v18.d[0]
                0x1F020040u,  // fmadd s0, s2, s2, s0
                0x4E24CEA1u,  // fmla v1.4s, v21.4s, v4.4s
                0x1E301A31u,  // fdiv s17, s17, s16
                0x1F0010A4u,  // fmadd s4, s5, s0, s4
                0xD65F03C0u,  // ret
            };
            for (size_t i = 0; i < std::size(vzu_fn); ++i) std::memcpy(mem + vzu_pc + i * 4, &vzu_fn[i], 4);

            // Function 9: Inline exact FRECPE & FRSQRTE (scalar f32, scalar f64, vector 4xf32)
            const uint64_t est_pc = 0x10860;
            const uint32_t est_fn[] = {
                0x5EA1D820u,  // frecpe s0, s1
                0x7EA1D862u,  // frsqrte s2, s3
                0x7EE1D8A4u,  // frsqrte d4, d5
                0x4EA1D8E6u,  // frecpe v6.4s, v7.4s
                0x6EA1D928u,  // frsqrte v8.4s, v9.4s
                0xD65F03C0u,  // ret
            };
            for (size_t i = 0; i < std::size(est_fn); ++i) std::memcpy(mem + est_pc + i * 4, &est_fn[i], 4);

            AotCompilerOptions safe_opts = AotCompilerOptions::Recomp();
            safe_opts.hw_write_track = false;
            safe_opts.preempt_check = true;
            safe_opts.fastmem_traps = true;
            BackgroundTierOptions safe_tier_opts;
            safe_tier_opts.hot_threshold = 2;
            safe_tier_opts.cache_dir = dir / "wt_excl_cache";
            safe_tier_opts.cache_config = MakeDefaultHostConfig(
                CodegenId::OwnSsaV1, 31, safe_opts.ToAbiId(), safe_opts.ToIrOptionFlags());
            AotCompiler safe_comp(safe_opts);
            std::unique_ptr<AotBackgroundTier> safe_tier_ptr = std::make_unique<AotBackgroundTier>(safe_tier_opts, safe_comp.MakeCompileCallback(read_va, {}, 0, read_blk));
            AotBackgroundTier& safe_tier = *safe_tier_ptr;
            CHECK(AotCompiler::InstallTrampoline(safe_tier));
            AotModuleKey safe_key{};
            safe_key.build_id[0] = 0x30;
            safe_key.nso_hash = 0x30303030ull;
            safe_tier.RegisterModule(kModBase, kModSize, safe_key);
            for (uint64_t pc : {oob_pc, alias_pc, mismatch_pc, rsqrts_pc, pbase_pc, fma_fz_pc, addv_pc, vzu_pc, est_pc}) {
                for (int k = 0; k < 3; ++k) (void)safe_tier.LookupOrProfile(pc);
            }
            safe_tier.WaitIdle();
            CHECK(safe_tier.Lookup(oob_pc) != nullptr);
            CHECK(safe_tier.Lookup(alias_pc) != nullptr);
            CHECK(safe_tier.Lookup(mismatch_pc) != nullptr);
            CHECK(safe_tier.Lookup(rsqrts_pc) != nullptr);
            CHECK(safe_tier.Lookup(pbase_pc) != nullptr);
            CHECK(safe_tier.Lookup(fma_fz_pc) != nullptr);
            CHECK(safe_tier.Lookup(addv_pc) != nullptr);
            CHECK(safe_tier.Lookup(vzu_pc) != nullptr);
            CHECK(safe_tier.Lookup(est_pc) != nullptr);

            // Swallow-unmapped fallback matching production AotCompiler::MemFallback
            static Fault::MemFallbackFn swallow_fb = +[](void*, uint64_t, uint64_t info, uint64_t* buf) -> uint32_t {
                if ((info & 0x100u) == 0 && (info & 0x200u) == 0 && buf) {
                    buf[0] = 0;
                    buf[1] = 0;
                }
                return 0;
            };
            // Reserve a PAGE_NOACCESS / PROT_NONE window around oob_base so negative/high bad_va
            // (including 0xFFFFFFFFFFFFFFF8 = oob_base - 8) deterministically traps into MemFallback.
            constexpr size_t kGuardSpan = 0x20000;
#ifdef _WIN32
            uint8_t* guard_mem = static_cast<uint8_t*>(
                VirtualAlloc(nullptr, kGuardSpan, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS));
            CHECK(guard_mem != nullptr);
#else
            void* gm = mmap(nullptr, kGuardSpan, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            CHECK(gm != MAP_FAILED);
            uint8_t* guard_mem = static_cast<uint8_t*>(gm);
#endif
            uint8_t* oob_base = guard_mem + 0x10000;
            for (uint64_t bad_va : {0xFFFFFFFFFFFFFFF8ull, 0x000000015059F000ull, 0x0000008000000000ull}) {
                std::fill(wt_map.begin(), wt_map.end(), uint8_t{0});
                AotGuestState st{};
                st.x[0] = bad_va;
                st.x[1] = 0x1122334455667788ull;
                st.x[30] = 0xDEAD3000ull;
                st.sp = 0x80000;
                st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                st.wt_l2_offset = static_cast<uint32_t>(kWtL2);
                st.wt_l1_offset = static_cast<uint32_t>(kWtL1);
                st.wt_pages = kWtL2;
                st.mem_fallback = reinterpret_cast<uint64_t>(swallow_fb);
                CHECK(AotCompiler::Execute(safe_tier, st, oob_base, safe_tier.Lookup(oob_pc)) == 0xDEAD3000ull);
                CHECK(st.exit == AotExitNone);
                // No page inside wt_map should be spuriously marked
                for (uint8_t b : wt_map) CHECK(b == 0);
            }
#ifdef _WIN32
            CHECK(VirtualFree(guard_mem, 0, MEM_RELEASE));
#else
            CHECK(munmap(guard_mem, kGuardSpan) == 0);
#endif

            // LDXR x0,[x0] aliasing: must keep excl_addr == va and let STXR succeed!
            {
                const uint64_t cell = 0x52000;
                const uint64_t orig = 0x123456789ABCDEF0ull;
                const uint64_t next = 0xCAFEBABEDEADBEEFull;
                std::memcpy(mem + cell, &orig, 8);
                std::fill(wt_map.begin(), wt_map.end(), uint8_t{0});
                AotGuestState st{};
                st.x[0] = cell;
                st.x[1] = next;
                st.x[30] = 0xDEAD3001ull;
                st.sp = 0x80000;
                st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                st.wt_l2_offset = static_cast<uint32_t>(kWtL2);
                st.wt_l1_offset = static_cast<uint32_t>(kWtL1);
                st.wt_pages = kWtL2;
                CHECK(AotCompiler::Execute(safe_tier, st, mem, safe_tier.Lookup(alias_pc)) == 0xDEAD3001ull);
                CHECK(st.exit == AotExitNone);
                CHECK(st.x[0] == orig);
                CHECK(st.x[2] == 0);
                uint64_t after = 0;
                std::memcpy(&after, mem + cell, 8);
                CHECK(after == next);
            }

            // LDXR w0,[x3] (32-bit) followed by STXR x1,[x3] (64-bit) must fail cleanly (w2==1)
            {
                const uint64_t cell = 0x52008;
                const uint64_t orig = 0x0000000012345678ull;  // upper 32 bits == 0!
                std::memcpy(mem + cell, &orig, 8);
                AotGuestState st{};
                st.x[3] = cell;
                st.x[1] = 0x9999999999999999ull;
                st.x[30] = 0xDEAD3002ull;
                st.sp = 0x80000;
                st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                st.wt_l2_offset = static_cast<uint32_t>(kWtL2);
                st.wt_l1_offset = static_cast<uint32_t>(kWtL1);
                st.wt_pages = kWtL2;
                CHECK(AotCompiler::Execute(safe_tier, st, mem, safe_tier.Lookup(mismatch_pc)) == 0xDEAD3002ull);
                CHECK(st.exit == AotExitNone);
                CHECK(st.x[2] == 1);
                uint64_t after = 0;
                std::memcpy(&after, mem + cell, 8);
                CHECK(after == orig);
            }

            // FRSQRTS intermediate overflow regression (caught by massive fuzzer @ 1.67M execs):
            // a = 2^127 (0x7f000000), b = 3.0 (0x40400000) -> a*b = 3*2^127 > FLT_MAX,
            // but exact fused (3.0 - a*b)/2 = -1.5 * 2^127 = 0xff400000 (finite, NOT -Inf!).
            {
                AotGuestState st{};
                const uint32_t v1[4] = {0x7F000000u, 0x00000000u, 0xFF000000u, 0x3F800000u};
                const uint32_t v2[4] = {0x40400000u, 0x7F800000u, 0x40400000u, 0x3F800000u};
                std::memcpy(st.v[1], v1, 16);
                std::memcpy(st.v[2], v2, 16);
                st.x[30] = 0xDEAD3003ull;
                st.sp = 0x80000;
                CHECK(AotCompiler::Execute(safe_tier, st, mem, safe_tier.Lookup(rsqrts_pc)) == 0xDEAD3003ull);
                CHECK(st.exit == AotExitNone);
                uint32_t out[4]{};
                std::memcpy(out, st.v[0], 16);
                CHECK(out[0] == 0xFF400000u);  // -1.5 * 2^127 (finite, not -Inf)
                CHECK(out[1] == 0x3FC00000u);  // 0 * Inf -> +1.5f
                CHECK(out[2] == 0x7F400000u);  // +1.5 * 2^127 (finite, not +Inf)
                CHECK(out[3] == 0x3F800000u);  // (3 - 1*1)/2 = 1.0f
            }

            // page_base_reg eviction regression (caught by massive fuzzer @ 2.79M execs):
            // EvictGpr(0) during STXR/UDIV must evict/invalidate page_base_reg so subsequent
            // loads from the same ADRP page do not read from a clobbered rax!
            {
                const uint64_t kVal0 = 100ull;
                const uint64_t kQ6[2] = {0x1122334455667788ull, 0x99AABBCCDDEEFF00ull};
                const uint64_t kQ4[2] = {0x36000328AA0003F3ull, 0x911BE108B0008D28ull};
                std::memcpy(mem + 0x52000, &kVal0, 8);
                std::memcpy(mem + 0x52020, kQ6, 16);
                std::memcpy(mem + 0x52030, kQ4, 16);
                AotGuestState st{};
                st.x[1] = 5ull;
                st.x[30] = 0xDEAD3004ull;
                st.sp = 0x80000;
                st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                st.wt_l2_offset = static_cast<uint32_t>(kWtL2);
                st.wt_l1_offset = static_cast<uint32_t>(kWtL1);
                st.wt_pages = kWtL2;
                CHECK(AotCompiler::Execute(safe_tier, st, mem, safe_tier.Lookup(pbase_pc)) == 0xDEAD3004ull);
                CHECK(st.exit == AotExitNone);
                CHECK(st.x[0] == 20ull);
                CHECK(st.x[11] == 1ull);
                CHECK(st.v[6][0] == kQ6[0] && st.v[6][1] == kQ6[1]);
                CHECK(st.v[4][0] == kQ4[0] && st.v[4][1] == kQ4[1]);
            }

            // FMA tininess-before-rounding under FPCR.FZ=1 regression (caught by fpedge adversarial deck):
            // s3 = +FLT_MIN (2^-126), s1 = -2^-100, s2 = +2^-51 -> s3 + s1*s2 = 2^-126 - 2^-151 < FLT_MIN
            // ARM64 FPCR.FZ=1 flushes BEFORE rounding -> +0.0 (NOT +FLT_MIN 0x00800000)!
            {
                AotGuestState st{};
                const uint32_t v1[4] = {0x8D800000u, 0x8D800000u, 0x3F800000u, 0x00800000u};  // -2^-100, -2^-100, 1.0, FLT_MIN
                const uint32_t v2[4] = {0x26000000u, 0x26000000u, 0x40000000u, 0x3F800000u};  // +2^-51, +2^-51, 2.0, 1.0
                const uint32_t v3[4] = {0x00800000u, 0x00800000u, 0x3F800000u, 0x00000000u};  // +FLT_MIN, +FLT_MIN, 1.0, 0.0
                std::memcpy(st.v[1], v1, 16);
                std::memcpy(st.v[2], v2, 16);
                std::memcpy(st.v[3], v3, 16);
                std::memcpy(st.v[4], v3, 16);
                st.fpcr = 0x01000000u;  // FZ=1 (TOTK)
                st.x[30] = 0xDEAD3005ull;
                st.sp = 0x80000;
                CHECK(AotCompiler::Execute(safe_tier, st, mem, safe_tier.Lookup(fma_fz_pc)) == 0xDEAD3005ull);
                CHECK(st.exit == AotExitNone);
                uint32_t out0[4]{}, out4[4]{};
                std::memcpy(out0, st.v[0], 16);
                std::memcpy(out4, st.v[4], 16);
                CHECK(out0[0] == 0x00000000u);  // +0.0 (flushed before rounding, NOT 0x00800000!)
                CHECK(out4[0] == 0x00000000u);  // vector lane 0 flushed before rounding
                CHECK(out4[1] == 0x00000000u);  // vector lane 1 flushed before rounding
                CHECK(out4[2] == 0x40400000u);  // 1.0 + 1.0 * 2.0 = 3.0f
                CHECK(out4[3] == 0x00800000u);  // exact +FLT_MIN (not tiny!) MUST stay +FLT_MIN!
            }
            // Test 7: ADDV S16, V16.4S must zero bits 32..127 even when spilled across GPR pressure
            {
                std::unique_ptr<AotGuestState> st = std::make_unique<AotGuestState>();
                const uint32_t v16[4] = {0x10000001u, 0x20000002u, 0x10618BC0u, 0x00000001u};
                std::memcpy(st->v[16], v16, 16);
                std::memset(st->v[18], 0xAA, 16);
                st->x[30] = 0xDEAD3006ull;
                st->sp = 0x80000;
                CHECK(AotCompiler::Execute(safe_tier, *st, mem, safe_tier.Lookup(addv_pc)) == 0xDEAD3006ull);
                CHECK(st->exit == AotExitNone);
                uint32_t out16[4]{}, out18[4]{};
                std::memcpy(out16, st->v[16], 16);
                std::memcpy(out18, st->v[18], 16);
                CHECK(out16[0] == 0x40618BC4u && out16[1] == 0 && out16[2] == 0 && out16[3] == 0);
                CHECK(out18[0] == 0x40618BC4u && out18[1] == 0 && out18[2] == 0 && out18[3] == 0);
            }
            // Test 8: VectorZeroUpper under high XMM pressure must preserve -qNaN in V5
            {
                std::unique_ptr<AotGuestState> st = std::make_unique<AotGuestState>();
                const uint32_t qnan_pos[4] = {0x7FE00002u, 0x3F800000u, 0, 0};
                const uint32_t one[4] = {0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u};
                std::memcpy(st->v[1], qnan_pos, 16);  // fneg s1 -> 0xFFE00002 (-qNaN)
                std::memcpy(st->v[2], one, 16);
                std::memcpy(st->v[5], one, 16);
                std::memcpy(st->v[7], one, 16);
                std::memcpy(st->v[11], one, 16);
                st->x[30] = 0xDEAD3007ull;
                st->sp = 0x80000;
                CHECK(AotCompiler::Execute(safe_tier, *st, mem, safe_tier.Lookup(vzu_pc)) == 0xDEAD3007ull);
                CHECK(st->exit == AotExitNone);
                uint32_t out5[4]{};
                std::memcpy(out5, st->v[5], 16);
                CHECK(out5[0] == 0xFFE00002u && out5[2] == 0 && out5[3] == 0);
            }
            // Test 9: fast_nan (CpuAccuracy::Unsafe + cpuopt_unsafe_inaccurate_nan) produces distinct cache key
            // and smaller/faster FP/FMA code with exact results on finite inputs.
            {
                AotCompilerOptions fast_opts = safe_opts;
                fast_opts.fast_nan = true;
                CHECK((fast_opts.ToIrOptionFlags() & IrOptFastNan) != 0);
                CHECK((safe_opts.ToIrOptionFlags() & IrOptFastNan) == 0);
                BackgroundTierOptions fast_tier_opts = safe_tier_opts;
                fast_tier_opts.cache_dir = dir / "fast_nan_cache";
                fast_tier_opts.cache_config = MakeDefaultHostConfig(
                    CodegenId::OwnSsaV1, 31, fast_opts.ToAbiId(), fast_opts.ToIrOptionFlags());
                AotCompiler fast_comp(fast_opts);
                std::unique_ptr<AotBackgroundTier> fast_tier = std::make_unique<AotBackgroundTier>(
                    fast_tier_opts, fast_comp.MakeCompileCallback(read_va, {}, 0, read_blk));
                CHECK(AotCompiler::InstallTrampoline(*fast_tier));
                fast_tier->RegisterModule(kModBase, kModSize, safe_key);
                for (int k = 0; k < 3; ++k) (void)fast_tier->LookupOrProfile(fma_fz_pc);
                fast_tier->WaitIdle();
                CHECK(fast_tier->Lookup(fma_fz_pc) != nullptr);
                std::unique_ptr<AotGuestState> st = std::make_unique<AotGuestState>();
                const float v1[4] = {1.5f, 2.0f, -3.0f, 4.0f};
                const float v2[4] = {2.0f, 3.0f, 4.0f, -0.5f};
                const float v3[4] = {0.5f, 1.0f, 2.0f, 10.0f};
                std::memcpy(st->v[1], v1, 16);
                std::memcpy(st->v[2], v2, 16);
                std::memcpy(st->v[3], v3, 16);
                std::memcpy(st->v[4], v3, 16);
                st->x[30] = 0xDEAD3008ull;
                st->sp = 0x80000;
                CHECK(AotCompiler::Execute(*fast_tier, *st, mem, fast_tier->Lookup(fma_fz_pc)) == 0xDEAD3008ull);
                CHECK(st->exit == AotExitNone);
                float out0[4]{}, out4[4]{};
                std::memcpy(out0, st->v[0], 16);
                std::memcpy(out4, st->v[4], 16);
                CHECK(out0[0] == 3.5f);
                CHECK(out4[0] == 3.5f && out4[1] == 7.0f && out4[2] == -10.0f && out4[3] == 8.0f);
                fast_tier->Shutdown();
            }
            // Test 10: Inline exact FRECPE & FRSQRTE (fast normal path + cold fallback for 0/neg/subnormal/exp253/Inf/NaN)
            {
                const uint32_t norm_s[4] = {0x3F800000u, 0x40400000u, 0xBF400000u, 0x7E000000u};  // 1.0, 3.0, -0.75, exp=252
                const uint32_t norm_p[4] = {0x3F800000u, 0x40800000u, 0x00800000u, 0x7F7FFFFFu};  // 1.0, 4.0, FLT_MIN, FLT_MAX
                const uint32_t edge_s[4] = {0x00000000u, 0x7E800000u, 0x7F800000u, 0x00400000u};  // +0, exp=253, +Inf, subnormal
                const uint32_t edge_p[4] = {0xBF800000u, 0x00000000u, 0x7F800000u, 0x7FC00001u};  // -1.0, +0, +Inf, qNaN
                for (int round = 0; round < 2; ++round) {
                    std::unique_ptr<AotGuestState> st = std::make_unique<AotGuestState>();
                    const uint32_t* in_r = round == 0 ? norm_s : edge_s;
                    const uint32_t* in_q = round == 0 ? norm_p : edge_p;
                    const uint64_t in_d = round == 0 ? 0x4010000000000000ull : 0xBFF0000000000000ull;  // 4.0 vs -1.0
                    std::memcpy(st->v[1], &in_r[1], 4);
                    std::memcpy(st->v[3], &in_q[1], 4);
                    std::memcpy(st->v[5], &in_d, 8);
                    std::memcpy(st->v[7], in_r, 16);
                    std::memcpy(st->v[9], in_q, 16);
                    st->fpcr = round == 0 ? 0x01000000u : 0x00000000u;
                    st->x[30] = 0xDEAD3009ull;
                    st->sp = 0x80000;
                    CHECK(AotCompiler::Execute(safe_tier, *st, mem, safe_tier.Lookup(est_pc)) == 0xDEAD3009ull);
                    CHECK(st->exit == AotExitNone);
                    uint32_t o0 = 0, o2 = 0, o6[4]{}, o8[4]{};
                    uint64_t o4 = 0;
                    std::memcpy(&o0, st->v[0], 4);
                    std::memcpy(&o2, st->v[2], 4);
                    std::memcpy(&o4, st->v[4], 8);
                    std::memcpy(o6, st->v[6], 16);
                    std::memcpy(o8, st->v[8], 16);
                    CHECK(o0 == FpHelper::Lane<uint32_t>(FpHelper::Info(FpHelper::kRecipEst, 32, true), in_r[1], 0, 0, st->fpcr));
                    CHECK(o2 == FpHelper::Lane<uint32_t>(FpHelper::Info(FpHelper::kRSqrtEst, 32, true), in_q[1], 0, 0, st->fpcr));
                    CHECK(o4 == FpHelper::Lane<uint64_t>(FpHelper::Info(FpHelper::kRSqrtEst, 64, true), in_d, 0, 0, st->fpcr));
                    for (int k = 0; k < 4; ++k) {
                        CHECK(o6[k] == FpHelper::Lane<uint32_t>(FpHelper::Info(FpHelper::kRecipEst, 32, false), in_r[k], 0, 0, st->fpcr));
                        CHECK(o8[k] == FpHelper::Lane<uint32_t>(FpHelper::Info(FpHelper::kRSqrtEst, 32, false), in_q[k], 0, 0, st->fpcr));
                    }
                }
            }
            // Regression: cumulative FPSR exception flags (hardware MXCSR + FpHelper) must survive AOT exit
            {
                const uint64_t fdiv_pc = 0x108A0;
                const uint32_t fdiv_code[] = {
                    0x1E211800u,  // fdiv s0, s0, s1
                    0xD65F03C0u,  // ret
                };
                std::memcpy(mem + fdiv_pc, fdiv_code, sizeof(fdiv_code));
                for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(fdiv_pc);
                safe_tier.WaitIdle();
                CHECK(safe_tier.Lookup(fdiv_pc) != nullptr);

                // 1.0f / 0.0f -> DZC (bit 1)
                {
                    std::unique_ptr<AotGuestState> st = std::make_unique<AotGuestState>();
                    const uint32_t one = 0x3F800000u, zero = 0x00000000u;
                    std::memcpy(st->v[0], &one, 4);
                    std::memcpy(st->v[1], &zero, 4);
                    st->fpsr = 0;
                    st->x[30] = 0xDEAD3010ull;
                    st->sp = 0x80000;
                    CHECK(AotCompiler::Execute(safe_tier, *st, mem, safe_tier.Lookup(fdiv_pc)) == 0xDEAD3010ull);
                    CHECK((st->fpsr & 0x02u) != 0);
                }
                // 0.0f / 0.0f -> IOC (bit 0), preserving pre-existing IXC (bit 4)
                {
                    std::unique_ptr<AotGuestState> st = std::make_unique<AotGuestState>();
                    const uint32_t zero = 0x00000000u;
                    std::memcpy(st->v[0], &zero, 4);
                    std::memcpy(st->v[1], &zero, 4);
                    st->fpsr = 0x10u;
                    st->x[30] = 0xDEAD3011ull;
                    st->sp = 0x80000;
                    CHECK(AotCompiler::Execute(safe_tier, *st, mem, safe_tier.Lookup(fdiv_pc)) == 0xDEAD3011ull);
                    CHECK((st->fpsr & 0x01u) != 0);
                    CHECK((st->fpsr & 0x10u) != 0);
                }
                // Cold FpHelper (FRECPE of 0.0f) -> DZC (bit 1)
                {
                    const uint64_t rec_pc = 0x108C0;
                    const uint32_t rec_code[] = {
                        0x5EA1D820u,  // frecpe s0, s1
                        0xD65F03C0u,  // ret
                    };
                    std::memcpy(mem + rec_pc, rec_code, sizeof(rec_code));
                    for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(rec_pc);
                    safe_tier.WaitIdle();
                    CHECK(safe_tier.Lookup(rec_pc) != nullptr);
                    std::unique_ptr<AotGuestState> st = std::make_unique<AotGuestState>();
                    const uint32_t zero = 0x00000000u;
                    std::memcpy(st->v[1], &zero, 4);
                    st->fpsr = 0;
                    st->x[30] = 0xDEAD3012ull;
                    st->sp = 0x80000;
                    CHECK(AotCompiler::Execute(safe_tier, *st, mem, safe_tier.Lookup(rec_pc)) == 0xDEAD3012ull);
                    CHECK((st->fpsr & 0x02u) != 0);
                }
            }
            // Regression: ordered scalar stores (STLR / STLRW / STLRH / STLRB) via xchg must preserve
            // source guest registers and store exact values
            {
                const uint64_t stlr_pc = 0x108E0;
                const uint32_t stlr_code[] = {
                    0xC89FFC01u,  // stlr  x1, [x0]
                    0xC8DFFC02u,  // ldar  x2, [x0]
                    0x91002004u,  // add   x4, x0, #8
                    0x889FFC83u,  // stlr  w3, [x4]
                    0x88DFFC85u,  // ldar  w5, [x4]
                    0x91003004u,  // add   x4, x0, #12
                    0x489FFC86u,  // stlrh w6, [x4]
                    0x48DFFC88u,  // ldarh w8, [x4]
                    0x91003804u,  // add   x4, x0, #14
                    0x089FFC87u,  // stlrb w7, [x4]
                    0x08DFFC89u,  // ldarb w9, [x4]
                    0xD65F03C0u,  // ret
                };
                std::memcpy(mem + stlr_pc, stlr_code, sizeof(stlr_code));
                for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(stlr_pc);
                safe_tier.WaitIdle();
                CHECK(safe_tier.Lookup(stlr_pc) != nullptr);

                std::unique_ptr<AotGuestState> st = std::make_unique<AotGuestState>();
                const uint64_t buf_va = 0x52020ull;
                std::memset(mem + buf_va, 0xCC, 32);
                st->x[0] = buf_va;
                st->x[1] = 0x0123456789ABCDEFull;
                st->x[3] = 0xDEADBEEFull;
                st->x[6] = 0x1234u;
                st->x[7] = 0x5Au;
                st->x[30] = 0xDEAD3013ull;
                st->sp = 0x80000;
                st->write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                st->wt_l2_offset = static_cast<uint32_t>(kWtL2);
                st->wt_l1_offset = static_cast<uint32_t>(kWtL1);
                st->wt_pages = kWtL2;
                CHECK(AotCompiler::Execute(safe_tier, *st, mem, safe_tier.Lookup(stlr_pc)) == 0xDEAD3013ull);
                CHECK(st->exit == AotExitNone);
                // Loaded values match stored values, and source registers were NOT clobbered by xchg
                CHECK(st->x[1] == 0x0123456789ABCDEFull);
                CHECK(st->x[2] == 0x0123456789ABCDEFull);
                CHECK(st->x[3] == 0xDEADBEEFull);
                CHECK(st->x[5] == 0xDEADBEEFull);
                CHECK(st->x[6] == 0x1234u);
                CHECK(st->x[8] == 0x1234u);
                CHECK(st->x[7] == 0x5Au);
                CHECK(st->x[9] == 0x5Au);
            }
            safe_tier.Shutdown();
        }

        s27_tier.Shutdown();
        std::printf("PASS TestSeries27Features (jtab, fast-svc, rbit, rev16, cross-page-wt, blr, xmm-gpr-narrow-stores, cntpct, ucvtf-spill, stp-triple-store, mem64-xmm-alias, hle-memset)\n");
    }
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_aot_e2e_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    RunAllTests(dir);
    TestSeries27Features(dir);
    std::filesystem::remove_all(dir, ec);
    std::printf("ALL E2E AOT TESTS PASSED\n");
    return 0;
}
