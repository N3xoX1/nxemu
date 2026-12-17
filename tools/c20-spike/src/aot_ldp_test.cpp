// SPDX-License-Identifier: GPL-2.0-or-later
#include "harness.h"
#include "aot/aot_runtime.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>

using namespace NxCpu::Aot;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "Failed: %s\n", #expr); return 1; } } while (false)

int main() {
    // A one-node list. The upper half of the LDP feeds both X21 and X8.
    // X9:X8 can share a SIMD pin, but X21 must survive the BLR independently.
    constexpr uint32_t code[] = {
        0xf9000bf5, // str x21,[sp,#16]
        0xf9400414, // ldr x20,[x0,#8]
        0xeb00029f, // cmp x20,x0
        0x54000061, // b.ne init
        0xf9400bf5, // done: ldr x21,[sp,#16]
        0xd65f0020, // ret x1
        0xaa0003f3, // init: mov x19,x0
        0xa9405689, // loop: ldp x9,x21,[x20]
        0xaa1503e8, // mov x8,x21
        0xb4000069, // cbz x9,next
        0xf9000535, // str x21,[x9,#8]
        0xf9400688, // ldr x8,[x20,#8]
        0xb4000068, // next: cbz x8,clear
        0xf9400289, // ldr x9,[x20]
        0xf9000109, // str x9,[x8]
        0xa9007e9f, // clear: stp xzr,xzr,[x20]
        0xf85e0e88, // ldr x8,[x20,#-32]!
        0xaa1403e0, // mov x0,x20
        0xf9400908, // ldr x8,[x8,#16]
        0xd63f0100, // blr x8
        0xf9400e68, // ldr x8,[x19,#24]
        0xeb1302bf, // cmp x21,x19
        0xf9000288, // str x8,[x20]
        0xf9000e74, // str x20,[x19,#24]
        0xaa1503f4, // mov x20,x21
        0x54fffd60, // b.eq done
        0x17ffffed, // b loop
    };
    constexpr uint64_t base = 0x81000000;
    constexpr uint64_t target = 0x5000;
    C20::GuestMemory mem;
    CHECK(mem.Init() && mem.Commit(base, 0x1000) && mem.Commit(0x1000, 0x8000));
    std::memcpy(mem.base + base, code, sizeof(code));
    mem.Write32(target, 0xd4000001); // Stop Dynarmic at callee entry with SVC.
    mem.Write64(0x2008, 0x3020);
    mem.Write64(0x3020, 0x2000);
    mem.Write64(0x3028, 0x2000);
    mem.Write64(0x3000, 0x4000);
    mem.Write64(0x4010, target);
    mem.Snapshot();
    AotGuestState initial{};
    initial.pc = base;
    initial.sp = 0x8000;
    initial.x[0] = 0x2000;
    initial.x[1] = 0x6000;
    initial.x[21] = 0x1234;
    C20::DynarmicRunner jit(mem);
    AotGuestState ref = initial;
    CHECK(jit.Run(ref).empty());
    CHECK(ref.x[21] == 0x2000 && ref.x[30] == base + 0x50);
    const auto expected = mem.Capture();

    auto opts = AotCompilerOptions::Recomp();
    opts.inline_leaves = opts.group_leaves = opts.call_liveness = opts.preempt_check = true;
    opts.local_branch = opts.join_suffixes = opts.resume_entries = opts.run_until_exit = true;
    opts.fastmem_traps = true;
    BackgroundTierOptions settings;
    settings.worker_threads = settings.hot_threshold = 1;
    settings.cache_config.ir_options = opts.ToIrOptionFlags();
    settings.cache_dir = std::filesystem::temp_directory_path() /
        ("nxemu-ldp-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    auto read = [&](uint64_t pc) -> std::optional<uint32_t> {
        if (pc - base >= sizeof(code)) return std::nullopt;
        return mem.Read32(pc);
    };
    AotModuleKey key{};
    key.nso_hash = 0x1234;
    for (int boot = 0; boot < 2; ++boot) {
        mem.Restore();
        AotBackgroundTier tier(settings, AotCompiler(opts).MakeCompileCallback(read, {}));
        CHECK(AotCompiler::InstallTrampoline(tier));
        CHECK(tier.RegisterModule(base, 0x1000, key, {}) == boot);
        tier.LookupOrProfile(base);
        tier.WaitIdle();
        CHECK(tier.GetStats().compiled_ok == 1 - boot);
        const auto* entry = tier.Lookup(base);
        CHECK(entry);
        AotGuestState st = initial;
        CHECK(!AotCompiler::Execute(tier, st, mem.base, entry, 64));
        CHECK(st.exit == AotExitIndirect && st.pc == target);
        CHECK(st.x[21] == ref.x[21]);
        CHECK(std::memcmp(st.x, ref.x, sizeof(st.x)) == 0);
        CHECK(st.sp == ref.sp && st.nzcv == ref.nzcv && mem.Capture() == expected);

        st.pc = st.x[30];
        st.exit = AotExitNone;
        const auto* resume = tier.LookupOrProfile(st.pc, true);
        CHECK(resume);
        CHECK(AotCompiler::Execute(tier, st, mem.base, resume, 64) == initial.x[1]);
        CHECK(st.x[21] == initial.x[21] && st.x[20] == 0x2000);
        if (!boot) tier.FlushToDisk();
    }
    std::filesystem::remove_all(settings.cache_dir);
}
