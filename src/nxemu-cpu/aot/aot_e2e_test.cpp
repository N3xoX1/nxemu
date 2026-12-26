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
#include "aot_ir_interp.h"
#include "aot_runtime.h"
#include "../host_float_mode.h"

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

using namespace NxCpu::Aot;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            std::exit(1);                                                                   \
        }                                                                                   \
    } while (0)

// The tests keep their tiers as locals, up to 19 in one function, and Windows gives the main
// thread a 1 MiB stack: a large tier overflows it in whichever call below goes deepest.
static_assert(sizeof(AotBackgroundTier) <= 4096);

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

// A branch the compiler proves never taken leaves translated code that the entry cannot
// reach. That code has no register definition facts, so its calls would not store the pinned
// registers it writes: it must never become a resume entry (TOTK 0x80ac7070, lost X21).
AOT_TEST_NOINLINE void TestDeadBranchNoResume(const std::filesystem::path& dir) {
    constexpr uint64_t base = 0x81000000;
    std::vector<uint8_t> mem(0x4000);
    auto read = [&](uint64_t pc) -> std::optional<uint32_t> {
        if (pc - base > mem.size() - 4) return std::nullopt;
        uint32_t w;
        std::memcpy(&w, mem.data() + (pc - base), 4);
        return w;
    };
    WriteU32(mem, 0x100, 0x5280003b); // mov w27,#1
    WriteU32(mem, 0x104, 0x14000002); // b 0x10c
    WriteU32(mem, 0x108, 0xd503201f); // nop
    WriteU32(mem, 0x10c, 0x71000769); // subs w9,w27,#1
    WriteU32(mem, 0x110, 0x54000081); // b.ne 0x120 (never taken)
    WriteU32(mem, 0x114, 0xd65f03c0); // ret
    WriteU32(mem, 0x120, 0xd28000f5); // mov x21,#7
    WriteU32(mem, 0x124, 0x940013b7); // bl 0x5000 (outside the module, a real call)
    WriteU32(mem, 0x128, 0x910006a0); // add x0,x21,#1
    WriteU32(mem, 0x12c, 0x940013b5); // bl 0x5000
    WriteU32(mem, 0x130, 0x8b150000); // add x0,x0,x21
    WriteU32(mem, 0x134, 0xd65f03c0); // ret
    AotCompilerOptions prod = AotCompilerOptions::Recomp();
    prod.inline_leaves = prod.group_leaves = prod.call_liveness = prod.preempt_check = true;
    prod.local_branch = prod.join_suffixes = prod.resume_entries = prod.run_until_exit = true;
    prod.fastmem_traps = true;
    HotFunctionJob job{};
    job.module_base = base;
    job.module_size = mem.size();
    job.guest_pc = base + 0x100;
    AotEntry entry;
    CHECK(AotCompiler(prod).CompileFunction(job, read, {}, 0, entry));
    bool dead_translated = false;
    for (const AotCodeRange& r : entry.guest_ranges) dead_translated |= r.module_offset <= 0x128 && 0x128 < r.module_offset + r.size;
    for (const AotResumeSite& site : entry.resume_sites) {
        std::printf("dead branch: resume site %#llx\n", static_cast<unsigned long long>(site.guest_pc_offset));
        CHECK(site.guest_pc_offset < 0x120 || site.guest_pc_offset > 0x134);
    }
    std::printf("PASS TestDeadBranchNoResume (dead code translated: %d, %zu resume sites)\n", dead_translated ? 1 : 0, entry.resume_sites.size());
    (void)dir;
}

// A compiled caller calls an HLE Zstd trampoline in another module, as in TOTK: the SVC exit and
// the way back must hold the caller's registers, also with a warm cache and a pending preemption.
// Several cores decrement one counter with LDAXR/STLXR in compiled code: no update may be lost.
// LDXR into WZR then STXR (an atomic store): the reservation value has no other user.
AOT_TEST_NOINLINE void TestExclusiveZeroRegister(const std::filesystem::path& dir) {
    constexpr uint64_t base = 0x81000000;
    std::vector<uint8_t> mem(0x4000);
    auto read = [&](uint64_t pc) -> std::optional<uint32_t> {
        if (pc - base > mem.size() - 4) return std::nullopt;
        uint32_t w;
        std::memcpy(&w, mem.data() + (pc - base), 4);
        return w;
    };
    WriteU32(mem, 0x100, 0x52800029); // mov w9,#1
    WriteU32(mem, 0x104, 0x885f7c1f); // ldxr wzr,[x0]
    WriteU32(mem, 0x108, 0x880b7c09); // stxr w11,w9,[x0]
    WriteU32(mem, 0x10c, 0x35ffffab); // cbnz w11,0x100
    WriteU32(mem, 0x110, 0xd65f03c0); // ret
    AotCompilerOptions prod = AotCompilerOptions::Recomp();
    prod.inline_leaves = prod.group_leaves = prod.call_liveness = prod.preempt_check = true;
    prod.local_branch = prod.join_suffixes = prod.resume_entries = prod.run_until_exit = true;
    prod.fastmem_traps = true;
    BackgroundTierOptions settings;
    settings.worker_threads = 1;
    settings.cache_dir = dir / "excl-wzr";
    settings.hot_threshold = 1;
    settings.cache_config.ir_options = prod.ToIrOptionFlags();
    AotBackgroundTier tier(settings, AotCompiler(prod).MakeCompileCallback(read, {}));
    CHECK(AotCompiler::InstallTrampoline(tier));
    tier.RegisterModule(base, mem.size(), MakeKey(0x7c), {});
    tier.LookupOrProfile(base + 0x100);
    tier.WaitIdle();
    const uint8_t* entry = tier.Lookup(base + 0x100);
    CHECK(entry);
    for (uint32_t initial : {0u, 1u, 0x12345678u, 0xffffffffu}) {
        std::vector<uint8_t> data(0x10000);
        std::memcpy(data.data() + 0x2000, &initial, 4);
        AotGuestState st{};
        st.x[0] = 0x2000;
        st.x[30] = 0x5678;
        st.sp = 0x8000;
        st.halt = 0;
        uint64_t next = AotCompiler::Execute(tier, st, data.data(), entry, 1000);
        int hops = 0;
        for (; next != 0x5678 && hops < 1000; ++hops) {
            const uint64_t at = (st.exit == AotExitNone && next) ? next : st.pc;
            st.pc = at;
            st.exit = AotExitNone;
            const uint8_t* e = tier.LookupOrProfile(at);
            CHECK(e);
            next = AotCompiler::Execute(tier, st, data.data(), e, 1000);
        }
        uint32_t now;
        std::memcpy(&now, data.data() + 0x2000, 4);
        std::printf("ldxr wzr: initial %#x -> %#x, hops %d\n", initial, now, hops);
        CHECK(next == 0x5678);
        CHECK(now == 1);
    }
}

AOT_TEST_NOINLINE void TestExclusiveContention(const std::filesystem::path& dir) {
    constexpr uint64_t base = 0x81000000;
    std::vector<uint8_t> mem(0x4000);
    auto read = [&](uint64_t pc) -> std::optional<uint32_t> {
        if (pc - base > mem.size() - 4) return std::nullopt;
        uint32_t w;
        std::memcpy(&w, mem.data() + (pc - base), 4);
        return w;
    };
    WriteU32(mem, 0x100, 0x885ffc08); // ldaxr w8,[x0]
    WriteU32(mem, 0x104, 0x51000508); // sub w8,w8,#1
    WriteU32(mem, 0x108, 0x8809fc08); // stlxr w9,w8,[x0]
    WriteU32(mem, 0x10c, 0x35ffffa9); // cbnz w9,0x100
    WriteU32(mem, 0x110, 0xf1000421); // subs x1,x1,#1
    WriteU32(mem, 0x114, 0x54ffff61); // b.ne 0x100
    WriteU32(mem, 0x118, 0xd65f03c0); // ret
    AotCompilerOptions prod = AotCompilerOptions::Recomp();
    prod.inline_leaves = prod.group_leaves = prod.call_liveness = prod.preempt_check = true;
    prod.local_branch = prod.join_suffixes = prod.resume_entries = prod.run_until_exit = true;
    prod.fastmem_traps = true;
    BackgroundTierOptions settings;
    settings.worker_threads = 1;
    settings.cache_dir = dir / "contention";
    settings.hot_threshold = 1;
    settings.cache_config.ir_options = prod.ToIrOptionFlags();
    AotBackgroundTier tier(settings, AotCompiler(prod).MakeCompileCallback(read, {}));
    CHECK(AotCompiler::InstallTrampoline(tier));
    tier.RegisterModule(base, mem.size(), MakeKey(0x7b), {});
    tier.LookupOrProfile(base + 0x100);
    tier.WaitIdle();
    const uint8_t* entry = tier.Lookup(base + 0x100);
    CHECK(entry);
    constexpr unsigned kThreads = 4;
    constexpr uint64_t kIters = 300000;
    std::vector<uint8_t> data(0x10000);
    const uint32_t start = kThreads * kIters;
    std::memcpy(data.data() + 0x2000, &start, 4);
    std::vector<std::thread> cores;
    for (unsigned t = 0; t < kThreads; ++t) {
        cores.emplace_back([&, t] {
            AotGuestState st{};
            st.x[0] = 0x2000;
            st.x[1] = kIters;
            st.x[30] = 0x5678;
            st.sp = 0x8000 + 0x1000 * t;
            uint64_t next = AotCompiler::Execute(tier, st, data.data(), entry);
            for (int hop = 0; next != 0x5678 && hop < 1000000; ++hop) {
                const uint64_t at = (st.exit == AotExitNone && next) ? next : st.pc;
                st.pc = at;
                st.exit = AotExitNone;
                const uint8_t* e = tier.LookupOrProfile(at);
                CHECK(e);
                next = AotCompiler::Execute(tier, st, data.data(), e);
            }
            CHECK(next == 0x5678);
        });
    }
    for (std::thread& c : cores) c.join();
    uint32_t left;
    std::memcpy(&left, data.data() + 0x2000, 4);
    std::printf("exclusive contention: %u threads x %llu, left %u\n", kThreads, (unsigned long long)kIters, left);
    CHECK(left == 0);
}

AOT_TEST_NOINLINE void TestZstdTrampolineCall(const std::filesystem::path& dir) {
    constexpr uint64_t base = 0x81000000;
    BackgroundTierOptions cfg;
    cfg.worker_threads = 1;
    {
        // A compiled caller calls an HLE Zstd trampoline (mov x16,x0; svc; cmn; b.eq; ret), with
        // the production options. The SVC exit must hold every argument and the return address.
        AotCompilerOptions prod = AotCompilerOptions::Recomp();
        prod.inline_leaves = prod.group_leaves = prod.call_liveness = prod.preempt_check = true;
        prod.local_branch = prod.join_suffixes = prod.resume_entries = prod.run_until_exit = true;
        prod.fastmem_traps = true;
        // Its own memory: the code and the stack must not change the other tests' code.
        std::vector<uint8_t> zmem(0x4000);
        auto zread = [&](uint64_t pc) -> std::optional<uint32_t> {
            if (pc - base > zmem.size() - 4) return std::nullopt;
            uint32_t w;
            std::memcpy(&w, zmem.data() + (pc - base), 4);
            return w;
        };
        BackgroundTierOptions settings = cfg;
        settings.cache_dir = dir / "zstd-thunk";
        settings.hot_threshold = 1;
        settings.cache_config.ir_options = prod.ToIrOptionFlags();
        const uint32_t caller[] = {
            0xa9bf7bfd, // stp x29,x30,[sp,#-16]!
            0xd28000e9, // mov x9,#7
            0xd2800c80, // mov x0,#100
            0xd2800ca1, // mov x1,#101
            0xd2800cc2, // mov x2,#102
            0xd2800ce3, // mov x3,#103
            0xd2800d04, // mov x4,#104
            0xd2800d25, // mov x5,#105
            0x94000010, // bl +0x40 (thunk at 0x3e80)
            0x8b090000, // add x0,x0,x9
            0xa8c17bfd, // ldp x29,x30,[sp],#16
            0xd65f03c0, // ret
        };
        for (uint32_t k = 0; k < std::size(caller); ++k) WriteU32(zmem, 0x3e20 + 4 * k, caller[k]);
        WriteU32(zmem, 0x3e80, 0xaa0003f0); // mov x16,x0
        WriteU32(zmem, 0x3e84, 0xd409cb41); // svc #0x4e5a
        WriteU32(zmem, 0x3e88, 0xb100041f); // cmn x0,#1
        WriteU32(zmem, 0x3e8c, 0x54000060); // b.eq +12
        WriteU32(zmem, 0x3e90, 0xd65f03c0); // ret
        WriteU32(zmem, 0x3e94, 0xaa1003e0); // mov x0,x16
        WriteU32(zmem, 0x3e98, 0x14000002); // b +8
        WriteU32(zmem, 0x3ea0, 0xd2800000); // mov x0,#0
        WriteU32(zmem, 0x3ea4, 0xd65f03c0); // ret
        // Rounds: 0 plain, 1 the code after the SVC is a function of its own (as in the game),
        // 2 the trampoline is its own module, 3 a preemption is pending when the caller starts.
        for (int round = 0; round < 4; ++round) {
            AotBackgroundTier zt(settings, AotCompiler(prod).MakeCompileCallback(zread, {}));
            CHECK(AotCompiler::InstallTrampoline(zt));
            if (round == 2) {
                zt.RegisterModule(base, 0x3e80, MakeKey(0x79), IndexCallTargets(zmem.data(), 0x3e80));
                zt.RegisterModule(base + 0x3e80, 0x100, MakeKey(0x7a), {});
            } else {
                zt.RegisterModule(base, zmem.size(), MakeKey(0x78), IndexCallTargets(zmem.data(), zmem.size()));
            }
            for (uint64_t off : {0x3e80, 0x3e20, round == 1 ? 0x3e88 : 0x3e80}) {
                zt.LookupOrProfile(base + off);
                zt.WaitIdle();
            }
            AotGuestState state{};
            state.sp = 0x3d00;
            state.x[30] = 0x5678;
            state.x[16] = 0xdead;
            state.halt = round == 3 ? 1 : 0;
            // Drive the core like RunThread: dispatcher hops until the SVC exit
            uint64_t next = AotCompiler::Execute(zt, state, zmem.data(), zt.Lookup(base + 0x3e20));
            for (int hop = 0; state.exit != AotExitSvc && hop < 8; ++hop) {
                if (state.exit == AotExitPreempt) state.halt = 0;
                const uint64_t at = (state.exit == AotExitNone && next) ? next : state.pc;
                state.pc = at;
                state.exit = AotExitNone;
                const uint8_t* e = zt.LookupOrProfile(at);
                CHECK(e);
                next = AotCompiler::Execute(zt, state, zmem.data(), e);
            }
            CHECK(state.exit == AotExitSvc && state.svc_number == 0x4e5a && state.pc == base + 0x3e88);
            for (uint32_t r = 0; r < 6; ++r) CHECK(state.x[r] == 100 + r);
            CHECK(state.x[16] == 100 && state.x[9] == 7 && state.x[30] == base + 0x3e44 && state.sp == 0x3cf0);
            state.x[0] = 55; // the kernel's result
            state.exit = AotExitNone;
            next = 0;
            for (int hop = 0; next != 0x5678 && hop < 8; ++hop) {
                const uint64_t at = next ? next : state.pc;
                state.pc = at;
                state.exit = AotExitNone;
                const uint8_t* e = zt.LookupOrProfile(at);
                CHECK(e);
                next = AotCompiler::Execute(zt, state, zmem.data(), e);
            }
            CHECK(next == 0x5678 && state.x[0] == 62 && state.sp == 0x3d00);
        }
    }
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
        // The code after an SVC is part of the function and has a resume entry: the core comes
        // back there once the kernel is done, with X0 changed by the kernel.
        AotCompilerOptions multi = opts;
        multi.resume_entries = true;
        BackgroundTierOptions settings = cfg;
        settings.cache_dir = dir / "svc-resume";
        settings.hot_threshold = 1;
        settings.cache_config.ir_options = multi.ToIrOptionFlags();
        WriteU32(mem, 0x3f40, 0xd28000a9); // mov x9,#5
        WriteU32(mem, 0x3f44, 0xd4000441); // svc #0x22
        WriteU32(mem, 0x3f48, 0x8b000129); // add x9,x9,x0
        WriteU32(mem, 0x3f4c, 0xaa0903e0); // mov x0,x9
        WriteU32(mem, 0x3f50, 0xd65f03c0); // ret
        AotBackgroundTier svc_tier(settings, AotCompiler(multi).MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(svc_tier));
        svc_tier.RegisterModule(base, mem.size(), MakeKey(0x77), {});
        svc_tier.LookupOrProfile(base + 0x3f40);
        svc_tier.WaitIdle();
        const uint8_t* svc_entry = svc_tier.Lookup(base + 0x3f40);
        CHECK(svc_entry);
        AotGuestState state{};
        state.x[0] = 1;
        state.x[30] = 0x5678;
        CHECK(!AotCompiler::Execute(svc_tier, state, mem.data(), svc_entry));
        CHECK(state.exit == AotExitSvc && state.svc_number == 0x22 && state.pc == base + 0x3f48 && state.x[9] == 5);
        // The kernel returns 10 in X0 and clobbers X9's host copy: the resume entry reloads it
        state.x[0] = 10;
        state.exit = AotExitNone;
        const uint8_t* after = svc_tier.LookupOrProfile(base + 0x3f48);
        CHECK(after && after != svc_entry);
        CHECK(AotCompiler::Execute(svc_tier, state, mem.data(), after) == 0x5678);
        CHECK(state.x[0] == 15 && state.x[9] == 15);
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
        // A rare path reads FPSR: compiled, it sees the stored flags. MSR FPCR returns to the
        // dispatcher after its block, which must not run again.
        WriteU32(mem, 0x1d00, 0x91000409); // add x9,x0,#1
        WriteU32(mem, 0x1d04, 0xb4000040); // cbz x0,+8
        WriteU32(mem, 0x1d08, 0xd65f03c0);
        WriteU32(mem, 0x1d0c, 0x91000529); // add x9,x9,#1
        WriteU32(mem, 0x1d10, 0xd53b442a); // mrs x10,fpsr
        WriteU32(mem, 0x1d14, 0xd65f03c0);
        WriteU32(mem, 0x3f00, 0x91000529); // add x9,x9,#1
        WriteU32(mem, 0x3f04, 0xd51b440b); // msr fpcr,x11
        WriteU32(mem, 0x3f08, 0xd65f03c0);
        BackgroundTierOptions conf = cfg;
        conf.cache_dir = dir / "fpsr";
        conf.hot_threshold = 1;
        AotBackgroundTier exits(conf, compiler.MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(exits));
        exits.RegisterModule(base, mem.size(), MakeKey(0x69), {});
        exits.LookupOrProfile(base + 0x1d00);
        exits.LookupOrProfile(base + 0x3f00);
        exits.LookupOrProfile(base + 0x3f08);  // a compiled successor must not be chained to
        exits.WaitIdle();
        CHECK(exits.Lookup(base + 0x3f08));
        const uint8_t* entry = exits.Lookup(base + 0x1d00);
        const uint8_t* fpcr_entry = exits.Lookup(base + 0x3f00);
        CHECK(entry && fpcr_entry);
        st.x[0] = 2;
        st.x[30] = 0x1234;
        CHECK(AotCompiler::Execute(exits, st, mem.data(), entry) == 0x1234 && st.x[9] == 3);
        st.x[0] = 0;
        st.fpsr = 0x08000000u;  // QC
        CHECK(AotCompiler::Execute(exits, st, mem.data(), entry) == 0x1234 && st.x[9] == 2);
        CHECK((st.x[10] & 0x08000000u) != 0);
        st.fpsr = 0;
        st.x[9] = 5;
        st.x[11] = 0x00400000u;  // RMode = toward plus infinity
        CHECK(!AotCompiler::Execute(exits, st, mem.data(), fpcr_entry));
        CHECK(st.exit == AotExitUnsupported && st.pc == base + 0x3f08 && st.x[9] == 6 && st.fpcr == 0x00400000u);
        st.fpcr = 0;
        st.x[11] = 0x01000000u;  // FZ: supported, but the host MXCSR must be reloaded
        CHECK(!AotCompiler::Execute(exits, st, mem.data(), fpcr_entry));
        CHECK(st.exit == AotExitUnsupported && st.pc == base + 0x3f08 && st.fpcr == 0x01000000u);
        // The trampoline keeps the host MXCSR for the emulator code that guest code calls, and restores it
        CHECK(st.host_mxcsr == HostFloatMode::Current());
        st.fpcr = 0;
        st.exit = AotExitNone;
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

// An access that keeps faulting is compiled again with a test for a page the GPU holds. A native
// copy that meets such a page finishes in one call.
AOT_TEST_NOINLINE void TestCheckedAccess(const std::filesystem::path& dir) {
#if defined(_WIN32) || (defined(__linux__) && defined(__x86_64__))
    constexpr uint64_t kSize = 0x100000, kBase = 0x10000, kModule = 0x10000;
    constexpr uint64_t kHeld = 0x40000, kFree = 0x50000;
#ifdef _WIN32
    uint8_t* const mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    CHECK(mem != nullptr);
#else
    uint8_t* const mem = static_cast<uint8_t*>(mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    CHECK(mem != MAP_FAILED);
#endif
    struct Context {
        uint8_t* mem;
        uint32_t reads = 0, writes = 0, copies = 0, fills = 0;
        bool leave_open = false;

        static void Protect(uint8_t* page, bool open) {
#ifdef _WIN32
            DWORD old = 0;
            CHECK(VirtualProtect(page, 0x1000, open ? PAGE_READWRITE : PAGE_NOACCESS, &old));
#else
            CHECK(mprotect(page, 0x1000, open ? PROT_READ | PROT_WRITE : PROT_NONE) == 0);
#endif
        }
        static uint32_t Access(AotGuestState* st, uint64_t vaddr, uint64_t info, uint64_t* buf) {
            Context& ctx = *reinterpret_cast<Context*>(st->mem_ctx);
            Protect(ctx.mem + kHeld, true);
            if (info & Fault::kInfoCopy) {
                ++ctx.copies;
                std::memcpy(ctx.mem + vaddr, ctx.mem + buf[0], buf[1]);
            } else if (info & Fault::kInfoFill) {
                ++ctx.fills;
                std::memset(ctx.mem + vaddr, static_cast<int>(buf[0] & 0xFF), buf[1]);
            } else if (info & 0x100) {
                ++ctx.writes;
                std::memcpy(ctx.mem + vaddr, buf, info & 0xFF);
            } else {
                ++ctx.reads;
                std::memcpy(buf, ctx.mem + vaddr, info & 0xFF);
            }
            Protect(ctx.mem + kHeld, ctx.leave_open);
            return 0;
        }
    } ctx{mem};

    const uint32_t access[] = {
        0xF9400002u,  // ldr x2, [x0]
        0x91001C42u,  // add x2, x2, #7
        0xF9000022u,  // str x2, [x1]
        0xAA0203E0u,  // mov x0, x2
        0xD65F03C0u,  // ret
    };
    // The bulk loop of nnSdk, taken as memcpy
    const uint32_t copy[] = {
        0xAA0003E3u,  // mov x3, x0
        0xAA0103E4u,  // mov x4, x1
        0xAA0203E5u,  // mov x5, x2
        0xF10100BFu,  // cmp x5, #64
        0x54000103u,  // b.lo tail (+32 bytes -> cbz)
        0xACC10480u,  // ldp q0, q1, [x4], #32
        0xACC10C82u,  // ldp q2, q3, [x4], #32
        0xAC810460u,  // stp q0, q1, [x3], #32
        0xAC810C62u,  // stp q2, q3, [x3], #32
        0xF10100A5u,  // subs x5, x5, #64
        0xF10100BFu,  // cmp x5, #64
        0x54FFFF42u,  // b.hs loop64 (-24 bytes)
        0xB40000A5u,  // cbz x5, done (+20 bytes)
        0x38401486u,  // ldrb w6, [x4], #1
        0x38001466u,  // strb w6, [x3], #1
        0xF10004A5u,  // subs x5, x5, #1
        0x54FFFFA1u,  // b.ne tail_loop (-12 bytes)
        0xD65F03C0u,  // ret
    };
    const uint64_t access_pc = kBase + 0x100, copy_pc = kBase + 0x200;
    std::memcpy(mem + access_pc, access, sizeof(access));
    std::memcpy(mem + copy_pc, copy, sizeof(copy));
    const auto read = [&](uint64_t pc) -> std::optional<uint32_t> {
        if (pc + 4 > kSize) return std::nullopt;
        uint32_t word = 0;
        std::memcpy(&word, mem + pc, 4);
        return word;
    };

    AotCompilerOptions opts = AotCompilerOptions::Recomp();
    opts.hw_write_track = true;
    opts.fastmem_traps = true;
    BackgroundTierOptions tier_opts;
    tier_opts.cache_dir = dir / "checked";
    tier_opts.cache_config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 1, opts.ToAbiId(), opts.ToIrOptionFlags());
    tier_opts.hot_threshold = 1;
    tier_opts.worker_threads = 1;
    AotCompiler compiler(opts);
    std::array<uint64_t, (kSize >> 12) / 64 + 1> held{}, held_writes{};
    const auto run = [&](AotBackgroundTier& tier, uint64_t pc, uint64_t x0, uint64_t x1, uint64_t x2) {
        AotGuestState st{};
        st.x[0] = x0;
        st.x[1] = x1;
        st.x[2] = x2;
        for (uint64_t r = 5; r < 29; ++r) st.x[r] = r * 0x1111;
        for (uint64_t q = 0; q < 32; ++q) st.v[q][0] = st.v[q][1] = q * 0x0101010101010101ull;
        st.x[30] = 0xDEAD2000ull;
        st.sp = 0x80000;
        st.pc = pc;
        st.mem_ctx = reinterpret_cast<uint64_t>(&ctx);
        st.mem_fallback = reinterpret_cast<uint64_t>(&Context::Access);
        st.held_page_bits = held.data();
        st.held_write_bits = held_writes.data();
        st.held_page_count = kSize >> 12;
        const uint8_t* const entry = tier.Lookup(pc);
        CHECK(entry != nullptr);
        CHECK(AotCompiler::Execute(tier, st, mem, entry) == 0xDEAD2000ull && st.exit == AotExitNone);
        for (uint64_t r = 5; r < 29; ++r) CHECK(st.x[r] == r * 0x1111);
        for (uint64_t q = 8; q < 16; ++q) CHECK(st.v[q][0] == q * 0x0101010101010101ull);
        return st.x[0];
    };
    // With the page open, only the test in the compiled code can reach the callback
    const auto verify = [&](AotBackgroundTier& tier) {
        ctx.leave_open = true;
        Context::Protect(mem + kHeld, true);
        const uint64_t value = 5;
        std::memcpy(mem + kHeld, &value, 8);
        for (uint32_t hold = 0; hold < 4; ++hold) {  // bit 0: held for reads, bit 1: for writes
            held.fill(0);
            held_writes.fill(0);
            if (hold & 1) held[(kHeld >> 12) / 64] = uint64_t{1} << ((kHeld >> 12) & 63);
            if (hold & 2) held_writes[(kHeld >> 12) / 64] = uint64_t{1} << ((kHeld >> 12) & 63);
            ctx.reads = ctx.writes = ctx.copies = 0;
            CHECK(run(tier, access_pc, kHeld, kHeld + 8, 0) == 12);
            CHECK(ctx.reads == (hold & 1) && ctx.writes == hold >> 1);
            run(tier, copy_pc, kFree, kHeld, 300);
            CHECK(ctx.copies == (hold & 1));
            CHECK(std::memcmp(mem + kFree, mem + kHeld, 300) == 0);
            ctx.copies = 0;
            run(tier, copy_pc, kHeld, kFree, 300);
            CHECK(ctx.copies == hold >> 1);
            CHECK(std::memcmp(mem + kFree, mem + kHeld, 300) == 0);
            std::memcpy(mem + kHeld, &value, 8);
        }
        held.fill(0);
        held_writes.fill(0);
        ctx.leave_open = false;
    };
    {
        AotBackgroundTier tier(tier_opts, compiler.MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(tier));
        tier.RegisterModule(kBase, kModule, MakeKey(0x7C));
        (void)tier.LookupOrProfile(access_pc);
        (void)tier.LookupOrProfile(copy_pc);
        tier.WaitIdle();
        for (uint32_t i = 0; i < 300; ++i) mem[kHeld + i] = static_cast<uint8_t>(i * 7);
        Context::Protect(mem + kHeld, false);
        const uint8_t* const first = tier.Lookup(access_pc);
        for (uint32_t i = 0; i < 64; ++i) {
            CHECK(tier.GetStats().checked_functions == 0);
            run(tier, access_pc, kHeld, kHeld + 8, 0);
        }
        CHECK(ctx.reads == 64 && ctx.writes == 64);
        for (uint32_t i = 0; i < 64; ++i) {
            for (const uint64_t size : {1, 3, 8, 17, 40, 100, 300}) {
                ctx.copies = 0;
                mem[kFree + size] = 0xEE;
                run(tier, copy_pc, kFree, kHeld, size);
                CHECK(ctx.copies == 1 && mem[kFree + size] == 0xEE);  // one call for the whole block
                Context::Protect(mem + kHeld, true);
                CHECK(std::memcmp(mem + kFree, mem + kHeld, size) == 0);
                Context::Protect(mem + kHeld, false);
            }
        }
        tier.WaitIdle();
        CHECK(tier.GetStats().checked_functions >= 2);
        CHECK(tier.Lookup(access_pc) != first);
        verify(tier);
        tier.Shutdown();
    }
    {
        // The checks come back with the disk cache
        AotBackgroundTier tier(tier_opts, [](const HotFunctionJob&, AotEntry&) { return false; });
        CHECK(AotCompiler::InstallTrampoline(tier));
        CHECK(tier.RegisterModule(kBase, kModule, MakeKey(0x7C)) == 2);
        verify(tier);
        tier.Shutdown();
    }
#ifdef _WIN32
    CHECK(VirtualFree(mem, 0, MEM_RELEASE));
#else
    CHECK(munmap(mem, kSize) == 0);
#endif
    std::printf("PASS TestCheckedAccess\n");
#else
    (void)dir;
#endif
}

// Address bases with other users, and pins written only in a block that constants make unreachable
AOT_TEST_NOINLINE void TestFoldingAndDeadWrites() {
    const uint32_t scaled[] = {
        0x8B010C08u,  // add x8, x0, x1, lsl #3
        0x91004108u,  // add x8, x8, #0x10
        0xF9400102u,  // ldr x2, [x8]
        0x8B020100u,  // add x0, x8, x2
        0xD65F03C0u,  // ret
    };
    const uint32_t self_store[] = {
        0x91002008u,  // add x8, x0, #8
        0xA9017C08u,  // stp x8, xzr, [x0, #0x10]
        0xA9002009u,  // stp x9, x8, [x0]
        0xD65F03C0u,  // ret
    };
    const uint32_t dead_write[] = {
        0x5280008Au,  // mov w10, #4
        0x5280014Du,  // mov w13, #0xa
        0xB500004Du,  // cbnz x13, #8
        0x6E1806B5u,  // mov v21.d[1], v21.d[0]
        0x91000529u,  // add x9, x9, #1
        0x7100054Au,  // subs w10, w10, #1
        0x54FFFF81u,  // b.ne #-0x10
        0xD65F03C0u,  // ret
    };
    constexpr uint64_t kPc = 0x1000, kData = 0x2000;
    const auto run = [&](std::span<const uint32_t> code, uint64_t x0, uint64_t x1, uint64_t x9, std::vector<uint8_t>& mem) {
        std::memcpy(mem.data() + kPc, code.data(), code.size_bytes());
        const auto read = [&](uint64_t pc) -> std::optional<uint32_t> {
            uint32_t word = 0;
            std::memcpy(&word, mem.data() + pc, 4);
            return word;
        };
        BackgroundTierOptions tier_opts;
        tier_opts.hot_threshold = 1;
        tier_opts.worker_threads = 1;
        AotCompiler compiler(AotCompilerOptions::Recomp());
        AotBackgroundTier tier(tier_opts, compiler.MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(tier));
        tier.RegisterModule(kPc, 0x1000, MakeKey(0x7D));
        (void)tier.LookupOrProfile(kPc);
        tier.WaitIdle();
        CHECK(tier.GetStats().compiled_fail == 0);
        AotGuestState st{};
        st.x[0] = x0;
        st.x[1] = x1;
        st.x[9] = x9;
        st.v[21][0] = 0x1122334455667788ull;
        st.v[21][1] = 0x99AABBCCDDEEFF00ull;
        st.x[30] = 0xDEAD0000;
        st.pc = kPc;
        const uint8_t* const entry = tier.Lookup(kPc);
        CHECK(entry != nullptr && AotCompiler::Execute(tier, st, mem.data(), entry) == 0xDEAD0000);
        CHECK(st.v[21][0] == 0x1122334455667788ull && st.v[21][1] == 0x99AABBCCDDEEFF00ull);
        if (code.data() == dead_write) CHECK(st.x[9] == x9 + 4);
        return st.x[0];
    };
    std::vector<uint8_t> mem(0x4000);
    const uint64_t value = 0x123456789ull;
    std::memcpy(mem.data() + kData + 3 * 8 + 16, &value, 8);
    CHECK(run(scaled, kData, 3, 0, mem) == kData + 3 * 8 + 16 + value);
    CHECK(run(self_store, kData, 0, 77, mem) == kData);
    CHECK(run(dead_write, kData, 0, 0x5A5A5A5A5A5Aull, mem) == kData);
    uint64_t out[4];
    std::memcpy(out, mem.data() + kData, sizeof(out));
    CHECK(out[0] == 77 && out[1] == kData + 8 && out[2] == kData + 8 && out[3] == 0);
    std::printf("PASS TestFoldingAndDeadWrites\n");
}

AOT_TEST_NOINLINE void RunAllTests(const std::filesystem::path& dir) {
    TestPromotionAndExclusiveSpills(dir);
    TestZstdTrampolineCall(dir);
    TestExclusiveZeroRegister(dir);
    TestDeadBranchNoResume(dir);
    TestExclusiveContention(dir);
    TestDispatch(dir);
    TestCheckedAccess(dir);
    TestFoldingAndDeadWrites();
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

        // L0 marks for kWtL2 pages, then the L2 summary at kWtL2 and the L1 summary at kWtL1
        std::vector<uint8_t> wt_map(4096, 1);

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
            // HLE NEON memcpy recognizer (LDP Q0, Q1 / STP Q0, Q1 bulk loop, as used by nnSdk):
            {
                const uint32_t neon_memcpy_fn[] = {
                    0xAA0003E3u,  // mov x3, x0
                    0xAA0103E4u,  // mov x4, x1
                    0xAA0203E5u,  // mov x5, x2
                    0xF10100BFu,  // cmp x5, #64
                    0x54000103u,  // b.lo tail (+32 bytes -> cbz)
                    0xACC10480u,  // ldp q0, q1, [x4], #32
                    0xACC10C82u,  // ldp q2, q3, [x4], #32
                    0xAC810460u,  // stp q0, q1, [x3], #32
                    0xAC810C62u,  // stp q2, q3, [x3], #32
                    0xF10100A5u,  // subs x5, x5, #64
                    0xF10100BFu,  // cmp x5, #64
                    0x54FFFF42u,  // b.hs loop64 (-24 bytes)
                    0xB40000A5u,  // cbz x5, done (+20 bytes)
                    0x38401486u,  // ldrb w6, [x4], #1
                    0x38001466u,  // strb w6, [x3], #1
                    0xF10004A5u,  // subs x5, x5, #1
                    0x54FFFFA1u,  // b.ne tail_loop (-12 bytes)
                    0xD65F03C0u,  // ret
                };
                const uint64_t nmc_pc = 0x10640;
                for (size_t i = 0; i < std::size(neon_memcpy_fn); ++i) {
                    std::memcpy(mem + nmc_pc + i * 4, &neon_memcpy_fn[i], 4);
                }
                Internal::SlotTable st_slots;
                Internal::FunctionIR fn_ir = Internal::BuildFunction(nmc_pc, 0, read_va, st_slots, [](uint64_t) { return false; });
                CHECK(fn_ir.error.empty());
                AotCompilerOptions co = AotCompilerOptions::Recomp();
                co.hw_write_track = false;
                co.preempt_check = true;
                co.fastmem_traps = true;
                Internal::CompiledBlob blob;
                CHECK(Internal::CompileFunctionX64(std::move(fn_ir), co, blob).empty());
                CHECK(blob.hle_memcpy);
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

            // HLE-2 / HLE-3 / HLE-4 / HLE-6: strlen, memchr, memcmp, strcmp, IEEE CRC32, fmodf, and LL/SC atomic pair
            {
                // 1) strlen(x0) -> x0
                const uint32_t strlen_fn[] = {
                    0xAA0003E3u,  // mov x3, x0
                    0x38401464u,  // ldrb w4, [x3], #1
                    0x35FFFFE4u,  // cbnz w4, -4
                    0xCB000060u,  // sub x0, x3, x0
                    0xD1000400u,  // sub x0, x0, #1
                    0xD65F03C0u,  // ret
                };
                const uint64_t sl_pc = 0x10700;
                std::memcpy(mem + sl_pc, strlen_fn, sizeof(strlen_fn));
                {
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(sl_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind != 0);
                }
                {
                    // Same function returning a 9-bit count: equal on every short string, not strlen
                    const uint32_t masked_fn[] = {0xAA0003E3u, 0x38401464u, 0x35FFFFE4u, 0xCB000060u,
                                                  0xD1000400u, 0x92402000u /* and x0, x0, #0x1ff */, 0xD65F03C0u};
                    const uint64_t masked_pc = 0x10F40;
                    std::memcpy(mem + masked_pc, masked_fn, sizeof(masked_fn));
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(masked_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind == 0);
                }
                for (uint32_t i = 0; i < 2; ++i) (void)hle_tier.LookupOrProfile(sl_pc);
                hle_tier.WaitIdle();
                const uint8_t* sl_entry = hle_tier.Lookup(sl_pc);
                CHECK(sl_entry != nullptr);
                for (uint64_t off : {0ull, 1ull, 3ull, 31ull, 4064ull, 4080ull, 4095ull}) {
                    for (uint64_t len : {0ull, 1ull, 7ull, 16ull, 31ull, 32ull, 65ull, 300ull}) {
                        const uint64_t p = 0x60000 + off;
                        std::memset(mem + p, 'A', static_cast<size_t>(len));
                        mem[p + len] = 0;
                        AotGuestState st{};
                        st.x[0] = p;
                        st.x[30] = 0x7E000000ull;
                        st.sp = 0x70000;
                        CHECK(AotCompiler::Execute(hle_tier, st, mem, sl_entry, 1) == 0x7E000000ull);
                        CHECK(st.x[0] == len);
                    }
                }

                // 2) memchr(x0, w1, x2) -> x0
                const uint32_t memchr_fn[] = {
                    0x12001C21u,  // and w1, w1, #0xff
                    0xB40000C2u,  // cbz x2, not_found (+24)
                    0x38401403u,  // ldrb w3, [x0], #1
                    0x6B01007Fu,  // cmp w3, w1
                    0x540000A0u,  // b.eq found (+20)
                    0xF1000442u,  // subs x2, x2, #1
                    0x54FFFF81u,  // b.ne loop (-16)
                    0xD2800000u,  // mov x0, #0
                    0xD65F03C0u,  // ret
                    0xD1000400u,  // sub x0, x0, #1
                    0xD65F03C0u,  // ret
                };
                const uint64_t mc_pc = 0x10740;
                std::memcpy(mem + mc_pc, memchr_fn, sizeof(memchr_fn));
                {
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(mc_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind != 0);
                }
                for (uint32_t i = 0; i < 2; ++i) (void)hle_tier.LookupOrProfile(mc_pc);
                hle_tier.WaitIdle();
                const uint8_t* mc_entry = hle_tier.Lookup(mc_pc);
                CHECK(mc_entry != nullptr);
                for (uint64_t off : {0ull, 3ull, 31ull, 4080ull}) {
                    const uint64_t p = 0x62000 + off;
                    std::memset(mem + p, 0x33, 200);
                    mem[p + 137] = 0xA5;
                    AotGuestState st{};
                    st.x[0] = p; st.x[1] = 0x123456A5ull; st.x[2] = 200; st.x[30] = 0x7E000000ull; st.sp = 0x70000;
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, mc_entry, 1) == 0x7E000000ull);
                    CHECK(st.x[0] == p + 137);
                    st.x[0] = p; st.x[1] = 0xA5; st.x[2] = 137;
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, mc_entry, 1) == 0x7E000000ull);
                    CHECK(st.x[0] == 0);
                }

                // 3) memcmp(x0, x1, x2) -> w0
                const uint32_t memcmp_fn[] = {
                    0xB40000E2u,  // cbz x2, equal (+28)
                    0x38401403u,  // ldrb w3, [x0], #1
                    0x38401424u,  // ldrb w4, [x1], #1
                    0x4B040065u,  // sub w5, w3, w4
                    0x350000A5u,  // cbnz w5, diff (+20)
                    0xF1000442u,  // subs x2, x2, #1
                    0x54FFFF61u,  // b.ne loop (-20)
                    0xD2800000u,  // mov x0, #0
                    0xD65F03C0u,  // ret
                    0x2A0503E0u,  // mov w0, w5
                    0xD65F03C0u,  // ret
                };
                const uint64_t mcmp_pc = 0x10780;
                std::memcpy(mem + mcmp_pc, memcmp_fn, sizeof(memcmp_fn));
                {
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(mcmp_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind != 0);
                }
                for (uint32_t i = 0; i < 2; ++i) (void)hle_tier.LookupOrProfile(mcmp_pc);
                hle_tier.WaitIdle();
                const uint8_t* mcmp_entry = hle_tier.Lookup(mcmp_pc);
                CHECK(mcmp_entry != nullptr);
                {
                    const uint64_t pa = 0x64000, pb = 0x65000;
                    for (size_t i = 0; i < 260; ++i) { mem[pa + i] = static_cast<uint8_t>(i); mem[pb + i] = static_cast<uint8_t>(i); }
                    AotGuestState st{};
                    st.x[0] = pa; st.x[1] = pb; st.x[2] = 257; st.x[30] = 0x7E000000ull; st.sp = 0x70000;
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, mcmp_entry, 1) == 0x7E000000ull);
                    CHECK(st.x[0] == 0);
                    mem[pa + 199] = 0x7F; mem[pb + 199] = 0x80;
                    st.x[0] = pa; st.x[1] = pb; st.x[2] = 257;
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, mcmp_entry, 1) == 0x7E000000ull);
                    CHECK(st.x[0] == static_cast<uint32_t>(-1));
                }

                // 4) strcmp(x0, x1) -> w0
                const uint32_t strcmp_fn[] = {
                    0x38401402u,  // ldrb w2, [x0], #1
                    0x38401423u,  // ldrb w3, [x1], #1
                    0x6B03005Fu,  // cmp w2, w3
                    0x54000041u,  // b.ne done (+8)
                    0x35FFFF82u,  // cbnz w2, loop (-16)
                    0x4B030040u,  // sub w0, w2, w3
                    0xD65F03C0u,  // ret
                };
                const uint64_t sc_pc = 0x107C0;
                std::memcpy(mem + sc_pc, strcmp_fn, sizeof(strcmp_fn));
                {
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(sc_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind != 0);
                }
                for (uint32_t i = 0; i < 2; ++i) (void)hle_tier.LookupOrProfile(sc_pc);
                hle_tier.WaitIdle();
                const uint8_t* sc_entry = hle_tier.Lookup(sc_pc);
                CHECK(sc_entry != nullptr);
                {
                    const uint64_t pa = 0x66000 + 4080, pb = 0x68000 + 4070;
                    std::memset(mem + pa, 'z', 90); mem[pa + 90] = 0;
                    std::memset(mem + pb, 'z', 90); mem[pb + 90] = 0;
                    AotGuestState st{};
                    st.x[0] = pa; st.x[1] = pb; st.x[30] = 0x7E000000ull; st.sp = 0x70000;
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, sc_entry, 1) == 0x7E000000ull);
                    CHECK(st.x[0] == 0);
                    mem[pa + 75] = 0x80; mem[pb + 75] = 0x7F;
                    st.x[0] = pa; st.x[1] = pb;
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, sc_entry, 1) == 0x7E000000ull);
                    CHECK(st.x[0] == 1);
                }

                // 5) IEEE 802.3 CRC32 bit-by-bit (TOTK 0x801641f0 / 0x80088e00 pattern): crc32(x0=data, x1=len) -> w0
                const uint32_t crc32_fn[] = {
                    0x12800002u,  // mov w2, #0xffffffff
                    0x52906405u,  // mov w5, #0x8320
                    0x72BDB705u,  // movk w5, #0xedb8, lsl #16
                    0xB4000181u,  // cbz x1, done (+48)
                    0x38401403u,  // ldrb w3, [x0], #1
                    0x4A030042u,  // eor w2, w2, w3
                    0x52800104u,  // mov w4, #8
                    0x53017C46u,  // lsr w6, w2, #1
                    0x7200005Fu,  // tst w2, #1
                    0x4A0500C2u,  // eor w2, w6, w5
                    0x1A861042u,  // csel w2, w2, w6, ne
                    0x71000484u,  // subs w4, w4, #1
                    0x54FFFF61u,  // b.ne bit_loop (-20)
                    0xF1000421u,  // subs x1, x1, #1
                    0x54FFFEC1u,  // b.ne byte_loop (-40)
                    0x2A2203E0u,  // mvn w0, w2
                    0xD65F03C0u,  // ret
                };
                const uint64_t crc_pc = 0x10800;
                std::memcpy(mem + crc_pc, crc32_fn, sizeof(crc32_fn));
                {
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(crc_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind != 0);
                }
                for (uint32_t i = 0; i < 2; ++i) (void)hle_tier.LookupOrProfile(crc_pc);
                hle_tier.WaitIdle();
                const uint8_t* crc_entry = hle_tier.Lookup(crc_pc);
                CHECK(crc_entry != nullptr);
                {
                    const char* check_str = "123456789";  // IEEE 802.3 standard check value = 0xCBF43926
                    std::memcpy(mem + 0x6A000, check_str, 9);
                    AotGuestState st{};
                    st.x[0] = 0x6A000; st.x[1] = 9; st.x[30] = 0x7E000000ull; st.sp = 0x70000;
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, crc_entry, 1) == 0x7E000000ull);
                    CHECK(st.x[0] == 0xCBF43926u);
                }

                // Replace MOV/MOVK by a PC-relative load of the polynomial.
                // Reusing this blob after a table patch would compute the old CRC.
                {
                    constexpr uint64_t pc = 0x11800, literal = 0x12804;
                    std::memcpy(mem + pc, crc32_fn, sizeof(crc32_fn));
                    const uint32_t load[] = {0x18008005u, 0xD503201Fu};  // ldr w5, .+4096; nop
                    const uint32_t poly = 0xEDB88320u;
                    std::memcpy(mem + pc + 4, load, sizeof(load));
                    std::memcpy(mem + literal, &poly, sizeof(poly));
                    HotFunctionJob job{};
                    job.module_size = kMemSize;
                    job.guest_pc = job.module_offset = pc;
                    AotEntry entry;
                    AotCompiler compiler(hle_opts);
                    CHECK(compiler.CompileFunction(job, read_va, {}, 0, entry, nullptr, nullptr, read_blk));
                    bool covered = false;
                    for (const AotCodeRange& range : entry.guest_ranges) {
                        if (literal - range.module_offset >= range.size) continue;
                        CHECK(range.content_hash == HashBytes64(mem + range.module_offset, range.size));
                        mem[literal] ^= 1;
                        CHECK(range.content_hash != HashBytes64(mem + range.module_offset, range.size));
                        mem[literal] ^= 1;
                        covered = true;
                    }
                    CHECK(covered);
                }

                // 6) Reject an approximate fmodf based on a rounded quotient.
                const uint32_t fmodf_fn[] = {
                    0x1E211802u,  // fdiv s2, s0, s1
                    0x1E25C042u,  // frintz s2, s2
                    0x1F018040u,  // fmsub s0, s2, s1, s0  (s0 - s2 * s1)
                    0xD65F03C0u,  // ret
                };
                const uint64_t fm_pc = 0x10880;
                std::memcpy(mem + fm_pc, fmodf_fn, sizeof(fmodf_fn));
                {
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(fm_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind == 0);  // Rounded division is not equivalent to fmod.
                }
                for (uint32_t i = 0; i < 2; ++i) (void)hle_tier.LookupOrProfile(fm_pc);
                hle_tier.WaitIdle();
                const uint8_t* fm_entry = hle_tier.Lookup(fm_pc);
                CHECK(fm_entry != nullptr);
                {
                    AotGuestState st{};
                    const float a = 10.75f, b = 3.0f;
                    uint32_t ab = 0, bb = 0, rb = 0;
                    std::memcpy(&ab, &a, 4); std::memcpy(&bb, &b, 4);
                    st.v[0][0] = ab; st.v[1][0] = bb; st.x[30] = 0x7E000000ull; st.sp = 0x70000;
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, fm_entry, 1) == 0x7E000000ull);
                    rb = static_cast<uint32_t>(st.v[0][0]);
                    float rf = 0.0f; std::memcpy(&rf, &rb, 4);
                    CHECK(std::fabs(rf - std::fmod(a, b)) < 1e-6f);
                    // 2^26 / 3 rounds up in float, so the guest returns -2 instead of +1.
                    st.v[0][0] = std::bit_cast<uint32_t>(0x1p26f);
                    st.v[1][0] = std::bit_cast<uint32_t>(3.0f);
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, fm_entry, 1) == 0x7E000000ull);
                    CHECK(st.v[0][0] == std::bit_cast<uint32_t>(-2.0f));
                    CHECK((st.v[0][0] >> 32) == 0 && st.v[0][1] == 0);
                }

                // 7) HLE-6: Intra-block LDAXR / ADD / STLXR / CBNZ atomic pair elision
                const uint32_t atomic_add_fn[] = {
                    0x885FFC02u,  // ldaxr w2, [x0]
                    0x0B010043u,  // add w3, w2, w1
                    0x8804FC03u,  // stlxr w4, w3, [x0]
                    0x35FFFFA4u,  // cbnz w4, -12
                    0x2A0203E0u,  // mov w0, w2
                    0xD65F03C0u,  // ret
                };
                const uint64_t at_pc = 0x108C0;
                std::memcpy(mem + at_pc, atomic_add_fn, sizeof(atomic_add_fn));
                for (uint32_t i = 0; i < 2; ++i) (void)hle_tier.LookupOrProfile(at_pc);
                hle_tier.WaitIdle();
                const uint8_t* at_entry = hle_tier.Lookup(at_pc);
                CHECK(at_entry != nullptr);
                {
                    uint32_t cell = 41;
                    std::memcpy(mem + 0x6B000, &cell, 4);
                    AotGuestState st{};
                    st.x[0] = 0x6B000; st.x[1] = 7; st.x[30] = 0x7E000000ull; st.sp = 0x70000;
                    st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                    st.wt_l2_offset = static_cast<uint32_t>(kWtL2);
                    st.wt_l1_offset = static_cast<uint32_t>(kWtL1);
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, at_entry, 1) == 0x7E000000ull);
                    CHECK(st.x[0] == 41);
                    std::memcpy(&cell, mem + 0x6B000, 4);
                    CHECK(cell == 48);
                    CHECK(st.excl_addr == ~uint64_t{0});
                }

                // 8) Castagnoli CRC32C (0x82F63B78) hardware SSE4.2 fast-path
                const uint32_t crc32c_fn[] = {
                    0x12800002u,  // mov w2, #0xffffffff
                    0x52876F05u,  // mov w5, #0x3b78
                    0x72B05EC5u,  // movk w5, #0x82f6, lsl #16
                    0xB4000181u,  // cbz x1, done (+48)
                    0x38401403u,  // ldrb w3, [x0], #1
                    0x4A030042u,  // eor w2, w2, w3
                    0x52800104u,  // mov w4, #8
                    0x53017C46u,  // lsr w6, w2, #1
                    0x7200005Fu,  // tst w2, #1
                    0x4A0500C2u,  // eor w2, w6, w5
                    0x1A861042u,  // csel w2, w2, w6, ne
                    0x71000484u,  // subs w4, w4, #1
                    0x54FFFF61u,  // b.ne bit_loop (-20)
                    0xF1000421u,  // subs x1, x1, #1
                    0x54FFFEC1u,  // b.ne byte_loop (-40)
                    0x2A2203E0u,  // mvn w0, w2
                    0xD65F03C0u,  // ret
                };
                const uint64_t crc32c_pc = 0x10900;
                std::memcpy(mem + crc32c_pc, crc32c_fn, sizeof(crc32c_fn));
                {
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(crc32c_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind != 0);
                }
                for (uint32_t i = 0; i < 2; ++i) (void)hle_tier.LookupOrProfile(crc32c_pc);
                hle_tier.WaitIdle();
                const uint8_t* crc32c_entry = hle_tier.Lookup(crc32c_pc);
                CHECK(crc32c_entry != nullptr);
                {
                    const char* check_str = "123456789";  // Castagnoli CRC32C check value = 0xE3069283
                    std::memcpy(mem + 0x6A000, check_str, 9);
                    AotGuestState st{};
                    st.x[0] = 0x6A000; st.x[1] = 9; st.x[30] = 0x7E000000ull; st.sp = 0x70000;
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, crc32c_entry, 1) == 0x7E000000ull);
                    CHECK(st.x[0] == 0xE3069283u);
                }

                // 9) Rejection & exact-kind checks: strnlen must match Strnlen (not Strlen); signed-byte memcmp must NOT match memcmp.
                const uint32_t strnlen_fn[] = {
                    0xD2800003u,  // mov x3, #0
                    0xEB01007Fu,  // cmp x3, x1
                    0x540000A2u,  // b.hs done (+20)
                    0x38636804u,  // ldrb w4, [x0, x3]
                    0x34000064u,  // cbz w4, done (+12)
                    0x91000463u,  // add x3, x3, #1
                    0x17FFFFFBu,  // b loop (-20)
                    0xAA0303E0u,  // mov x0, x3
                    0xD65F03C0u,  // ret
                };
                const uint64_t snl_pc = 0x10960;
                std::memcpy(mem + snl_pc, strnlen_fn, sizeof(strnlen_fn));
                {
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(snl_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind == 5);  // HleKind::Strnlen (not Strlen == 4)
                }
                const uint32_t signed_memcmp_fn[] = {
                    0xB40000E2u,  // cbz x2, equal (+28)
                    0x38C01403u,  // ldrsb w3, [x0], #1
                    0x38C01424u,  // ldrsb w4, [x1], #1
                    0x4B040065u,  // sub w5, w3, w4
                    0x350000A5u,  // cbnz w5, diff (+20)
                    0xF1000442u,  // subs x2, x2, #1
                    0x54FFFF61u,  // b.ne loop (-20)
                    0xD2800000u,  // mov x0, #0
                    0xD65F03C0u,  // ret
                    0x2A0503E0u,  // mov w0, w5
                    0xD65F03C0u,  // ret
                };
                const uint64_t smc_pc = 0x109A0;
                std::memcpy(mem + smc_pc, signed_memcmp_fn, sizeof(signed_memcmp_fn));
                {
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(smc_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind == 0);
                }
                // Reverse memrchr (real nnSdk 0x846edfd0 pattern) must NOT match forward memchr.
                const uint32_t memrchr_fn[] = {
                    0x12001C28u,  // and w8, w1, #0xff
                    0xB4000122u,  // cbz x2, not_found (+36)
                    0x8B02000Au,  // add x10, x0, x2
                    0xD1000449u,  // sub x9, x2, #1
                    0xAA0903E2u,  // mov x2, x9
                    0x385FF14Au,  // ldurb w10, [x10, #-1]
                    0x6B08015Fu,  // cmp w10, w8
                    0x54FFFF41u,  // b.ne loop (-24)
                    0x8B090000u,  // add x0, x0, x9
                    0xD65F03C0u,  // ret
                    0xAA1F03E0u,  // mov x0, xzr
                    0xD65F03C0u,  // ret
                };
                const uint64_t mrc_pc = 0x109E0;
                std::memcpy(mem + mrc_pc, memrchr_fn, sizeof(memrchr_fn));
                {
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(mrc_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind == 0);
                }

                // 10) HLE-5: Embedded LZ4_decompress_safe(src=X0, dst=X1, compressedSize=W2, dstCapacity=W3) -> W0
                const uint32_t lz4_fn[] = {
                    0x2A030044u, 0x37F80C64u, 0x8B22C007u, 0x8B23C029u, 0xEB07001Fu, 0x54000BA2u, 0xAA0103E3u, 0x38401408u,
                    0x53047D02u, 0x71003C5Fu, 0x540005C0u, 0xCB0000E4u, 0x6B04005Fu, 0x540008E8u, 0xCB030124u, 0x6B04005Fu,
                    0x54000888u, 0x34000142u, 0x2A0203E4u, 0xD2800002u, 0x38626805u, 0x38226865u, 0x91000442u, 0xEB02009Fu,
                    0x54FFFF81u, 0x8B040000u, 0x8B040063u, 0xEB0000FFu, 0x54000340u, 0xCB0000E2u, 0xF100045Fu, 0x540007EDu,
                    0x78402406u, 0x34000766u, 0xCB010062u, 0x6B0200DFu, 0x54000708u, 0x12000D08u, 0x11001104u, 0x71003D1Fu,
                    0x54000380u, 0xCB030122u, 0x6B02009Fu, 0x540006A8u, 0xCB262066u, 0xD2800002u, 0x386268C5u, 0x38226865u,
                    0x91000442u, 0x6B02009Fu, 0x54FFFF88u, 0x8B244063u, 0xEB0000FFu, 0x54FFFA48u, 0x4B010060u, 0xD65F03C0u,
                    0xCB030125u, 0x14000007u, 0x38401404u, 0x0B040042u, 0x6B05005Fu, 0x54000328u, 0x7103FC9Fu, 0x54000241u,
                    0xEB07001Fu, 0x54FFFF23u, 0x12800020u, 0xD65F03C0u, 0xCB030125u, 0x52800264u, 0x14000007u, 0x38401402u,
                    0x0B020084u, 0x6B05009Fu, 0x540001C8u, 0x7103FC5Fu, 0x540001C1u, 0xEB07001Fu, 0x54FFFF23u, 0x128000C0u,
                    0xD65F03C0u, 0xCB0000E4u, 0x6B04005Fu, 0x54FFF7C9u, 0x12800060u, 0xD65F03C0u, 0x12800040u, 0xD65F03C0u,
                    0x128000E0u, 0xD65F03C0u, 0x35FFFA44u, 0x17FFFFD9u, 0x128000A0u, 0xD65F03C0u, 0x12800080u, 0xD65F03C0u,
                    0x12800100u, 0xD65F03C0u, 0x52800000u, 0xD65F03C0u, 0x12800000u, 0xD65F03C0u,
                };
                const uint64_t lz4_pc = 0x10A40;
                std::memcpy(mem + lz4_pc, lz4_fn, sizeof(lz4_fn));
                {
                    Internal::SlotTable s;
                    Internal::FunctionIR ir = Internal::BuildFunction(lz4_pc, 0, read_va, s, [](uint64_t) { return false; });
                    Internal::CompiledBlob b;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, b).empty());
                    CHECK(b.hle_kind != 0);
                }
                {
                    // A distinct, untested return on the zero-trip bypass must
                    // disqualify an otherwise identical decoder.
                    const auto variant = [&](uint64_t pc) {
                        return pc == lz4_pc + 91 * 4 ? 0xD65F03C0u : read_va(pc);
                    };
                    Internal::SlotTable slots;
                    Internal::FunctionIR ir = Internal::BuildFunction(lz4_pc, 0, variant, slots, [](uint64_t) { return false; });
                    Internal::CompiledBlob blob;
                    CHECK(Internal::CompileFunctionX64(std::move(ir), hle_opts, blob).empty());
                    CHECK(blob.hle_kind == 0);
                }
                for (uint32_t i = 0; i < 2; ++i) (void)hle_tier.LookupOrProfile(lz4_pc);
                hle_tier.WaitIdle();
                const uint8_t* lz4_entry = hle_tier.Lookup(lz4_pc);
                CHECK(lz4_entry != nullptr);
                {
                    // Valid LZ4 block: "AB" + 20-byte RLE match (offset=2) + "12345" -> 27 bytes
                    const uint8_t comp[] = {0x2Fu, 'A', 'B', 0x02u, 0x00u, 0x01u, 0x50u, '1', '2', '3', '4', '5'};
                    const uint8_t exp[]  = {'A','B','A','B','A','B','A','B','A','B','A','B','A','B','A','B','A','B','A','B','A','B','1','2','3','4','5'};
                    const uint64_t src_va = 0x6C000, dst_va = 0x6D000;
                    std::memcpy(mem + src_va, comp, sizeof(comp));
                    std::memset(mem + dst_va, 0xEE, 64);
                    std::fill(wt_map.begin(), wt_map.end(), uint8_t{0});
                    AotGuestState st{};
                    st.x[0] = src_va; st.x[1] = dst_va; st.x[2] = sizeof(comp); st.x[3] = 64;
                    st.x[30] = 0x7E000000ull; st.sp = 0x70000;
                    st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                    st.wt_l2_offset = static_cast<uint32_t>(kWtL2);
                    st.wt_l1_offset = static_cast<uint32_t>(kWtL1);
                    st.wt_pages = kWtL2;
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, lz4_entry, 1) == 0x7E000000ull);
                    CHECK(st.x[0] == sizeof(exp));
                    CHECK(std::memcmp(mem + dst_va, exp, sizeof(exp)) == 0);
                    CHECK(wt_map[dst_va >> 12] == 1);

                    // Corrupt LZ4 block (offset=0): must fall back to generic and return exact -6
                    const uint8_t bad[] = {0x10u, 'A', 0x00u, 0x00u};
                    std::memcpy(mem + src_va, bad, sizeof(bad));
                    st.x[0] = src_va; st.x[1] = dst_va; st.x[2] = sizeof(bad); st.x[3] = 64;
                    CHECK(AotCompiler::Execute(hle_tier, st, mem, lz4_entry, 1) == 0x7E000000ull);
                    CHECK(static_cast<int32_t>(st.x[0]) == -6);
                }
            }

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
                            const uint64_t l2 = kWtL2 + (pg >> 9);
                            const uint64_t l1 = kWtL1 + (pg >> 18);
                            CHECK(wt_map[pg] != 0);
                            CHECK(l2 < wt_map.size() && wt_map[l2] != 0);
                            CHECK(l1 < wt_map.size() && wt_map[l1] != 0);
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
            // Function 3b: ldxr x0, [x3]; add w9, w0, #1; stxr w2, w9, [x3]; ret (narrower store in
            // the same block, Crash Bandicoot's job counter: must succeed like Dynarmic)
            const uint64_t narrow_pc = 0x10F00;
            const uint32_t narrow_fn[] = {
                0xC85F7C60u,  // ldxr x0, [x3]
                0x11000409u,  // add w9, w0, #1
                0x88027C69u,  // stxr w2, w9, [x3]
                0xD65F03C0u,  // ret
            };
            for (size_t i = 0; i < std::size(narrow_fn); ++i) std::memcpy(mem + narrow_pc + i * 4, &narrow_fn[i], 4);
            // Function 3c: the same with the STXR in a loop header (two predecessors), so it is not
            // paired with the LDXR and checks the reservation in the guest state
            const uint64_t narrow_loop_pc = 0x10F20;
            const uint32_t narrow_loop_fn[] = {
                0xC85F7C60u,  // ldxr x0, [x3]
                0x11000409u,  // add w9, w0, #1
                0x14000001u,  // b 0x10F2C
                0x88027C69u,  // 0x10F2C: stxr w2, w9, [x3]
                0xB5000041u,  // cbnz x1, 0x10F38
                0x17FFFFFEu,  // b 0x10F2C
                0xD65F03C0u,  // 0x10F38: ret
            };
            for (size_t i = 0; i < std::size(narrow_loop_fn); ++i) std::memcpy(mem + narrow_loop_pc + i * 4, &narrow_loop_fn[i], 4);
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
            for (uint64_t pc : {oob_pc, alias_pc, mismatch_pc, narrow_pc, narrow_loop_pc, rsqrts_pc, pbase_pc, fma_fz_pc, addv_pc, vzu_pc, est_pc}) {
                for (int k = 0; k < 3; ++k) (void)safe_tier.LookupOrProfile(pc);
            }
            safe_tier.WaitIdle();
            CHECK(safe_tier.Lookup(oob_pc) != nullptr);
            CHECK(safe_tier.Lookup(alias_pc) != nullptr);
            CHECK(safe_tier.Lookup(mismatch_pc) != nullptr);
            CHECK(safe_tier.Lookup(narrow_pc) != nullptr);
            CHECK(safe_tier.Lookup(narrow_loop_pc) != nullptr);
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

            // LDXR x0 (64-bit) followed by STXR w9 (32-bit) at the same address must succeed and
            // write the low word only, paired in one block or checked through the guest state
            for (uint64_t pc : {narrow_pc, narrow_loop_pc}) {
                const uint64_t cell = 0x52080;
                const uint64_t orig = 0xAAAAAAAA7FFFFFFFull;
                std::memcpy(mem + cell, &orig, 8);
                AotGuestState st{};
                st.x[1] = 1;
                st.x[2] = 7;
                st.x[3] = cell;
                st.x[30] = 0xDEAD3009ull;
                st.sp = 0x80000;
                st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                st.wt_l2_offset = static_cast<uint32_t>(kWtL2);
                st.wt_l1_offset = static_cast<uint32_t>(kWtL1);
                st.wt_pages = kWtL2;
                CHECK(AotCompiler::Execute(safe_tier, st, mem, safe_tier.Lookup(pc)) == 0xDEAD3009ull);
                CHECK(st.exit == AotExitNone);
                CHECK(st.x[0] == orig);
                CHECK(st.x[2] == 0);
                uint64_t after = 0;
                std::memcpy(&after, mem + cell, 8);
                CHECK(after == 0xAAAAAAAA80000000ull);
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
            // FCCMP with a failed condition loads its flags without an exception. FCMPE raises an
            // invalid exception on a quiet NaN, also when its flags feed a fused condition.
            {
                const uint64_t fccmp_pc = 0x10F80;
                const uint64_t fcmpe_pc = 0x10FA0;
                const uint64_t fcmpe_cset_pc = 0x10FC0;
                const uint32_t fccmp_code[] = {
                    0x1E210400u,  // fccmp s0, s1, #0, eq
                    0xD65F03C0u,  // ret
                };
                const uint32_t fcmpe_code[] = {
                    0x1E212010u,  // fcmpe s0, s1
                    0xD65F03C0u,  // ret
                };
                const uint32_t fcmpe_cset_code[] = {
                    0x1E212010u,  // fcmpe s0, s1
                    0x1A9F17E0u,  // cset w0, eq
                    0xD65F03C0u,  // ret
                };
                std::memcpy(mem + fccmp_pc, fccmp_code, sizeof(fccmp_code));
                std::memcpy(mem + fcmpe_pc, fcmpe_code, sizeof(fcmpe_code));
                std::memcpy(mem + fcmpe_cset_pc, fcmpe_cset_code, sizeof(fcmpe_cset_code));
                for (uint64_t pc : {fccmp_pc, fcmpe_pc, fcmpe_cset_pc}) {
                    for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(pc);
                }
                safe_tier.WaitIdle();
                CHECK(safe_tier.Lookup(fccmp_pc) != nullptr);
                CHECK(safe_tier.Lookup(fcmpe_pc) != nullptr);
                CHECK(safe_tier.Lookup(fcmpe_cset_pc) != nullptr);
                const auto run = [&](uint64_t pc, uint32_t s0, uint32_t nzcv, uint64_t ret) {
                    std::unique_ptr<AotGuestState> st = std::make_unique<AotGuestState>();
                    const uint32_t one = 0x3F800000u;
                    std::memcpy(st->v[0], &s0, 4);
                    std::memcpy(st->v[1], &one, 4);
                    st->nzcv = nzcv;
                    st->fpsr = 0;
                    st->x[0] = 0x55;
                    st->x[30] = ret;
                    st->sp = 0x80000;
                    CHECK(AotCompiler::Execute(safe_tier, *st, mem, safe_tier.Lookup(pc)) == ret);
                    return st;
                };
                const uint32_t snan = 0x7F800001u, qnan = 0x7FC00000u;
                {
                    const std::unique_ptr<AotGuestState> st = run(fccmp_pc, snan, 0, 0xDEAD3020ull);
                    CHECK(st->nzcv == 0);
                    CHECK((st->fpsr & 0x01u) == 0);
                }
                {
                    const std::unique_ptr<AotGuestState> st = run(fccmp_pc, snan, 0x40000000u, 0xDEAD3021ull);
                    CHECK(st->nzcv == 0x30000000u);
                    CHECK((st->fpsr & 0x01u) != 0);
                }
                {
                    const std::unique_ptr<AotGuestState> st = run(fcmpe_pc, qnan, 0, 0xDEAD3022ull);
                    CHECK(st->nzcv == 0x30000000u);
                    CHECK((st->fpsr & 0x01u) != 0);
                }
                {
                    const std::unique_ptr<AotGuestState> st = run(fcmpe_cset_pc, qnan, 0, 0xDEAD3023ull);
                    CHECK(st->x[0] == 0);
                    CHECK((st->fpsr & 0x01u) != 0);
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
            // Wave S1: table-driven CRC32ISO (8/16/32/64 + same-arg), FPCompare fusion (all 14 conds + NaN),
            // scaled-index LEA + disp, non-destructive AND masks, RORX, FNEG/FABS, and intra-block CSE.
            {
                // 1) CRC32B/H/W/X IEEE 802.3 (including same-arg crc32x w4, w4, x4)
                const auto ref_crc32_bytes = [](uint32_t crc, uint64_t val, int nbytes) {
                    for (int b = 0; b < nbytes; ++b) {
                        crc ^= static_cast<uint32_t>((val >> (b * 8)) & 0xFFu);
                        for (int bit = 0; bit < 8; ++bit) {
                            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
                        }
                    }
                    return crc;
                };
                const uint64_t crc_pc = 0x10940;
                const uint32_t crc_code[] = {
                    0x1AC14000u,  // crc32b w0, w0, w1
                    0x1AC24400u,  // crc32h w0, w0, w2
                    0x1AC34800u,  // crc32w w0, w0, w3
                    0x9AC44C00u,  // crc32x w0, w0, x4
                    0x9AC44C84u,  // crc32x w4, w4, x4 (same-arg test)
                    0xD65F03C0u,  // ret
                };
                std::memcpy(mem + crc_pc, crc_code, sizeof(crc_code));
                for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(crc_pc);
                safe_tier.WaitIdle();
                CHECK(safe_tier.Lookup(crc_pc) != nullptr);
                std::unique_ptr<AotGuestState> st = std::make_unique<AotGuestState>();
                const uint32_t c0 = 0x12345678u;
                const uint64_t v1 = 0xABull, v2 = 0xBEEFull, v3 = 0xCAFEBABEull, v4 = 0x0123456789ABCDEFull;
                st->x[0] = c0;
                st->x[1] = v1;
                st->x[2] = v2;
                st->x[3] = v3;
                st->x[4] = v4;
                st->x[30] = 0xDEAD3014ull;
                st->sp = 0x80000;
                CHECK(AotCompiler::Execute(safe_tier, *st, mem, safe_tier.Lookup(crc_pc)) == 0xDEAD3014ull);
                uint32_t exp = ref_crc32_bytes(c0, v1, 1);
                exp = ref_crc32_bytes(exp, v2, 2);
                exp = ref_crc32_bytes(exp, v3, 4);
                exp = ref_crc32_bytes(exp, v4, 8);
                const uint32_t exp_same = ref_crc32_bytes(static_cast<uint32_t>(v4), v4, 8);
                CHECK(st->x[0] == exp);
                CHECK(st->x[4] == exp_same);

                // 2) FPCompare fusion across all 14 ARM64 condition codes (LT, EQ, GT, NaN)
                const float test_a[4] = {1.0f, 2.0f, 3.0f, std::numeric_limits<float>::quiet_NaN()};
                const float test_b[4] = {2.0f, 2.0f, 2.0f, 2.0f};
                // ARM64 NZCV for LT(8), EQ(6), GT(2), NaN(3)
                const uint32_t nzcv_case[4] = {0x80000000u, 0x60000000u, 0x20000000u, 0x30000000u};
                const auto eval_cond = [](uint32_t nzcv, uint32_t cond) -> uint64_t {
                    const bool n = ((nzcv >> 31) & 1u) != 0, z = ((nzcv >> 30) & 1u) != 0,
                               c = ((nzcv >> 29) & 1u) != 0, v = ((nzcv >> 28) & 1u) != 0;
                    bool r = false;
                    switch (cond >> 1) {
                    case 0: r = z; break;
                    case 1: r = c; break;
                    case 2: r = n; break;
                    case 3: r = v; break;
                    case 4: r = c && !z; break;
                    case 5: r = (n == v); break;
                    case 6: r = !z && (n == v); break;
                    default: r = true; break;
                    }
                    if (cond & 1u) r = !r;
                    return r ? 1ull : 0ull;
                };
                for (uint32_t cond = 0; cond < 14; ++cond) {
                    const uint64_t fp_pc = 0x10980 + static_cast<uint64_t>(cond) * 16;
                    const uint32_t fp_code[3] = {
                        0x1E212000u,                                   // fcmp s0, s1
                        0x1A9F07E0u | (((cond ^ 1u) & 0xFu) << 12),    // cset w0, <cond>
                        0xD65F03C0u,                                   // ret
                    };
                    std::memcpy(mem + fp_pc, fp_code, sizeof(fp_code));
                    for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(fp_pc);
                    safe_tier.WaitIdle();
                    const uint8_t* fn_ptr = safe_tier.Lookup(fp_pc);
                    CHECK(fn_ptr != nullptr);
                    for (int tc = 0; tc < 4; ++tc) {
                        std::unique_ptr<AotGuestState> fst = std::make_unique<AotGuestState>();
                        std::memcpy(fst->v[0], &test_a[tc], 4);
                        std::memcpy(fst->v[1], &test_b[tc], 4);
                        fst->x[30] = 0xDEAD3015ull;
                        fst->sp = 0x80000;
                        CHECK(AotCompiler::Execute(safe_tier, *fst, mem, fn_ptr) == 0xDEAD3015ull);
                        CHECK(fst->x[0] == eval_cond(nzcv_case[tc], cond));
                    }
                }

                // 3) Scaled-index LEA + disp, AND masks, RORX, FNEG/FABS, CSE
                const uint64_t s1_pc = 0x10A80;
                const uint32_t s1_code[] = {
                    0x8B010C05u,  // add x5, x0, x1, lsl #3
                    0x910080A5u,  // add x5, x5, #0x20
                    0x8B010C06u,  // add x6, x0, x1, lsl #3 (CSE)
                    0x92407C47u,  // and x7, x2, #0xFFFFFFFF
                    0x92401C48u,  // and x8, x2, #0xFF
                    0x92403C49u,  // and x9, x2, #0xFFFF
                    0x93C2444Au,  // ror x10, x2, #17
                    0x1E214000u,  // fneg s0, s0
                    0x1E20C021u,  // fabs s1, s1
                    0xD65F03C0u,  // ret
                };
                std::memcpy(mem + s1_pc, s1_code, sizeof(s1_code));
                for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(s1_pc);
                safe_tier.WaitIdle();
                CHECK(safe_tier.Lookup(s1_pc) != nullptr);
                std::unique_ptr<AotGuestState> sst = std::make_unique<AotGuestState>();
                sst->x[0] = 0x10000ull;
                sst->x[1] = 7ull;
                sst->x[2] = 0xFEDCBA9876543210ull;
                const float in_s0 = 3.5f, in_s1 = -7.25f;
                std::memcpy(sst->v[0], &in_s0, 4);
                std::memcpy(sst->v[1], &in_s1, 4);
                sst->x[30] = 0xDEAD3016ull;
                sst->sp = 0x80000;
                CHECK(AotCompiler::Execute(safe_tier, *sst, mem, safe_tier.Lookup(s1_pc)) == 0xDEAD3016ull);
                CHECK(sst->x[5] == 0x10000ull + 7ull * 8ull + 0x20ull);
                CHECK(sst->x[6] == 0x10000ull + 7ull * 8ull);
                CHECK(sst->x[7] == 0x76543210ull);
                CHECK(sst->x[8] == 0x10ull);
                CHECK(sst->x[9] == 0x3210ull);
                const uint64_t exp_ror = (0xFEDCBA9876543210ull >> 17) | (0xFEDCBA9876543210ull << (64 - 17));
                CHECK(sst->x[10] == exp_ror);
                float out_s0 = 0.0f, out_s1 = 0.0f;
                std::memcpy(&out_s0, sst->v[0], 4);
                std::memcpy(&out_s1, sst->v[1], 4);
                CHECK(out_s0 == -3.5f);
                CHECK(out_s1 == 7.25f);
            }
            // Wave S2: local Q9..Q31 pinning (free xmm6..4 + borrowed global Q0..Q8), FCMP+FMOV alias safety,
            // expanded GPR pinning (r9 + unused global borrow), and 64-bit RMW/RHS [r15+off] folding.
            {
                // 1) Hot SIMD loop over Q16..Q20 (triggers local_q_pins + borrowed global Q0..Q8)
                const uint64_t qloop_pc = 0x10B00;
                const uint32_t qloop_code[] = {
                    0x4E31D610u,  // fadd v16.4s, v16.4s, v17.4s
                    0x4E33D652u,  // fadd v18.4s, v18.4s, v19.4s
                    0x4E32D610u,  // fadd v16.4s, v16.4s, v18.4s
                    0x4E34D631u,  // fadd v17.4s, v17.4s, v20.4s
                    0xF1000400u,  // subs x0, x0, #1
                    0x54FFFF61u,  // b.ne -20 (loop)
                    0xD65F03C0u,  // ret
                };
                std::memcpy(mem + qloop_pc, qloop_code, sizeof(qloop_code));
                for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(qloop_pc);
                safe_tier.WaitIdle();
                CHECK(safe_tier.Lookup(qloop_pc) != nullptr);
                std::unique_ptr<AotGuestState> qst = std::make_unique<AotGuestState>();
                const float v_init[4] = {1.0f, 2.0f, 3.0f, 4.0f};
                const float v_one[4] = {0.5f, 0.5f, 0.5f, 0.5f};
                for (int q = 16; q <= 20; ++q) std::memcpy(qst->v[q], q == 16 ? v_init : v_one, 16);
                // Preserve untouched global Q0..Q8 across borrowed Q pins
                const uint64_t q_sentinel[2] = {0x1122334455667788ull, 0x99AABBCCDDEEFF00ull};
                for (int q = 0; q <= 8; ++q) std::memcpy(qst->v[q], q_sentinel, 16);
                qst->x[0] = 5;
                qst->x[30] = 0xDEAD3017ull;
                qst->sp = 0x80000;
                CHECK(AotCompiler::Execute(safe_tier, *qst, mem, safe_tier.Lookup(qloop_pc)) == 0xDEAD3017ull);
                for (int q = 0; q <= 8; ++q) {
                    uint64_t chk[2] = {};
                    std::memcpy(chk, qst->v[q], 16);
                    CHECK(chk[0] == q_sentinel[0] && chk[1] == q_sentinel[1]);
                }
                float q16_out[4] = {};
                std::memcpy(q16_out, qst->v[16], 16);
                // Iter 1: v16+=0.5, v18=1.0, v16+=1.0, v17=1.0; iter 2..5 accumulate deterministically.
                // Recompute expected in float:
                float e16 = 1.0f, e17 = 0.5f, e18 = 0.5f, e19 = 0.5f, e20 = 0.5f;
                for (int it = 0; it < 5; ++it) {
                    e16 += e17;
                    e18 += e19;
                    e16 += e18;
                    e17 += e20;
                }
                CHECK(q16_out[0] == e16);

                // 2) Regression: fused FCMP on borrowed local Q17 followed by FMOV D17, X8 before B.VC
                const uint64_t fcmp_q17_pc = 0x10B40;
                const uint32_t fcmp_q17_code[] = {
                    0x1E202228u,  // fcmp s17, #0.0 (s17 = 1.0f -> ordered, V=0)
                    0x9E670111u,  // fmov d17, x8   (x8 = qNaN bits -> clobbers Q17!)
                    0x54000047u,  // b.vc +8        (must be TAKEN based on pre-clobber s17!)
                    0xD2800020u,  // mov x0, #1     (skipped!)
                    0xD65F03C0u,  // ret
                };
                std::memcpy(mem + fcmp_q17_pc, fcmp_q17_code, sizeof(fcmp_q17_code));
                for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(fcmp_q17_pc);
                safe_tier.WaitIdle();
                CHECK(safe_tier.Lookup(fcmp_q17_pc) != nullptr);
                std::unique_ptr<AotGuestState> cst = std::make_unique<AotGuestState>();
                const float one = 1.0f;
                std::memcpy(cst->v[17], &one, 4);
                cst->x[0] = 42;
                cst->x[8] = 0x7FC000017FC00001ull;  // float NaN in low 32 bits
                cst->x[30] = 0xDEAD3018ull;
                cst->sp = 0x80000;
                CHECK(AotCompiler::Execute(safe_tier, *cst, mem, safe_tier.Lookup(fcmp_q17_pc)) == 0xDEAD3018ull);
                CHECK(cst->x[0] == 42);
                uint64_t d17_out = 0;
                std::memcpy(&d17_out, cst->v[17], 8);
                CHECK(d17_out == 0x7FC000017FC00001ull);

                // 3) 64-bit RMW and RHS [r15+off] folding on unpinned guest GPRs (x22..x26)
                const uint64_t rmw_pc = 0x10B80;
                const uint32_t rmw_code[] = {
                    0x910022D6u,  // add x22, x22, #8
                    0xD10012F7u,  // sub x23, x23, #4
                    0xB2400B18u,  // orr x24, x24, #7
                    0x8B190000u,  // add x0, x0, x25
                    0xCB1A0021u,  // sub x1, x1, x26
                    0xD65F03C0u,  // ret
                };
                std::memcpy(mem + rmw_pc, rmw_code, sizeof(rmw_code));
                for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(rmw_pc);
                safe_tier.WaitIdle();
                CHECK(safe_tier.Lookup(rmw_pc) != nullptr);
                std::unique_ptr<AotGuestState> rst = std::make_unique<AotGuestState>();
                rst->x[0] = 100;
                rst->x[1] = 200;
                rst->x[22] = 10;
                rst->x[23] = 20;
                rst->x[24] = 0x100;
                rst->x[25] = 33;
                rst->x[26] = 44;
                rst->x[30] = 0xDEAD3019ull;
                rst->sp = 0x80000;
                CHECK(AotCompiler::Execute(safe_tier, *rst, mem, safe_tier.Lookup(rmw_pc)) == 0xDEAD3019ull);
                CHECK(rst->x[22] == 18 && rst->x[23] == 16 && rst->x[24] == 0x107);
                CHECK(rst->x[0] == 133 && rst->x[1] == 156);
            }
            // Wave S3: dual fast AOT->AOT entry (acyclic leaf skips halt poll on direct BL, keeps halt poll on
            // standard entry), deferred SDIV/UDIV edge cases, and single-page/cross-page write-tracking fast path.
            {
                // 1) Acyclic small leaf callee + caller calling it via direct BL
                const uint64_t leaf_pc = 0x10BC0;
                const uint32_t leaf_code[] = {
                    0x8B010000u,  // add x0, x0, x1
                    0x91000C00u,  // add x0, x0, #3
                    0xD65F03C0u,  // ret
                };
                const uint64_t caller_pc = 0x10BE0;
                const uint32_t caller_code[] = {
                    0xA9BF7BFDu,  // stp x29, x30, [sp, #-16]!
                    0x97FFFFF7u,  // bl -36 (0x10BE4 - 0x24 = 0x10BC0)
                    0xA8C17BFDu,  // ldp x29, x30, [sp], #16
                    0xD65F03C0u,  // ret
                };
                std::memcpy(mem + leaf_pc, leaf_code, sizeof(leaf_code));
                std::memcpy(mem + caller_pc, caller_code, sizeof(caller_code));
                for (int k = 0; k < 4; ++k) {
                    (void)safe_tier.LookupOrProfile(leaf_pc);
                    (void)safe_tier.LookupOrProfile(caller_pc);
                }
                safe_tier.WaitIdle();
                CHECK(safe_tier.Lookup(leaf_pc) != nullptr && safe_tier.Lookup(caller_pc) != nullptr);
                // Direct standard entry of leaf still honors halt=1 -> AotExitPreempt
                {
                    std::unique_ptr<AotGuestState> hst = std::make_unique<AotGuestState>();
                    hst->x[0] = 10;
                    hst->x[1] = 20;
                    hst->halt = 1;
                    hst->x[30] = 0xDEAD3020ull;
                    hst->sp = 0x80000;
                    CHECK(!AotCompiler::Execute(safe_tier, *hst, mem, safe_tier.Lookup(leaf_pc)));
                    CHECK(hst->exit == AotExitPreempt && hst->pc == leaf_pc);
                }
                // Direct BL caller -> leaf executes via fast_entry_offset and produces exact result
                {
                    std::unique_ptr<AotGuestState> dst = std::make_unique<AotGuestState>();
                    dst->x[0] = 10;
                    dst->x[1] = 20;
                    dst->x[30] = 0xDEAD3021ull;
                    dst->sp = 0x80000;
                    dst->write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                    dst->wt_l2_offset = static_cast<uint32_t>(kWtL2);
                    dst->wt_l1_offset = static_cast<uint32_t>(kWtL1);
                    dst->wt_pages = kWtL2;
                    CHECK(AotCompiler::Execute(safe_tier, *dst, mem, safe_tier.Lookup(caller_pc)) == 0xDEAD3021ull);
                    CHECK(dst->exit == AotExitNone && dst->x[0] == 33);
                }

                // 2) Deferred SDIV/UDIV cold stubs (zero, INT64_MIN/-1, INT32_MIN/-1, normal)
                const uint64_t div_pc = 0x10C00;
                const uint32_t div_code[] = {
                    0x9AC10C02u,  // sdiv x2, x0, x1
                    0x1AC10C03u,  // sdiv w3, w0, w1
                    0x9AC10804u,  // udiv x4, x0, x1
                    0xD65F03C0u,  // ret
                };
                std::memcpy(mem + div_pc, div_code, sizeof(div_code));
                for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(div_pc);
                safe_tier.WaitIdle();
                const uint8_t* div_fn = safe_tier.Lookup(div_pc);
                CHECK(div_fn != nullptr);
                // x / 0 -> 0
                {
                    std::unique_ptr<AotGuestState> dst = std::make_unique<AotGuestState>();
                    dst->x[0] = 12345;
                    dst->x[1] = 0;
                    dst->x[30] = 0xDEAD3022ull;
                    dst->sp = 0x80000;
                    CHECK(AotCompiler::Execute(safe_tier, *dst, mem, div_fn) == 0xDEAD3022ull);
                    CHECK(dst->x[2] == 0 && dst->x[3] == 0 && dst->x[4] == 0);
                }
                // INT64_MIN / -1 -> INT64_MIN, INT32_MIN / -1 -> INT32_MIN
                {
                    std::unique_ptr<AotGuestState> dst = std::make_unique<AotGuestState>();
                    dst->x[0] = 0x8000000080000000ull;
                    dst->x[1] = ~0ull;
                    dst->x[30] = 0xDEAD3023ull;
                    dst->sp = 0x80000;
                    CHECK(AotCompiler::Execute(safe_tier, *dst, mem, div_fn) == 0xDEAD3023ull);
                    CHECK(dst->x[2] == 0x7FFFFFFF80000000ull);
                    CHECK(dst->x[3] == 0x80000000ull);
                    dst->x[0] = 0x8000000000000000ull;
                    dst->x[1] = ~0ull;
                    CHECK(AotCompiler::Execute(safe_tier, *dst, mem, div_fn) == 0xDEAD3023ull);
                    CHECK(dst->x[2] == 0x8000000000000000ull);
                }

                // 3) Cross-page 8B store write-tracking fast-path -> cross_cold marks both pages
                const uint64_t xwt_pc = 0x10C40;
                const uint32_t xwt_code[] = {
                    0xF9000001u,  // str x1, [x0] (disp=0, pow2_aligned_disp -> test x0.b, 7; jnz cross_cold)
                    0xD65F03C0u,  // ret
                };
                std::memcpy(mem + xwt_pc, xwt_code, sizeof(xwt_code));
                for (int k = 0; k < 4; ++k) (void)safe_tier.LookupOrProfile(xwt_pc);
                safe_tier.WaitIdle();
                CHECK(safe_tier.Lookup(xwt_pc) != nullptr);
                std::fill(wt_map.begin(), wt_map.end(), 0);
                std::unique_ptr<AotGuestState> xst = std::make_unique<AotGuestState>();
                const uint64_t xva = 0x52FFCu;  // crosses 0x52000 -> 0x53000 boundary!
                xst->x[0] = xva;
                xst->x[1] = 0x1122334455667788ull;
                xst->x[30] = 0xDEAD3024ull;
                xst->sp = 0x80000;
                xst->write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                xst->wt_l2_offset = static_cast<uint32_t>(kWtL2);
                xst->wt_l1_offset = static_cast<uint32_t>(kWtL1);
                xst->wt_pages = kWtL2;
                CHECK(AotCompiler::Execute(safe_tier, *xst, mem, safe_tier.Lookup(xwt_pc)) == 0xDEAD3024ull);
                CHECK(wt_map[0x52] == 1 && wt_map[0x53] == 1);

                // Wave S4 tests: HLE memmove (fwd/bwd/same-ptr) + chunked >256KiB memcpy,
                // HLE strnlen/strchr/strncmp, HLE libm FP64 (fmod), CFG XMM upper-zero + store_lane_fold,
                // and inter-block LL/SC (LDAXR -> CMP -> B.NE -> STLXR -> CBNZ).
                {
                    AotCompilerOptions s4_opts = safe_opts;
                    s4_opts.hle_mem = true;
                    s4_opts.fast_nan = true;

                    // 4a) HLE strnlen(x0, x1) -> x0
                    const uint64_t snl_pc = 0x10C80;
                    const uint32_t strnlen_code[] = {
                        0xAA0003E2u,  // mov x2, x0
                        0xB40000A1u,  // cbz x1, done (+20)
                        0x38401443u,  // ldrb w3, [x2], #1
                        0x340000A3u,  // cbz w3, nul (+20)
                        0xF1000421u,  // subs x1, x1, #1
                        0x54FFFFA1u,  // b.ne loop (-12)
                        0xCB000040u,  // done: sub x0, x2, x0
                        0xD65F03C0u,  // ret
                        0xCB000040u,  // nul: sub x0, x2, x0
                        0xD1000400u,  // sub x0, x0, #1
                        0xD65F03C0u,  // ret
                    };
                    std::memcpy(mem + snl_pc, strnlen_code, sizeof(strnlen_code));
                    {
                        Internal::SlotTable stbl;
                        Internal::FunctionIR ir = Internal::BuildFunction(snl_pc, 0, read_va, stbl, [](uint64_t) { return false; });
                        Internal::CompiledBlob b;
                        CHECK(Internal::CompileFunctionX64(std::move(ir), s4_opts, b).empty());
                        CHECK(b.hle_kind != 0);
                    }

                    // 4b) HLE strchr(x0, w1) -> x0
                    const uint64_t sch_pc = 0x10CC0;
                    const uint32_t strchr_code[] = {
                        0x12001C21u,  // and w1, w1, #0xff
                        0x38401402u,  // ldrb w2, [x0], #1
                        0x6B01005Fu,  // cmp w2, w1
                        0x54000080u,  // b.eq found (+16)
                        0x35FFFFA2u,  // cbnz w2, loop (-12)
                        0xD2800000u,  // mov x0, #0
                        0xD65F03C0u,  // ret
                        0xD1000400u,  // sub x0, x0, #1
                        0xD65F03C0u,  // ret
                    };
                    std::memcpy(mem + sch_pc, strchr_code, sizeof(strchr_code));
                    {
                        Internal::SlotTable stbl;
                        Internal::FunctionIR ir = Internal::BuildFunction(sch_pc, 0, read_va, stbl, [](uint64_t) { return false; });
                        Internal::CompiledBlob b;
                        CHECK(Internal::CompileFunctionX64(std::move(ir), s4_opts, b).empty());
                        CHECK(b.hle_kind != 0);
                    }

                    // 4c) HLE strncmp(x0, x1, x2) -> w0
                    const uint64_t snc_pc = 0x10D00;
                    const uint32_t strncmp_code[] = {
                        0xB4000102u,  // cbz x2, eq (+32)
                        0x38401403u,  // ldrb w3, [x0], #1
                        0x38401424u,  // ldrb w4, [x1], #1
                        0x4B040065u,  // sub w5, w3, w4
                        0x350000C5u,  // cbnz w5, diff (+24)
                        0x34000063u,  // cbz w3, eq (+12)
                        0xF1000442u,  // subs x2, x2, #1
                        0x54FFFF41u,  // b.ne loop (-24)
                        0xD2800000u,  // eq: mov x0, #0
                        0xD65F03C0u,  // ret
                        0x2A0503E0u,  // diff: mov w0, w5
                        0xD65F03C0u,  // ret
                    };
                    std::memcpy(mem + snc_pc, strncmp_code, sizeof(strncmp_code));
                    {
                        Internal::SlotTable stbl;
                        Internal::FunctionIR ir = Internal::BuildFunction(snc_pc, 0, read_va, stbl, [](uint64_t) { return false; });
                        Internal::CompiledBlob b;
                        CHECK(Internal::CompileFunctionX64(std::move(ir), s4_opts, b).empty());
                        CHECK(b.hle_kind != 0);
                    }

                    // 4d) Reject the FP64 version of the same approximate remainder.
                    const uint64_t fmod64_pc = 0x10D40;
                    const uint32_t fmod64_code[] = {
                        0x1E611802u,  // fdiv d2, d0, d1
                        0x1E65C042u,  // frintz d2, d2
                        0x1F418040u,  // fmsub d0, d2, d1, d0
                        0xD65F03C0u,  // ret
                    };
                    std::memcpy(mem + fmod64_pc, fmod64_code, sizeof(fmod64_code));
                    {
                        Internal::SlotTable stbl;
                        Internal::FunctionIR ir = Internal::BuildFunction(fmod64_pc, 0, read_va, stbl, [](uint64_t) { return false; });
                        Internal::CompiledBlob b;
                        CHECK(Internal::CompileFunctionX64(std::move(ir), s4_opts, b).empty());
                        CHECK(b.hle_kind == 0);  // Rounded division is not equivalent to fmod.
                    }

                    // 4e) HLE memmove(x0=dst, x1=src, x2=len) -> x0 (bulk 64B forward + backward)
                    const uint64_t mmv_pc = 0x10D80;
                    const uint32_t memmove_code[] = {
                        0xAA0003E3u,  // 0: mov x3, x0 (dst cursor)
                        0xAA0103E4u,  // 1: mov x4, x1 (src cursor)
                        0xCB010005u,  // 2: sub x5, x0, x1
                        0xEB0200BFu,  // 3: cmp x5, x2
                        0x54000183u,  // 4: b.lo bwd (+48 -> 16)
                        // forward bulk 64B (4 x 16B)
                        0xF101005Fu,  // 5: cmp x2, #64
                        0x540000E3u,  // 6: b.lo fwd_byte (+28 -> 13)
                        0xACC10480u,  // 7: ldp q0, q1, [x4], #32
                        0xACC10C82u,  // 8: ldp q2, q3, [x4], #32
                        0xAC810460u,  // 9: stp q0, q1, [x3], #32
                        0xAC810C62u,  // 10: stp q2, q3, [x3], #32
                        0xD1010042u,  // 11: sub x2, x2, #64
                        0x17FFFFF9u,  // 12: b -28 (-> 5)
                        0xB40000A2u,  // 13: fwd_byte: cbz x2, ret (+20 -> 18)
                        0x38401485u,  // 14: ldrb w5, [x4], #1
                        0x38001465u,  // 15: strb w5, [x3], #1
                        0xF1000442u,  // 16: subs x2, x2, #1
                        0x54FFFFA1u,  // 17: b.ne -12 (-> 14)
                        0xD65F03C0u,  // 18: ret
                        // backward (idx 19): dst += len, src += len
                        0x8B020063u,  // 19: add x3, x3, x2
                        0x8B020084u,  // 20: add x4, x4, x2
                        0xF101005Fu,  // 21: cmp x2, #64
                        0x54000123u,  // 22: b.lo bwd_byte (+36 -> 31)
                        0xD1010084u,  // 23: sub x4, x4, #64
                        0xD1010063u,  // 24: sub x3, x3, #64
                        0xAD400480u,  // 25: ldp q0, q1, [x4]
                        0xAD410C82u,  // 26: ldp q2, q3, [x4, #32]
                        0xAD000460u,  // 27: stp q0, q1, [x3]
                        0xAD010C62u,  // 28: stp q2, q3, [x3, #32]
                        0xD1010042u,  // 29: sub x2, x2, #64
                        0x17FFFFF7u,  // 30: b -36 (-> 21)
                        0xB40000A2u,  // 31: bwd_byte: cbz x2, ret2 (+20 -> 36)
                        0x385FFC85u,  // 32: ldrb w5, [x4, #-1]!
                        0x381FFC65u,  // 33: strb w5, [x3, #-1]!
                        0xF1000442u,  // 34: subs x2, x2, #1
                        0x54FFFFA1u,  // 35: b.ne -12 (-> 32)
                        0xD65F03C0u,  // 36: ret
                    };
                    // Fix branch deltas for idx 4 (-> 19: +15*4=+60 -> 0x540001E3) and idx 13 (-> 18: +5*4=+20 -> 0xB40000A2)
                    uint32_t mmv_patched[sizeof(memmove_code) / 4];
                    std::memcpy(mmv_patched, memmove_code, sizeof(memmove_code));
                    mmv_patched[4] = 0x540001E3u;   // b.lo +60 (-> 19)
                    mmv_patched[13] = 0xB40000A2u;  // cbz x2, +20 (-> 18)
                    std::memcpy(mem + mmv_pc, mmv_patched, sizeof(mmv_patched));
                    {
                        Internal::SlotTable stbl;
                        Internal::FunctionIR ir = Internal::BuildFunction(mmv_pc, 0, read_va, stbl, [](uint64_t) { return false; });
                        Internal::CompiledBlob b;
                        CHECK(Internal::CompileFunctionX64(std::move(ir), s4_opts, b).empty());
                        CHECK(b.hle_kind == 2);  // HleKind::Memmove
                    }

                    // 4f) Inter-block LL/SC (LDAXR -> CMP -> B.NE -> STLXR -> CBNZ)
                    const uint64_t cas_pc = 0x10E40;
                    const uint32_t cas_code[] = {
                        0x885FFC02u,  // 0: ldaxr w2, [x0]
                        0x6B01005Fu,  // 1: cmp w2, w1
                        0x540000A1u,  // 2: b.ne fail (+20 -> 7)
                        0x8804FC03u,  // 3: stlxr w4, w3, [x0]
                        0x35FFFF84u,  // 4: cbnz w4, loop (-16 -> 0)
                        0x52800020u,  // 5: mov w0, #1
                        0xD65F03C0u,  // 6: ret
                        0x52800000u,  // 7: fail: mov w0, #0
                        0xD65F03C0u,  // 8: ret
                    };
                    std::memcpy(mem + cas_pc, cas_code, sizeof(cas_code));

                    // 4g) CFG XMM upper-zero across loop + store_lane_fold (UMOV.S[2]/D[1] -> STR)
                    const uint64_t xzu_pc = 0x10E80;
                    const uint32_t xzu_code[] = {
                        0x1E204010u,  // 0: fmov s16, s0 (zeroes upper 96 of Q16)
                        0x1E204031u,  // 1: fmov s17, s1 (zeroes upper 96 of Q17)
                        0x1E312A10u,  // 2: loop: fadd s16, s16, s17
                        0x1E20C210u,  // 3: fabs s16, s16
                        0x1E214210u,  // 4: fneg s16, s16
                        0xF1000400u,  // 5: subs x0, x0, #1
                        0x54FFFF81u,  // 6: b.ne loop (-16 -> 2)
                        0x0E143C43u,  // 7: umov w3, v2.s[2]  (imm5=0b10100 -> lane 2 of 32b)
                        0xB9000023u,  // 8: str w3, [x1]
                        0x4E183C44u,  // 9: umov x4, v2.d[1]  (imm5=0b11000 -> lane 1 of 64b)
                        0xF9000424u,  // 10: str x4, [x1, #8]
                        0xD65F03C0u,  // 11: ret
                    };
                    std::memcpy(mem + xzu_pc, xzu_code, sizeof(xzu_code));

                    // Execute all Wave S4 functions through a real AotBackgroundTier runtime
                    BackgroundTierOptions s4_tier_opts = safe_tier_opts;
                    s4_tier_opts.cache_dir = dir / "s4_cache";
                    s4_tier_opts.cache_config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 36, s4_opts.ToAbiId(), s4_opts.ToIrOptionFlags());
                    AotCompiler s4_comp(s4_opts);
                    AotBackgroundTier s4_tier(s4_tier_opts, s4_comp.MakeCompileCallback(read_va, {}, 0, read_blk));
                    CHECK(AotCompiler::InstallTrampoline(s4_tier));
                    s4_tier.RegisterModule(kModBase, kModSize, safe_key);
                    for (uint64_t pc : {snl_pc, sch_pc, snc_pc, fmod64_pc, mmv_pc, cas_pc, xzu_pc}) {
                        for (int k = 0; k < 3; ++k) (void)s4_tier.LookupOrProfile(pc);
                    }
                    s4_tier.WaitIdle();
                    for (uint64_t pc : {snl_pc, sch_pc, snc_pc, fmod64_pc, mmv_pc, cas_pc, xzu_pc}) {
                        CHECK(s4_tier.Lookup(pc) != nullptr);
                    }

                    // Execute strnlen
                    {
                        const uint64_t p = 0x54000 + 4080;
                        std::memset(mem + p, 'K', 70);
                        mem[p + 70] = 0;
                        AotGuestState st{};
                        st.x[0] = p; st.x[1] = 100; st.x[30] = 0xDEAD4001ull; st.sp = 0x80000;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(snl_pc)) == 0xDEAD4001ull);
                        CHECK(st.x[0] == 70);
                        st.x[0] = p; st.x[1] = 25;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(snl_pc)) == 0xDEAD4001ull);
                        CHECK(st.x[0] == 25);
                        st.x[0] = p; st.x[1] = 0;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(snl_pc)) == 0xDEAD4001ull);
                        CHECK(st.x[0] == 0);
                    }
                    // Execute strchr (match, not found before NUL, c == 0)
                    {
                        const uint64_t p = 0x56000 + 4081;
                        std::memset(mem + p, 'A', 60);
                        mem[p + 45] = 'Q';
                        mem[p + 60] = 0;
                        mem[p + 61] = 'Z';
                        AotGuestState st{};
                        st.x[0] = p; st.x[1] = 'Q'; st.x[30] = 0xDEAD4002ull; st.sp = 0x80000;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(sch_pc)) == 0xDEAD4002ull);
                        CHECK(st.x[0] == p + 45);
                        st.x[0] = p; st.x[1] = 'Z';
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(sch_pc)) == 0xDEAD4002ull);
                        CHECK(st.x[0] == 0);
                        st.x[0] = p; st.x[1] = 0;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(sch_pc)) == 0xDEAD4002ull);
                        CHECK(st.x[0] == p + 60);
                    }
                    // Execute strncmp (equal within n, diff after n, stop at NUL across page boundary)
                    {
                        const uint64_t pa = 0x58000 + 4080, pb = 0x5A000 + 4075;
                        std::memset(mem + pa, 'm', 80); mem[pa + 80] = 0; mem[pa + 81] = 0x10;
                        std::memset(mem + pb, 'm', 80); mem[pb + 80] = 0; mem[pb + 81] = 0x90;
                        AotGuestState st{};
                        st.x[0] = pa; st.x[1] = pb; st.x[2] = 100; st.x[30] = 0xDEAD4003ull; st.sp = 0x80000;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(snc_pc)) == 0xDEAD4003ull);
                        CHECK(st.x[0] == 0);
                        mem[pa + 55] = 0x80; mem[pb + 55] = 0x7F;
                        st.x[0] = pa; st.x[1] = pb; st.x[2] = 55;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(snc_pc)) == 0xDEAD4003ull);
                        CHECK(st.x[0] == 0);
                        st.x[0] = pa; st.x[1] = pb; st.x[2] = 56;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(snc_pc)) == 0xDEAD4003ull);
                        CHECK(st.x[0] == 1);
                    }
                    // Execute the original guest remainder sequence.
                    {
                        AotGuestState st{};
                        const double a = 10.75, b = 3.0;
                        std::memcpy(&st.v[0][0], &a, 8); st.v[0][1] = 0xAAAAAAAAAAAAAAAAull;
                        std::memcpy(&st.v[1][0], &b, 8); st.v[1][1] = 0;
                        st.x[30] = 0xDEAD4004ull; st.sp = 0x80000;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(fmod64_pc)) == 0xDEAD4004ull);
                        double res = 0.0;
                        std::memcpy(&res, &st.v[0][0], 8);
                        CHECK(std::abs(res - 1.75) < 1e-12 && st.v[0][1] == 0);
                        st.v[0][0] = std::bit_cast<uint64_t>(0x1p56);
                        st.v[1][0] = std::bit_cast<uint64_t>(3.0);
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(fmod64_pc)) == 0xDEAD4004ull);
                        CHECK(st.v[0][0] == std::bit_cast<uint64_t>(4.0));
                    }
                    // Execute HLE memmove: forward overlap, backward overlap, same ptr, and chunked >256KiB!
                    {
                        std::vector<uint8_t> big_mem(1024 * 1024, 0);
                        std::vector<uint8_t> big_wt(256 + 64, 0);
                        const uint8_t* mmv_fn = s4_tier.Lookup(mmv_pc);
                        for (uint64_t len : {0ull, 1ull, 3ull, 7ull, 8ull, 15ull, 16ull, 31ull, 32ull, 33ull,
                                             63ull, 64ull, 65ull, 100ull, 127ull, 128ull, 129ull, 140ull, 257ull, 4105ull}) {
                            // Backward overlap (dst = src + 7)
                            const uint64_t base_p = (len & 1) ? 0x10FEE : 0x10000;
                            for (size_t i = 0; i < len + 32; ++i) big_mem[base_p + i] = static_cast<uint8_t>((i * 37 + 13) & 0xFF);
                            std::vector<uint8_t> exp(big_mem.begin() + base_p, big_mem.begin() + base_p + len + 32);
                            if (len > 0) std::memmove(exp.data() + 7, exp.data(), static_cast<size_t>(len));
                            AotGuestState st{};
                            st.x[0] = base_p + 7; st.x[1] = base_p; st.x[2] = len; st.x[30] = 0xDEAD4005ull; st.sp = 0xF0000;
                            st.write_track_map = reinterpret_cast<uint64_t>(big_wt.data());
                            st.wt_pages = 256;
                            CHECK(AotCompiler::Execute(s4_tier, st, big_mem.data(), mmv_fn) == 0xDEAD4005ull);
                            CHECK(st.x[0] == base_p + 7);
                            CHECK(std::memcmp(big_mem.data() + base_p, exp.data(), exp.size()) == 0);

                            // Forward overlap (dst = src - 7)
                            for (size_t i = 0; i < len + 32; ++i) big_mem[base_p + i] = static_cast<uint8_t>((i * 53 + 7) & 0xFF);
                            exp.assign(big_mem.begin() + base_p, big_mem.begin() + base_p + len + 32);
                            if (len > 0) std::memmove(exp.data(), exp.data() + 7, static_cast<size_t>(len));
                            st.x[0] = base_p; st.x[1] = base_p + 7; st.x[2] = len;
                            CHECK(AotCompiler::Execute(s4_tier, st, big_mem.data(), mmv_fn) == 0xDEAD4005ull);
                            CHECK(st.x[0] == base_p);
                            CHECK(std::memcmp(big_mem.data() + base_p, exp.data(), exp.size()) == 0);
                        }
                        // A clipped map must still record its last valid page. An absent
                        // map must not be dereferenced, even when wt_pages is unset.
                        for (bool track : {true, false}) {
                            AotGuestState copy{};
                            copy.x[0] = 0x10FF0;
                            copy.x[1] = 0x10FF7;
                            copy.x[2] = 64;
                            copy.x[30] = 0xDEAD4005ull;
                            if (track) {
                                std::fill(big_wt.begin(), big_wt.end(), uint8_t{0});
                                copy.write_track_map = reinterpret_cast<uint64_t>(big_wt.data());
                                copy.wt_pages = 0x11;
                            }
                            CHECK(AotCompiler::Execute(s4_tier, copy, big_mem.data(), mmv_fn) == 0xDEAD4005ull);
                            if (track) CHECK(big_wt[0x10] == 1 && big_wt[0x11] == 0);
                        }
                        // Chunked > 256 KiB disjoint copy (300 KiB + 77B)
                        const uint64_t big_len = 300 * 1024 + 77;
                        const uint64_t bsrc = 0x20000, bdst = 0x80000;
                        for (uint64_t i = 0; i < big_len; ++i) big_mem[bsrc + i] = static_cast<uint8_t>((i * 17 + 5) & 0xFF);
                        std::memset(big_mem.data() + bdst, 0xCC, static_cast<size_t>(big_len));
                        AotGuestState st{};
                        st.x[0] = bdst; st.x[1] = bsrc; st.x[2] = big_len; st.x[30] = 0xDEAD4006ull; st.sp = 0xF0000;
                        st.write_track_map = reinterpret_cast<uint64_t>(big_wt.data());
                        st.wt_pages = 256;
                        CHECK(AotCompiler::Execute(s4_tier, st, big_mem.data(), mmv_fn) == 0xDEAD4006ull);
                        CHECK(st.x[0] == bdst);
                        CHECK(std::memcmp(big_mem.data() + bdst, big_mem.data() + bsrc, static_cast<size_t>(big_len)) == 0);
                    }
                    // Execute inter-block LL/SC CAS
                    {
                        const uint64_t cell = 0x5C000;
                        uint32_t init_v = 42;
                        std::memcpy(mem + cell, &init_v, 4);
                        AotGuestState st{};
                        st.x[0] = cell; st.x[1] = 42; st.x[3] = 99; st.x[30] = 0xDEAD4007ull; st.sp = 0x80000;
                        st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                        st.wt_l2_offset = static_cast<uint32_t>(kWtL2);
                        st.wt_l1_offset = static_cast<uint32_t>(kWtL1);
                        st.wt_pages = kWtL2;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(cas_pc)) == 0xDEAD4007ull);
                        uint32_t got_v = 0;
                        std::memcpy(&got_v, mem + cell, 4);
                        CHECK(st.x[0] == 1 && got_v == 99);
                        // Mismatch case -> returns 0 and leaves cell unchanged
                        st.x[0] = cell; st.x[1] = 42; st.x[3] = 123;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(cas_pc)) == 0xDEAD4007ull);
                        std::memcpy(&got_v, mem + cell, 4);
                        CHECK(st.x[0] == 0 && got_v == 99);
                    }
                    // Execute CFG XMM upper-zero + store_lane_fold
                    {
                        const uint64_t dst_p = 0x5D000;
                        std::memset(mem + dst_p, 0, 32);
                        AotGuestState st{};
                        const float s0 = 2.0f, s1 = 1.5f;
                        std::memcpy(&st.v[0][0], &s0, 4); st.v[0][1] = 0xDEADBEEFDEADBEEFull;
                        std::memcpy(&st.v[1][0], &s1, 4); st.v[1][1] = 0xCAFEBABECAFEBABEull;
                        st.v[2][0] = 0x1122334455667788ull;
                        st.v[2][1] = 0xAABBCCDDEEFF0011ull;  // s[2] = 0xEEFF0011, d[1] = 0xAABBCCDDEEFF0011
                        st.v[16][0] = 0xFFFFFFFFFFFFFFFFull;
                        st.v[16][1] = 0xFFFFFFFFFFFFFFFFull;
                        st.x[0] = 4; st.x[1] = dst_p; st.x[30] = 0xDEAD4008ull; st.sp = 0x80000;
                        st.write_track_map = reinterpret_cast<uint64_t>(wt_map.data());
                        st.wt_l2_offset = static_cast<uint32_t>(kWtL2);
                        st.wt_l1_offset = static_cast<uint32_t>(kWtL1);
                        st.wt_pages = kWtL2;
                        CHECK(AotCompiler::Execute(s4_tier, st, mem, s4_tier.Lookup(xzu_pc)) == 0xDEAD4008ull);
                        // Iter 1: -(abs(2.0+1.5)) = -3.5; Iter 2: -(abs(-3.5+1.5)) = -2.0; Iter 3: -0.5; Iter 4: -1.0
                        float got_s16 = 0.0f;
                        std::memcpy(&got_s16, &st.v[16][0], 4);
                        CHECK(std::abs(got_s16 - (-1.0f)) < 1e-6f);
                        CHECK((st.v[16][0] >> 32) == 0 && st.v[16][1] == 0);
                        uint32_t got_w = 0; uint64_t got_q = 0;
                        std::memcpy(&got_w, mem + dst_p, 4);
                        std::memcpy(&got_q, mem + dst_p + 8, 8);
                        CHECK(got_w == 0xEEFF0011u && got_q == 0xAABBCCDDEEFF0011ull);
                    }
                    s4_tier.Shutdown();
                }
            }
            safe_tier.Shutdown();
        }

        s27_tier.Shutdown();
        std::printf("PASS TestSeries27Features (jtab, fast-svc, rbit, rev16, cross-page-wt, blr, xmm-gpr-narrow-stores, cntpct, ucvtf-spill, stp-triple-store, mem64-xmm-alias, hle-memset)\n");
    }
}

AOT_TEST_NOINLINE void TestLoopScopedPinning(const std::filesystem::path& dir) {
    constexpr uint64_t kBase = 0x83000000ull;
    std::vector<uint8_t> mem(0x10000, 0);

    // 1. Multi-loop function: entry uses globals (X0..X3, X19); Loop A hammers X10..X15;
    //    sibling Loop B (entered directly from Loop A exit) hammers X20..X25 and has early-exit branch.
    constexpr uint64_t kMultiOff = 0x1000;
    const uint32_t multi_code[] = {
        0x8B00014Au,  // +0x00: add x10, x10, x0
        0x8B010294u,  // +0x04: add x20, x20, x1
        0x8B0202B5u,  // +0x08: add x21, x21, x2
        0x8B0302D6u,  // +0x0C: add x22, x22, x3
        0x8B1302F7u,  // +0x10: add x23, x23, x19
        // Loop A (+0x14): borrows globals for X10..X15
        0x8B0B014Au,  // +0x14: add x10, x10, x11
        0x8B0C016Bu,  // +0x18: add x11, x11, x12
        0x8B0D018Cu,  // +0x1C: add x12, x12, x13
        0x8B0E01ADu,  // +0x20: add x13, x13, x14
        0xCA0A01CEu,  // +0x24: eor x14, x14, x10
        0xF10005EFu,  // +0x28: subs x15, x15, #1
        0x54FFFF41u,  // +0x2C: b.ne +0x14 (-6 insts)
        // Loop B (+0x30): sibling loop hammering X20..X25 + early return on x26 == 0
        0x8B150294u,  // +0x30: add x20, x20, x21
        0x8B1602B5u,  // +0x34: add x21, x21, x22
        0x8B1702D6u,  // +0x38: add x22, x22, x23
        0x8B1802F7u,  // +0x3C: add x23, x23, x24
        0xCA140318u,  // +0x40: eor x24, x24, x20
        0xB400007Au,  // +0x44: cbz x26, +0x50 (+3 insts)
        0xF1000739u,  // +0x48: subs x25, x25, #1
        0x54FFFF21u,  // +0x4C: b.ne +0x30 (-7 insts)
        0x8B0A0000u,  // +0x50: add x0, x0, x10
        0x8B140000u,  // +0x54: add x0, x0, x20
        0xD65F03C0u,  // +0x58: ret
    };
    for (size_t k = 0; k < std::size(multi_code); ++k) {
        WriteU32(mem, static_cast<size_t>(kMultiOff + 4 * k), multi_code[k]);
    }

    // 2. FP/SIMD loop borrowing global Q0..Q8 for Q20..Q23.
    constexpr uint64_t kFpOff = 0x2000;
    const uint32_t fp_code[] = {
        0x1E212800u,  // +0x00: fadd s0, s0, s1
        // Loop (+0x04):
        0x1E352A94u,  // +0x04: fadd s20, s20, s21
        0x1E362AB5u,  // +0x08: fadd s21, s21, s22
        0x1E372AD6u,  // +0x0C: fadd s22, s22, s23
        0xF100054Au,  // +0x10: subs x10, x10, #1
        0x54FFFF81u,  // +0x14: b.ne +0x04 (-4 insts)
        0x1E342800u,  // +0x18: fadd s0, s0, s20
        0xD65F03C0u,  // +0x1C: ret
    };
    for (size_t k = 0; k < std::size(fp_code); ++k) {
        WriteU32(mem, static_cast<size_t>(kFpOff + 4 * k), fp_code[k]);
    }

    // 3. Sparse-call loop (5 blocks, 1 conditional BL call to helper at 0x3200).
    constexpr uint64_t kHelperOff = 0x3200;
    WriteU32(mem, static_cast<size_t>(kHelperOff + 0), 0x91001C00u);  // add x0, x0, #7
    WriteU32(mem, static_cast<size_t>(kHelperOff + 4), 0xD65F03C0u);  // ret

    constexpr uint64_t kSparseOff = 0x3000;
    // Helper is at +0x200 from kSparseOff. At +0x2C, pc = kSparseOff + 0x2C, delta = 0x200 - 0x2C = 0x1D4 -> imm26 = 0x75
    const uint32_t sparse_code[] = {
        0xF81F0FFEu,  // +0x00: str x30, [sp, #-16]!
        // Loop header (+0x04):
        0x8B190318u,  // +0x04: add x24, x24, x25
        0x8B1A0339u,  // +0x08: add x25, x25, x26
        0x8B1B035Au,  // +0x0C: add x26, x26, x27
        0xF240031Fu,  // +0x10: tst x24, #1
        0x54000060u,  // +0x14: b.eq +0x20 (+3 insts)
        0x91000F18u,  // +0x18: add x24, x24, #3
        0x14000002u,  // +0x1C: b +0x24 (+2 insts)
        0x91001739u,  // +0x20: add x25, x25, #5
        0xB500005Bu,  // +0x24: cbnz x27, +0x2C (+2 insts -> call branch)
        0x14000003u,  // +0x28: b +0x34 (+3 insts -> skip call)
        0x94000075u,  // +0x2C: bl +0x1D4 (kHelperOff)
        0x8B000318u,  // +0x30: add x24, x24, x0
        0xF100054Au,  // +0x34: subs x10, x10, #1
        0x54FFFE61u,  // +0x38: b.ne +0x04 (-13 insts = 0x7FFF3 << 5 = 0xFFFE60 | 1)
        0xF84107FEu,  // +0x3C: ldr x30, [sp], #16
        0xD65F03C0u,  // +0x40: ret
    };
    for (size_t k = 0; k < std::size(sparse_code); ++k) {
        WriteU32(mem, static_cast<size_t>(kSparseOff + 4 * k), sparse_code[k]);
    }

    // 4. Jump back-edge into poll_only loop header (sink_jump_nzcv)
    constexpr uint64_t kJumpPollOff = 0x4000;
    const uint32_t jump_poll_code[] = {
        // Header (+0x00): writes NZCV before reading -> poll_only[header] == true
        0xF1000400u,  // +0x00: subs x0, x0, #1
        0x540000A0u,  // +0x04: b.eq +0x18 (+5 insts -> ret)
        0xF1000C21u,  // +0x08: subs x1, x1, #3  (sets NZCV right before unconditional Jump back to header!)
        0x91000442u,  // +0x0C: add x2, x2, #1   (wait: put subs right before B so tail is RFLAGS-clean)
        0xF1000463u,  // +0x10: subs x3, x3, #1  (last flag-setting op before B +0x00)
        0x17FFFFFBu,  // +0x14: b +0x00 (-5 insts = 0x3FFFFFB -> 0x17FFFFFB)
        0xD65F03C0u,  // +0x18: ret
    };
    for (size_t k = 0; k < std::size(jump_poll_code); ++k) {
        WriteU32(mem, static_cast<size_t>(kJumpPollOff + 4 * k), jump_poll_code[k]);
    }

    auto read = [&](uint64_t pc) -> std::optional<uint32_t> {
        if (pc < kBase || pc - kBase > mem.size() - 4) return std::nullopt;
        uint32_t w = 0;
        std::memcpy(&w, mem.data() + (pc - kBase), 4);
        return w;
    };

    AotCompilerOptions opts = AotCompilerOptions::Strict();
    opts.preempt_check = true;
    opts.fastmem_traps = true;
    opts.call_liveness = true;
    opts.resume_entries = true;
    opts.pin_x8 = true;
    BackgroundTierOptions tcfg;
    tcfg.cache_dir = dir / "loop_pin";
    tcfg.hot_threshold = 4;
    tcfg.worker_threads = 1;
    tcfg.cache_config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 37, opts.ToAbiId(), opts.ToIrOptionFlags());
    AotCompiler compiler(opts);
    AotBackgroundTier tier(tcfg, compiler.MakeCompileCallback(read, {}));
    CHECK(AotCompiler::InstallTrampoline(tier));
    tier.RegisterModule(kBase, mem.size(), MakeKey(0x97), IndexCallTargets(mem.data(), mem.size()));
    for (unsigned i = 0; i < tcfg.hot_threshold; ++i) {
        for (uint64_t off : {kMultiOff, kFpOff, kHelperOff, kSparseOff, kJumpPollOff}) {
            tier.LookupOrProfile(kBase + off);
        }
    }
    tier.WaitIdle();
    CHECK(tier.Lookup(kBase + kMultiOff) != nullptr);
    CHECK(tier.Lookup(kBase + kFpOff) != nullptr);
    CHECK(tier.Lookup(kBase + kSparseOff) != nullptr);
    CHECK(tier.Lookup(kBase + kJumpPollOff) != nullptr);

    // Reference simulator for multi_loop_fn
    const auto sim_multi = [](AotGuestState& s) {
        s.x[10] += s.x[0];
        s.x[20] += s.x[1];
        s.x[21] += s.x[2];
        s.x[22] += s.x[3];
        s.x[23] += s.x[19];
        do {
            s.x[10] += s.x[11];
            s.x[11] += s.x[12];
            s.x[12] += s.x[13];
            s.x[13] += s.x[14];
            s.x[14] ^= s.x[10];
            --s.x[15];
        } while (s.x[15] != 0);
        do {
            s.x[20] += s.x[21];
            s.x[21] += s.x[22];
            s.x[22] += s.x[23];
            s.x[23] += s.x[24];
            s.x[24] ^= s.x[20];
            if (s.x[26] == 0) break;
            --s.x[25];
        } while (s.x[25] != 0);
        s.x[0] += s.x[10];
        s.x[0] += s.x[20];
    };

    // 1a. Normal multi-loop execution (both loops run 12 iterations + sibling A->B transition)
    {
        AotGuestState st{};
        for (int r = 0; r < 30; ++r) st.x[r] = 0x1000ull + static_cast<uint64_t>(r) * 17;
        st.x[15] = 12;
        st.x[25] = 12;
        st.x[26] = 1;
        st.x[30] = 0xDEAD5001ull;
        st.sp = 0x8000;
        AotGuestState exp = st;
        sim_multi(exp);
        CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(kBase + kMultiOff)) == 0xDEAD5001ull);
        for (int r = 0; r <= 30; ++r) CHECK(st.x[r] == exp.x[r]);
        CHECK(st.sp == exp.sp);
    }
    // 1b. Early exit from inside Loop B (x26 == 0)
    {
        AotGuestState st{};
        for (int r = 0; r < 30; ++r) st.x[r] = 0x2000ull + static_cast<uint64_t>(r) * 31;
        st.x[15] = 5;
        st.x[25] = 9;
        st.x[26] = 0;
        st.x[30] = 0xDEAD5002ull;
        st.sp = 0x8000;
        AotGuestState exp = st;
        sim_multi(exp);
        CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(kBase + kMultiOff)) == 0xDEAD5002ull);
        for (int r = 0; r <= 30; ++r) CHECK(st.x[r] == exp.x[r]);
        CHECK(st.sp == exp.sp);
    }
    // 1c. Resume directly into Loop B header (kBase + kMultiOff + 0x30) via per-region resume prologue!
    {
        for (unsigned i = 0; i < tcfg.hot_threshold; ++i) {
            tier.LookupOrProfile(kBase + kMultiOff + 0x30);
        }
        tier.WaitIdle();
        const uint8_t* res_b = tier.Lookup(kBase + kMultiOff + 0x30);
        CHECK(res_b != nullptr);
        AotGuestState st{};
        for (int r = 0; r < 30; ++r) st.x[r] = 0x3000ull + static_cast<uint64_t>(r) * 13;
        st.x[25] = 7;
        st.x[26] = 1;
        st.x[30] = 0xDEAD5003ull;
        st.sp = 0x8000;
        // Halt at resume entry must exit cleanly without corrupting borrowed globals
        st.halt = 1;
        CHECK(!AotCompiler::Execute(tier, st, mem.data(), res_b));
        CHECK(st.exit == AotExitPreempt && st.pc == kBase + kMultiOff + 0x30);
        for (int r = 0; r < 30; ++r) {
            const uint64_t expect_r = (r == 25) ? 7ull : (r == 26) ? 1ull : (0x3000ull + static_cast<uint64_t>(r) * 13);
            CHECK(st.x[r] == expect_r);
        }
        st.halt = 0;
        AotGuestState exp = st;
        do {
            exp.x[20] += exp.x[21];
            exp.x[21] += exp.x[22];
            exp.x[22] += exp.x[23];
            exp.x[23] += exp.x[24];
            exp.x[24] ^= exp.x[20];
            --exp.x[25];
        } while (exp.x[25] != 0);
        exp.x[0] += exp.x[10];
        exp.x[0] += exp.x[20];
        CHECK(AotCompiler::Execute(tier, st, mem.data(), res_b) == 0xDEAD5003ull);
        for (int r = 0; r <= 30; ++r) CHECK(st.x[r] == exp.x[r]);
        CHECK(st.sp == exp.sp);
    }

    // 2. FP/SIMD loop borrowing global Q0..Q8 for Q20..Q23
    {
        AotGuestState st{};
        const float init_s0 = 1.5f, init_s1 = 2.25f;
        const float init_s20 = 1.0f, init_s21 = 0.5f, init_s22 = 0.25f, init_s23 = 0.125f;
        std::memcpy(&st.v[0][0], &init_s0, 4);
        std::memcpy(&st.v[1][0], &init_s1, 4);
        std::memcpy(&st.v[20][0], &init_s20, 4);
        std::memcpy(&st.v[21][0], &init_s21, 4);
        std::memcpy(&st.v[22][0], &init_s22, 4);
        std::memcpy(&st.v[23][0], &init_s23, 4);
        st.v[8][0] = 0x1122334455667788ull;
        st.v[8][1] = 0x99AABBCCDDEEFF00ull;
        st.x[10] = 8;
        st.x[30] = 0xDEAD5004ull;
        st.sp = 0x8000;
        CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(kBase + kFpOff)) == 0xDEAD5004ull);
        float s0 = init_s0 + init_s1;
        float s20 = init_s20, s21 = init_s21, s22 = init_s22, s23 = init_s23;
        for (int k = 0; k < 8; ++k) {
            s20 += s21;
            s21 += s22;
            s22 += s23;
        }
        s0 += s20;
        float got_s0 = 0.0f, got_s20 = 0.0f;
        std::memcpy(&got_s0, &st.v[0][0], 4);
        std::memcpy(&got_s20, &st.v[20][0], 4);
        CHECK(std::abs(got_s0 - s0) < 1e-5f && std::abs(got_s20 - s20) < 1e-5f);
        CHECK(st.v[8][0] == 0x1122334455667788ull && st.v[8][1] == 0x99AABBCCDDEEFF00ull);
    }

    // 3. Sparse-call loop (both with call taken x27 != 0 and call skipped x27 == 0)
    for (uint64_t x27_val : {0ull, 3ull}) {
        uint8_t wt[64]{};
        AotGuestState st{};
        st.x[0] = 10;
        st.x[10] = 6;
        st.x[24] = 1;
        st.x[25] = 2;
        st.x[26] = 4;
        st.x[27] = x27_val;
        st.x[30] = 0xDEAD5005ull;
        st.sp = 0x8000;
        st.write_track_map = reinterpret_cast<uint64_t>(wt);
        st.wt_pages = 16;
        AotGuestState exp = st;
        do {
            exp.x[24] += exp.x[25];
            exp.x[25] += exp.x[26];
            exp.x[26] += exp.x[27];
            if (exp.x[24] & 1) exp.x[24] += 3;
            else exp.x[25] += 5;
            if (exp.x[27] != 0) {
                exp.x[0] += 7;
                exp.x[24] += exp.x[0];
            }
            --exp.x[10];
        } while (exp.x[10] != 0);
        CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(kBase + kSparseOff)) == 0xDEAD5005ull);
        CHECK(st.x[0] == exp.x[0] && st.x[10] == 0 && st.x[24] == exp.x[24] &&
              st.x[25] == exp.x[25] && st.x[26] == exp.x[26] && st.x[27] == exp.x[27] &&
              st.x[30] == 0xDEAD5005ull && st.sp == 0x8000);
    }

    // 4. Jump back-edge into poll_only loop header (sink_jump_nzcv)
    {
        AotGuestState st{};
        st.x[0] = 6;
        st.x[1] = 20;
        st.x[2] = 0;
        st.x[3] = 5;
        st.x[30] = 0xDEAD5006ull;
        st.sp = 0x8000;
        CHECK(AotCompiler::Execute(tier, st, mem.data(), tier.Lookup(kBase + kJumpPollOff)) == 0xDEAD5006ull);
        CHECK(st.x[0] == 0 && st.x[1] == 5 && st.x[2] == 5 && st.x[3] == 0);
    }

    tier.Shutdown();
    std::printf("PASS TestLoopScopedPinning (multi-loop, sibling-edge, early-return, per-region-resume, fp-q-borrow, sparse-call-loop, sink-jump-nzcv)\n");
}

}  // namespace

template <typename Float>
static void TestMathRecognition() {
    using IrInterp::MathMatch;
    const auto identify = [](auto eval) {
        IrInterp::State st;
        return IrInterp::Detail::IdentifyMath<Float>(st, [&](Float x, Float y, Float& out) {
            st.coverage.assign(1, 3);
            out = eval(x, y);
            return true;
        });
    };
    constexpr bool single = sizeof(Float) == sizeof(float);
    CHECK(identify([](Float x, Float) { return std::cos(x); }) == (single ? MathMatch::Cosf : MathMatch::Cos));
    CHECK(identify([](Float x, Float) {
        return x == 1 ? std::nextafter(std::sin(x), Float(1)) : std::sin(x);
    }) == (single ? MathMatch::Sinf : MathMatch::Sin));
    CHECK(identify([](Float x, Float y) {
        return y < 0 ? Float(0) : std::sin(x);
    }) == MathMatch::None);
    CHECK(identify([](Float x, Float) {
        return x == Float(0x1p20) ? Float(0) : std::cos(x);
    }) == MathMatch::None);
    CHECK(identify([](Float x, Float y) {
        return x == 2 ? std::nextafter(std::pow(x, y), Float(0)) : std::pow(x, y);
    }) == MathMatch::None);
}

// Emulator code called from guest code runs with the host control bits, and gives back the guest
// MXCSR exactly: its own float exceptions do not reach the guest flags.
static void TestHostFloatMode() {
#if defined(_M_X64) || defined(__x86_64__)
    const uint32_t host = HostFloatMode::Current();
    volatile float denormal = 1e-39f;
    volatile float zero = 0.0f;
    // Guest FZ + DAZ with its inexact flag set
    constexpr uint32_t kGuestFz = 0x9FC0u | 0x20u;
    _mm_setcsr(kGuestFz);
    {
        const HostFloatMode mode(0x1F80u);
        CHECK((HostFloatMode::Current() & ~0x3Fu) == 0x1F80u);
        volatile float kept = denormal * 1.0f;
        CHECK(kept != 0.0f);  // no flush to zero in host code
        volatile float inf = 1.0f / zero;
        (void)inf;
    }
    CHECK(HostFloatMode::Current() == kGuestFz);  // divide-by-zero flag dropped, FZ back
    // Same control bits: nothing to switch, but a host flag still must not leak
    _mm_setcsr(0x1F80u | 0x01u);
    {
        const HostFloatMode mode(0x1F80u);
        volatile float inf = 1.0f / zero;
        (void)inf;
        CHECK((HostFloatMode::Current() & 0x04u) != 0);
    }
    CHECK(HostFloatMode::Current() == (0x1F80u | 0x01u));
    // No host value known (direct entry): only the flags are restored
    _mm_setcsr(kGuestFz);
    {
        const HostFloatMode mode(0);
        CHECK(HostFloatMode::Current() == kGuestFz);
    }
    CHECK(HostFloatMode::Current() == kGuestFz);
    _mm_setcsr(host);
    std::printf("PASS TestHostFloatMode\n");
#endif
}

static void TestHleGuards() {
    TestMathRecognition<float>();
    TestMathRecognition<double>();
    using IrInterp::Detail::NearUlp;
    CHECK(!NearUlp(-2.0, 2.0, 4));
    CHECK(!NearUlp(-0.0f, 0.0f, 2));
    CHECK(NearUlp(std::nextafter(-2.0, -3.0), -2.0, 1));
    CHECK(!NearUlp(std::nextafter(-2.0, -3.0), -2.0, 0));

    AotGuestState st{};
    uint8_t bytes[128] = {0x10, 'A', 1, 0};
    AotHleLz4Args args{0, 64, 4, 64};
    // A match with no trailing literal sequence is not safe to substitute.
    CHECK(AotHleLz4DecompressSafe(&st, bytes, &args) < 0);
    CHECK(bytes[64] == 0);
    args.src_size = 0;
    CHECK(AotHleLz4DecompressSafe(&st, bytes, &args) < 0);
    args.src_size = 2;
    CHECK(AotHleLz4DecompressSafe(&st, bytes, &args) == 1);
    CHECK(bytes[64] == 'A');
    st.mem_fallback = 1;
    st.mem_ctx = reinterpret_cast<uint64_t>(bytes);
    CHECK(AotHleLz4DecompressSafe(&st, bytes, &args) < 0);
}

namespace
{

struct ProgramReader
{
    uint64_t base;
    std::vector<uint32_t> words;
    std::optional<uint32_t> operator()(uint64_t pc) const
    {
        if (pc < base || (pc - base) / 4 >= words.size()) return std::nullopt;
        return words[(pc - base) / 4];
    }
};

bool NeverAFunctionStart(uint64_t)
{
    return false;
}

} // namespace

// The AOT tier translates for the guest CPU's features: an atomic leaves the function to the JIT,
// and a block with one keeps its registers live instead of ending the program.
static void TestGuestCpuFeatures()
{
    using AbiScan::Kind;
    constexpr uint32_t ldadd_w2_w3_x1 = 0xB8220023u;
    constexpr uint32_t pacia_x0_x1 = 0xDAC10020u;
    constexpr uint32_t ret = 0xD65F03C0u;
    const ProgramReader atomic{0x1000, {ldadd_w2_w3_x1, ret}};
    const ProgramReader pointer_authentication{0x2000, {pacia_x0_x1, ret}};

    Internal::SlotTable slots;
    const Internal::FunctionIR atomic_fn = Internal::BuildFunction(atomic.base, 0, atomic, slots, NeverAFunctionStart);
    CHECK(atomic_fn.error == "instruction that exits on a data abort");

    AbiScan::Block block;
    CHECK(Internal::SummarizeBlock(atomic.base, atomic, block));
    CHECK(block.kind == Kind::Return);
    CHECK((block.use.x & 0x6u) == 0x6u);

    const Internal::FunctionIR pac_fn = Internal::BuildFunction(
        pointer_authentication.base, 0, pointer_authentication, slots, NeverAFunctionStart);
    CHECK(pac_fn.error.empty());
    CHECK(Internal::SummarizeBlock(pointer_authentication.base, pointer_authentication, block));
    CHECK(block.kind == Kind::Return);

    GuestCpuFeatures armv8_0;
    armv8_0.arch_features = Dynarmic::A64::no_arch_features;
    CHECK(Internal::SummarizeBlock(atomic.base, atomic, block, armv8_0));
    CHECK(block.kind == Kind::Trap);

    AotCompilerOptions all_features;
    AotCompilerOptions no_features;
    no_features.guest = armv8_0;
    AotCompilerOptions narrow_address_space;
    narrow_address_space.guest.virtual_address_bits = 39;
    CHECK(all_features.ToIrOptionFlags() != no_features.ToIrOptionFlags());
    CHECK(all_features.ToIrOptionFlags() != narrow_address_space.ToIrOptionFlags());
    std::printf("PASS TestGuestCpuFeatures\n");
}

// Two integers copied in pairs share a vector register. A select kept in a vector must read the right half.
AOT_TEST_NOINLINE void TestSelectFromSharedRegister(const std::filesystem::path& dir) {
#if defined(_M_X64) || defined(__x86_64__)
    constexpr uint64_t base = 0x86000000, kReturn = 0x5678, kIn = 0x800, kOut = 0x840;
    // The second program swaps the two registers of the pair
    const uint32_t programs[2][12] = {{
        0xA9402408u,  // ldp x8, x9, [x0]
        0xA9002428u,  // stp x8, x9, [x1]
        0xD1000442u,  // sub x2, x2, #1
        0xB5FFFFA2u,  // cbnz x2, -12
        0x52800108u,  // mov w8, #8
        0xEB04007Fu,  // cmp x3, x4
        0x1A843069u,  // csel w9, w3, w4, lo
        0x7100213Fu,  // cmp w9, #8
        0x1A89C108u,  // csel w8, w8, w9, gt
        0xB9001028u,  // str w8, [x1, #16]
        0x52800048u,  // mov w8, #2: the select is read by the store alone
        0xD65F03C0u,  // ret
    }, {
        0xA9402009u,  // ldp x9, x8, [x0]
        0xA9002029u,  // stp x9, x8, [x1]
        0xD1000442u, 0xB5FFFFA2u, 0x52800108u, 0xEB04007Fu, 0x1A843069u, 0x7100213Fu, 0x1A89C108u, 0xB9001028u,
        0x52800048u, 0xD65F03C0u,
    }};
    std::vector<uint8_t> mem(0x1000);
    const auto read = [&](uint64_t pc) -> std::optional<uint32_t> {
        if (pc < base || pc - base > mem.size() - 4) return std::nullopt;
        uint32_t w;
        std::memcpy(&w, mem.data() + (pc - base), 4);
        return w;
    };
    std::error_code ec;
    for (uint32_t variant = 0; variant < 4; ++variant) {
        const bool swapped = (variant & 1) != 0;
        for (size_t i = 0; i < std::size(programs[swapped]); ++i) WriteU32(mem, i * 4, programs[swapped][i]);
        AotCompilerOptions options = AotCompilerOptions::Recomp();
        options.preempt_check = options.fastmem_traps = (variant & 2) != 0;
        BackgroundTierOptions settings;
        settings.worker_threads = 1;
        settings.cache_dir = dir / "shared_register";
        settings.hot_threshold = 1;
        settings.cache_config.ir_options = options.ToIrOptionFlags();
        std::filesystem::remove_all(settings.cache_dir, ec);
        AotBackgroundTier tier(settings, AotCompiler(options).MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(tier));
        tier.RegisterModule(base, mem.size(), MakeKey(static_cast<uint8_t>(0xA0 + variant)), {});
        tier.LookupOrProfile(base);
        tier.WaitIdle();
        const uint8_t* entry = tier.Lookup(base);
        CHECK(entry);
        for (const auto& [a, b] : {std::pair<uint64_t, uint64_t>{3, 5}, {5, 3}, {20, 30}, {8, 9}, {0x100000002ull, 0x100000001ull}}) {
            WriteU64(mem, kIn, 0x1111111122222222ull);
            WriteU64(mem, kIn + 8, 0x3333333344444444ull);
            AotGuestState st{};
            st.x[0] = kIn; st.x[1] = kOut; st.x[2] = 2; st.x[3] = a; st.x[4] = b;
            st.x[30] = kReturn; st.pc = base; st.sp = 0x700;
            CHECK(AotCompiler::Execute(tier, st, mem.data(), entry, 1000) == kReturn);
            const uint32_t low = static_cast<uint32_t>(a < b ? a : b), want = low < 8 ? low : 8;
            uint32_t got;
            std::memcpy(&got, mem.data() + kOut + 16, 4);
            CHECK(got == want && st.x[8] == 2 && st.x[9] == low);
            CHECK(std::memcmp(mem.data() + kIn, mem.data() + kOut, 16) == 0);
        }
        tier.Shutdown();
    }
    std::printf("PASS TestSelectFromSharedRegister\n");
#endif
}

int main() {
    TestGuestCpuFeatures();
    TestHleGuards();
    TestHostFloatMode();
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_aot_e2e_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    RunAllTests(dir);
    TestSeries27Features(dir);
    TestLoopScopedPinning(dir);
    TestSelectFromSharedRegister(dir);
    std::filesystem::remove_all(dir, ec);
    std::printf("ALL E2E AOT TESTS PASSED\n");
    return 0;
}
