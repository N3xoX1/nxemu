// C2.0 spike driver: runs hot TOTK guest functions offline on Dynarmic (tier 0) and on the two
// function-level backends, checks that all of them end in the same guest state and memory, and
// measures speed, compile time and code size.
//
// Usage: c20-spike <dump dir> [--iters N] [--only name] [--ir] [--csv file]
// The dump dir holds main.bin, sdk.bin (decompressed NSO images of TOTK 1.4.x, made by
// scripts/extract_nso.py) and functions.txt (scripts/function_table.py). Game code never goes
// into the repository.
#include <algorithm>
#include <fstream>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <set>
#include <functional>
#include <map>
#include <random>

#ifdef C20_PRODUCTION_COMPILER
#include "aot/aot_compiler.h"
#endif
#include "backends.h"
#include "harness.h"
#include "massive_fuzz.h"
#include "xbyak/xbyak.h"
#include "aot/aot_fp_helpers.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/interface/exclusive_monitor.h"

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#endif

namespace C20 {
namespace {

constexpr u64 kHeap = 0x10000000;
constexpr u64 kHeapSize = 64ull << 20;
constexpr u64 kStackLow = 0x1F000000;
constexpr u64 kStackTop = 0x20000000;
constexpr u64 kTls = 0x1E000000;
constexpr u64 kDriver = 0x7F000000;
constexpr u64 kMainBase = 0x80006000;
constexpr u64 kSdkBase = 0x84152000;

struct TestCase {
    std::string name;
    std::string kind;
    u64 entry = 0;
    std::vector<u64> args;     // x0.. (driver copies them from x20..)
    std::vector<double> fargs; // d0.. (from d8..)
    std::vector<u32> prologue; // A64 instructions run before each call
    u64 iterations = 100000;
    std::vector<u64> extra_functions;  // indirect call targets to compile too
    std::function<void(GuestMemory&, TestCase&)> setup;
};

// ---- small A64 assembler for the driver and test prologues --------------------------------
u32 MovX(int d, int m) { return 0xAA0003E0u | (u32(m) << 16) | u32(d); }
u32 FmovD(int d, int n) { return 0x1E604000u | (u32(n) << 5) | u32(d); }
u32 StrX(int t, int n, u32 imm) { return 0xF9000000u | ((imm / 8) << 10) | (u32(n) << 5) | u32(t); }
u32 Bl(u64 pc, u64 target) { return 0x94000000u | (u32((target - pc) >> 2) & 0x3FFFFFFu); }

struct Heap {
    u64 next = kHeap;
    u64 Alloc(u64 size, u64 align = 16) {
        next = (next + align - 1) & ~(align - 1);
        const u64 a = next;
        next += size;
        return a;
    }
};

std::vector<TestCase> MakeTests() {
    std::vector<TestCase> tests;

    // Two hot SDK lock paths from host sampling. Reset the owner word
    // before each invocation so the benchmark never needs a kernel SVC.
    if (std::getenv("C20_LOCK_PATHS")) {
        for (bool release : {false, true}) {
            TestCase t;
            t.name = release ? "lock_release" : "lock_acquire";
            t.kind = "SDK exclusive retry loop, uncontended";
            t.entry = release ? 0x8429b9f0 : 0x8429b90c;
            t.setup = [release](GuestMemory& m, TestCase& t) {
                Heap h;
                const u64 lock = h.Alloc(16);
                const u64 thread = h.Alloc(512);
                m.Write64(kTls + 0x1f8, thread);
                m.Write32(thread + 0x1b0, 0x1234);
                t.args = {lock, release ? 0x1234ull : 0ull};
                t.prologue = {StrX(21, 20, 0)};
            };
            tests.push_back(t);
        }
    }
    if (std::getenv("C20_GROUP_PATHS")) {
        TestCase t;
        t.name = "memory_leaves";
        t.kind = "two direct calls, load pair, add, store";
        t.entry = kDriver + 0x200;
        t.extra_functions = {kDriver + 0x240, kDriver + 0x280};
        t.setup = [](GuestMemory& m, TestCase& t) {
            Heap h;
            const u64 buffer = h.Alloc(32);
            t.args = {buffer};
            m.Write64(buffer, 20);
            m.Write64(buffer + 8, 22);
            const u64 load = t.extra_functions[0], store = t.extra_functions[1];
            m.Write32(t.entry, MovX(10, 30));
            m.Write32(t.entry + 4, Bl(t.entry + 4, load));
            m.Write32(t.entry + 8, Bl(t.entry + 8, store));
            m.Write32(t.entry + 12, MovX(30, 10));
            m.Write32(t.entry + 16, 0xd65f03c0);
            m.Write32(load, 0xa9400c02); // ldp x2,x3,[x0]
            m.Write32(load + 4, 0x8b030042); // add x2,x2,x3
            m.Write32(load + 8, 0xd65f03c0);
            m.Write32(store, StrX(2, 0, 16));
            m.Write32(store + 4, 0xd65f03c0);
        };
        tests.push_back(t);
    }
    // NVN command buffer writer (sdk): packs two words per entry into GPU methods, stores only
    {
        TestCase t;
        t.name = "nvn_cmd";
        t.kind = "integer + stores, loop";
        t.entry = 0x8463fca0;
        t.iterations = 200000;
        t.setup = [](GuestMemory& m, TestCase& t) {
            Heap h;
            const u64 cmdbuf = h.Alloc(0x40);
            const u64 buffer = h.Alloc(0x10000);
            const u64 entries = h.Alloc(32 * 8);
            m.Write64(cmdbuf + 0, buffer);
            m.Write64(cmdbuf + 8, buffer + 0x10000);
            for (u32 i = 0; i < 32; ++i) {
                m.Write32(entries + i * 8, 0x100 + i * 3);
                m.Write32(entries + i * 8 + 4, (i % 3) ? 0x2000 + i : 0);
            }
            // x3 is not read by the function: the driver keeps the buffer start in x23 and
            // rewinds the command buffer before each call (str x23, [x20])
            t.args = {cmdbuf, 32, entries, buffer};
            t.prologue = {StrX(23, 20, 0)};
        };
        tests.push_back(t);
    }
    // memcpy (sdk, AArch64 optimized routine): small and large copies
    for (u64 n : {48ull, 4096ull}) {
        TestCase t;
        t.name = n < 100 ? "memcpy_48" : "memcpy_4k";
        t.kind = "memory: load/store pairs";
        t.entry = 0x847043c0;
        t.iterations = n < 100 ? 500000 : 50000;
        t.setup = [n](GuestMemory& m, TestCase& t) {
            Heap h;
            const u64 src = h.Alloc(n + 64) + 3;  // unaligned source
            const u64 dst = h.Alloc(n + 64);
            for (u64 i = 0; i < n; ++i) {
                m.base[src + i] = static_cast<u8>(i * 7 + 1);
            }
            t.args = {dst, src, n};
        };
        tests.push_back(t);
    }
    // memcpy edge cases: a short odd copy, and overlapping buffers (the native copy must leave
    // those to the guest routine)
    for (int variant = 0; variant < 2; ++variant) {
        TestCase t;
        t.name = variant == 0 ? "memcpy_13" : "memcpy_ovl";
        t.kind = "memory: edge case";
        t.entry = 0x847043c0;
        t.iterations = 200000;
        t.setup = [variant](GuestMemory& m, TestCase& t) {
            Heap h;
            const u64 n = variant == 0 ? 13 : 200;
            const u64 src = h.Alloc(n + 128) + 5;
            for (u64 i = 0; i < n + 64; ++i) {
                m.base[src + i] = static_cast<u8>(i * 13 + 7);
            }
            const u64 dst = variant == 0 ? h.Alloc(n + 64) + 1 : src + 40;
            t.args = {dst, src, n};
        };
        tests.push_back(t);
    }
    // C20_MEMCPY_CASES=N: N random memcpy calls (length, alignment, overlap), checked only
    if (const char* nc = std::getenv("C20_MEMCPY_CASES")) {
        std::mt19937_64 rng(77);
        for (int k = 0, n_cases = std::atoi(nc); k < n_cases; ++k) {
            TestCase t;
            t.name = "memcpy_r" + std::to_string(k);
            t.kind = "memory: random case";
            t.entry = 0x847043c0;
            t.iterations = 1;
            const u64 r1 = rng(), r2 = rng(), r3 = rng();
            t.setup = [r1, r2, r3](GuestMemory& m, TestCase& t) {
                Heap h;
                const u64 len = (r1 % 4) == 0 ? r1 % 9000 : (r1 % 4) == 1 ? r1 % 300 : r1 % 40;
                const u64 area = h.Alloc(3 * len + 0x3000, 4096);
                const u64 src = area + len + 0x100 + (r2 % 64);
                for (u64 i = 0; i < len + 64; ++i) {
                    m.base[src + i] = static_cast<u8>((i * 31 + r3) >> 3);
                }
                u64 dst;
                switch (r3 % 4) {
                case 0: dst = src + len + 0x80 + (r3 >> 8) % 4096; break;  // after, any page offset
                case 1: dst = src + (len ? (r3 >> 8) % len : 0); break;      // overlapping, dst above
                case 2: dst = src - ((r3 >> 8) % (len + 1)); break;          // overlapping, dst below
                default: dst = src + len + 0x1000 - (r3 >> 8) % 0x200; break;
                }
                t.args = {dst, src, len};
            };
            tests.push_back(t);
        }
    }
    // tan kernel (sdk libm): one block of scalar double FP, polynomial with fmadd + fdiv
    {
        TestCase t;
        t.name = "fp_poly";
        t.kind = "scalar FP, one block";
        t.entry = 0x846fb9d0;
        t.iterations = 500000;
        t.setup = [](GuestMemory&, TestCase& t) {
            t.args = {1};
            t.fargs = {0.3141};
        };
        tests.push_back(t);
    }
    // Scene node update (main): world = parent * local with NEON, float math, then a virtual
    // call per child through the vtable (children run the same function)
    {
        TestCase t;
        t.name = "scene_update";
        t.kind = "SIMD + FP + virtual calls";
        t.entry = 0x80599060;
        t.iterations = 50000;
        t.setup = [](GuestMemory& m, TestCase& t) {
            Heap h;
            const u64 vtable = h.Alloc(0x100);
            m.Write64(vtable + 0xd0, 0x80599060);
            const auto matrix = [&](u64 at, float s) {
                for (int i = 0; i < 12; ++i) {
                    m.WriteF32(at + 4 * i, (i % 5 == 0 ? 1.0f : 0.0f) * s + 0.01f * static_cast<float>(i));
                }
            };
            const u64 params = h.Alloc(0x40);
            m.base[params + 0x1d] = 1;
            m.WriteF32(params + 0x18, 1.0f);
            const u64 parent = h.Alloc(0x100);
            matrix(parent + 0x70, 1.0f);
            m.Write64(params + 8, parent);
            const auto node = [&](u64 parent_node, u8 flags) {
                const u64 o = h.Alloc(0x100);
                m.Write64(o, vtable);
                m.Write64(o + 0x18, parent_node);
                m.Write64(o + 0x20, o + 0x20);  // empty child list: sentinel
                m.Write64(o + 0x28, o + 0x20);
                m.base[o + 0x58] = flags;
                m.base[o + 0x59] = 0x80;
                const u64 local = h.Alloc(0x40);
                matrix(local, 1.5f);
                m.Write64(o + 0xa0, local);
                return o;
            };
            const u64 root = node(parent, 0x22);
            u64 prev_link = root + 0x28;
            for (int i = 0; i < 8; ++i) {
                const u64 child = node(root, 0x20);
                m.Write64(prev_link, child + 8);  // list link of child is at +8
                prev_link = child + 0x10;
            }
            m.Write64(prev_link, root + 0x20);
            t.args = {root, h.Alloc(0x40), params, 0};
        };
        tests.push_back(t);
    }
    return tests;
}

// ---- function table ---------------------------------------------------------------------------
struct FunctionTable {
    std::map<u64, u64> ranges;  // start -> end
    bool Load(const std::string& path) {
        std::FILE* f = std::fopen(path.c_str(), "r");
        if (!f) {
            return false;
        }
        unsigned long long a, b;
        while (std::fscanf(f, "%llx %llx", &a, &b) == 2) {
            ranges.emplace(a, b);
        }
        std::fclose(f);
        return true;
    }
    bool IsStart(u64 pc) const { return ranges.count(pc) != 0 || pc == 0x7F000000; }
    u64 End(u64 start) const {
        const std::map<u64, u64>::const_iterator it = ranges.find(start);
        if (it != ranges.end()) {
            return it->second;
        }
        const std::map<u64, u64>::const_iterator next = ranges.upper_bound(start);
        return next != ranges.end() ? next->first : start + 0x10000;
    }
};

double Now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Runtime {
    std::vector<u64> slots;
    std::map<u64, const u8*> entries;
    std::deque<NxCpu::Aot::AotDispatchTable::Target> targets;
    NxCpu::Aot::AotDispatchTable dispatch;
    void Register(u64 pc, const u8* host) {
        entries[pc] = host;
        NxCpu::Aot::AotDispatchTable::Target& t = targets.emplace_back();
        t.pc = pc;
        t.host = host;
        dispatch.Publish(t);
    }
};
void NXEMU_AOT_CALLBACK MarkPage(GuestState* st, u64 page) {
    u8* map = reinterpret_cast<u8*>(st->write_track_map);
    map[page] = 1;
    map[kWriteTrackL2 + (page >> 9)] = 1;
    map[kWriteTrackL1 + (page >> 18)] = 1;
}

// ARM NaN results for the backends' cold paths (FPProcessNaNs): signalling NaNs first, then
// quiet NaNs in operand order, else the default NaN. info: element bits, NanVec, NanThree.
constexpr u64 kNanVec = 1u << 16;
constexpr u64 kNanThree = 1u << 17;
u64 NanOne(u64 a, u64 b, u64 c, u64 r, unsigned bits, bool three) {
    (void)r;
    return NxCpu::Aot::FpHelper::ProcessNaNsBits(a, b, c, bits, three);
}

// Memory callback of the fault handler (fault tables of `safe` code). With C20_FAULT_PAGES=1
// the fuzz data and stack windows are PAGE_NOACCESS while the backend runs, so every access
// there faults and goes through this function, which opens the pages for the access.
u8* g_fault_membase = nullptr;
bool g_fault_pages_on = false;
constexpr u64 kFaultWindowA = 0x10000000, kFaultWindowB = 0x20000000 - 0x10000, kFaultWindowSize = 0x10000;  // = fuzz data and stack windows, checked below
u32 SpikeMemFallback(GuestState*, u64 vaddr, u64 info, u64* buf) {
    const int bytes = static_cast<int>(info & 0xFF);
    // Only the protected windows: any other fault is a real one (the guard reports it)
    const auto in_window = [&](u64 w) { return g_fault_pages_on && vaddr >= w && vaddr + bytes <= w + kFaultWindowSize; };
    if (g_fault_membase == nullptr || !(in_window(kFaultWindowA) || in_window(kFaultWindowB))) {
        return 1;
    }
    u8* host = g_fault_membase + vaddr;
#ifdef _WIN32
    u8* const page = reinterpret_cast<u8*>(reinterpret_cast<uintptr_t>(host) & ~uintptr_t{0xFFF});
    const size_t span = static_cast<size_t>(((host + bytes - 1) - page) / 4096 + 1) * 4096;
    DWORD old = 0;
    VirtualProtect(page, span, PAGE_READWRITE, &old);
#endif
    if ((info & 0x200) != 0) {
        // 16 bytes: buf = value low, expected low, value high, expected high
        u64 cur[2] = {};
        std::memcpy(cur, host, bytes);
        const bool stored = cur[0] == buf[1] && (bytes != 16 || cur[1] == buf[3]);
        if (stored) {
            const u64 value[2] = {buf[0], buf[2]};
            std::memcpy(host, value, bytes);
        }
        buf[1] = stored ? 1 : 0;
    } else if ((info & 0x100) != 0) {
        std::memcpy(host, buf, bytes);
    } else {
        buf[0] = buf[1] = 0;
        std::memcpy(buf, host, bytes);
    }
#ifdef _WIN32
    VirtualProtect(page, span, old, &old);
#endif
    return 0;
}

thread_local u32 g_active_fpcr = 0;

u64 NXEMU_AOT_CALLBACK NanFixup(u64 a, u64 b, u64 c, u64 r, u64 info) {
    if (NxCpu::Aot::FpHelper::OpOf(info) != 0) {
        NxCpu::Aot::FpHelper::Run(reinterpret_cast<u8*>(a), info, g_active_fpcr);
        return 0;
    }
    const unsigned bits = static_cast<unsigned>(info & 0xFF);
    const bool three = (info & kNanThree) != 0;
    if ((info & kNanVec) == 0) {
        (void)r;
        return NxCpu::Aot::FpHelper::ProcessNaNsBits(a, b, c, bits, three, g_active_fpcr);
    }
    // a points at four vectors: op1, op2, op3, result (rewritten in place)
    u8* p = reinterpret_cast<u8*>(a);
    const size_t lanes = 16 / (bits / 8);
    for (size_t i = 0; i < lanes; ++i) {
        u64 v[4] = {};
        for (int k = 0; k < 4; ++k) {
            std::memcpy(&v[k], p + 16 * k + i * (bits / 8), bits / 8);
        }
        const u64 exp = bits == 32 ? 0x7F800000ull : 0x7FF0000000000000ull;
        const u64 frac = bits == 32 ? 0x007FFFFFull : 0x000FFFFFFFFFFFFFull;
        if ((v[3] & exp) == exp && (v[3] & frac) != 0) {
            const u64 fixed = NxCpu::Aot::FpHelper::ProcessNaNsBits(v[0], v[1], v[2], bits, three, g_active_fpcr);
            std::memcpy(p + 48 + i * (bits / 8), &fixed, bits / 8);
        }
    }
    return 0;
}

void MissingSlot(GuestState* st, u8*) {
    st->exit = ExitUnsupported;
}

void InitState(GuestState& st, const TestCase& t, u64 iterations, GuestMemory& mem) {
    std::memset(&st, 0, sizeof(st));
    st.pc = kDriver;
    st.sp = kStackTop - 0x100;
    st.x[19] = iterations;
    for (size_t i = 0; i < t.args.size(); ++i) {
        st.x[20 + i] = t.args[i];
    }
    for (size_t i = 0; i < t.fargs.size(); ++i) {
        std::memcpy(&st.v[8 + i][0], &t.fargs[i], 8);
    }
    st.tpidrro = kTls;
    st.excl_addr = ~u64{0};
    st.write_track_map = reinterpret_cast<u64>(mem.write_track.data());
    st.wt_l2_offset = kWriteTrackL2;
    st.wt_l1_offset = kWriteTrackL1;
    st.wt_pages = kPages;
    st.mark_page = &MarkPage;
    st.nan_fixup = &NanFixup;
    st.mem_fallback = reinterpret_cast<u64>(&SpikeMemFallback);
    st.crc32_ieee_table = NxCpu::Aot::AotCrc32IeeeTable();
    st.hle_math_table = NxCpu::Aot::AotHleMathTable();
}

void WriteDriver(GuestMemory& m, const TestCase& t) {
    std::vector<u32> c;
    const u64 loop = kDriver;
    for (u32 i : t.prologue) {
        c.push_back(i);
    }
    for (size_t i = 0; i < t.args.size(); ++i) {
        c.push_back(MovX(static_cast<int>(i), static_cast<int>(20 + i)));
    }
    for (size_t i = 0; i < t.fargs.size(); ++i) {
        c.push_back(FmovD(static_cast<int>(i), static_cast<int>(8 + i)));
    }
    c.push_back(Bl(kDriver + 4 * c.size(), t.entry));
    c.push_back(0xF1000673u);  // subs x19, x19, #1
    const u64 here = kDriver + 4 * c.size();
    c.push_back(0x54000001u | ((static_cast<u32>((loop - here) >> 2) & 0x7FFFFu) << 5));  // b.ne loop
    c.push_back(0xD4000001u);  // svc #0
    for (size_t i = 0; i < c.size(); ++i) {
        m.Write32(kDriver + 4 * i, c[i]);
    }
}

std::string CompareStates(const GuestState& a, const GuestState& b, bool aapcs = false) {
    char buf[160];
    for (int i = 0; i < 31; ++i) {
        if (aapcs && i >= 1 && i <= 18) continue;  // AAPCS64 caller-clobbered scratch
        if (a.x[i] != b.x[i]) {
            std::snprintf(buf, sizeof(buf), "x%d %llx != %llx", i, (unsigned long long)a.x[i], (unsigned long long)b.x[i]);
            return buf;
        }
    }
    if (a.sp != b.sp) {
        return "sp";
    }
    if ((a.nzcv & 0xF0000000) != (b.nzcv & 0xF0000000)) {
        std::snprintf(buf, sizeof(buf), "nzcv %x != %x", a.nzcv, b.nzcv);
        return buf;
    }
    for (int i = 0; i < 32; ++i) {
        if (aapcs && ((i >= 1 && i <= 7) || i >= 16)) continue;  // AAPCS64 caller-clobbered FP
        if (a.v[i][0] != b.v[i][0] || a.v[i][1] != b.v[i][1]) {
            std::snprintf(buf, sizeof(buf), "v%d %016llx%016llx != %016llx%016llx", i, (unsigned long long)a.v[i][1],
                          (unsigned long long)a.v[i][0], (unsigned long long)b.v[i][1], (unsigned long long)b.v[i][0]);
            return buf;
        }
    }
    return {};
}

#ifdef C20_PRODUCTION_COMPILER
// Same guest driver and data on both engines. Change only how many
// calls reach a single SVC, and include production synchronization.
bool BenchSlices(DynarmicRunner& dyn, GuestMemory& mem, const TestCase& t, const CodeReader& read,
                 const FunctionTable& table, const std::set<u64>& seen, int reps, const std::function<void()>& restore) {
    using namespace NxCpu::Aot;
    NxCpu::Aot::AotCompilerOptions opts = AotCompilerOptions::Recomp();
    opts.preempt_check = opts.fastmem_traps = true;
    opts.hw_write_track = false;
    const char* groups = std::getenv("NXEMU_AOT_GROUP_LEAVES");
    opts.group_leaves = groups && std::strcmp(groups, "1") == 0;
    BackgroundTierOptions cfg;
    cfg.cache_config.ir_options = opts.ToIrOptionFlags();
    cfg.hot_threshold = cfg.worker_threads = 1;
    cfg.cache_dir = std::filesystem::temp_directory_path() /
        ("c20-slices-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!std::filesystem::create_directory(cfg.cache_dir)) return false;
    AotCompiler compiler(opts);
    AotBackgroundTier tier(cfg, compiler.MakeCompileCallback(read, [&](u64 pc) { return table.IsStart(pc); }));
    if (!AotCompiler::InstallTrampoline(tier)) return false;
    tier.RegisterModule(kDriver, 0x10000000, {});
    for (u64 pc : seen) tier.LookupOrProfile(pc);
    tier.WaitIdle();
    const auto run = [&](bool native, u64 calls, GuestState& st) {
        Dynarmic::A64::Jit& jit = dyn.Load(st);
        AotGuestState state{};
        const double start = Now();
        for (u64 n = 0; n < calls; n += st.x[19]) {
            jit.SetPC(kDriver);
            jit.SetRegister(19, st.x[19]);
            jit.ClearExclusiveState();
            if (native) {
                const u8* entry = tier.Lookup(jit.GetPC());
                if (!entry) return -1.0;
                state.excl_addr = ~u64{0};
                AotCompiler::SyncFromDynarmic(jit, st.tpidrro, state);
                state.write_track_map = st.write_track_map;
                state.wt_l2_offset = st.wt_l2_offset;
                state.wt_l1_offset = st.wt_l1_offset;
                state.wt_pages = st.wt_pages;
                AotCompiler::Execute(tier, state, mem.base, entry, 64);
                if (state.exit != AotExitSvc) return -1.0;
                AotCompiler::SyncToDynarmic(state, jit);
            } else if (!dyn.RunSlice()) {
                return -1.0;
            }
        }
        const double elapsed = Now() - start;
        dyn.Save(st);
        return elapsed * 1e9 / calls;
    };
    bool valid = true;
    for (u64 batch : {1u, 8u, 64u, 4096u}) {
        const u64 calls = std::max<u64>(1, t.iterations / batch) * batch;
        double best[2]{1e30, 1e30};
        std::vector<std::vector<u8>> expected;
        for (int rep = 0; rep <= reps && valid; ++rep) {
            GuestState states[2]{};
            for (int j = 0; j < 2; ++j) {
                const int engine = j ^ (rep & 1);
                restore();
                GuestState& st = states[engine];
                InitState(st, t, batch, mem);
                st.fpcr = 0x01000000;
                const double ns = run(engine != 0, calls, st);
                if (ns < 0) { valid = false; break; }
                if (rep) best[engine] = std::min(best[engine], ns);
                else if (!engine) expected = mem.Capture();
                else if (GuestMemory::Diff(expected, mem.Capture(), mem.regions) != ~u64{0}) valid = false;
            }
            // Native memcpy is allowed to clobber AAPCS scratch registers.
            const bool hle = opts.hle_mem && t.name.starts_with("memcpy_");
            if (const std::string diff = CompareStates(states[0], states[1], hle); !diff.empty()) {
                std::fprintf(stderr, "slice register mismatch: %s\n", diff.c_str());
                valid = false;
            }
        }
        if (!valid) break;
        std::printf("  slices %s %llu calls/SVC, Dynarmic %.2f ns, production %.2f ns per call\n",
                    t.name.c_str(), (unsigned long long)batch, best[0], best[1]);
    }
    tier.Shutdown();
    std::filesystem::remove_all(cfg.cache_dir);
    return valid;
}
#endif

struct Result {
    std::string test, backend;
    double ns_per_call = 0;
    double compile_ms = 0;
    double front_ms = 0;
    size_t code_bytes = 0;
    u32 guest_insts = 0;
    u32 functions = 0;
    u32 trap_sites = 0, call_sites = 0, relocations = 0;
    std::string check;
};


// Compile only: the hottest functions of the profile (hot.txt: entry, samples), every backend.
// Coverage, compile time and code size on real code, and what each backend still lacks.
int RunCorpus(const std::string& path, const std::string& dump, const CodeReader& read, const FunctionTable& table,
              std::vector<std::unique_ptr<Backend>>& backends, const std::function<void(FunctionIR&)>& annotate) {
    std::FILE* f = std::fopen(path.c_str(), "r");
    if (!f) {
        std::fprintf(stderr, "cannot read %s\n", path.c_str());
        return 1;
    }
    std::vector<std::pair<u64, u64>> list;
    unsigned long long e, n;
    while (std::fscanf(f, "%llx %llu", &e, &n) == 2) {
        list.emplace_back(e, n);
    }
    std::fclose(f);
    const std::string csv = dump + "/corpus.csv";
    std::FILE* out = std::fopen(csv.c_str(), "w");
    if (out) {
        std::fprintf(out, "entry,samples,blocks,guest_insts,ir_insts,front_ms,front_error");
        for (std::unique_ptr<Backend>& be : backends) {
            std::fprintf(out, ",%s_ok,%s_ms,%s_bytes,%s_error", be->Name(), be->Name(), be->Name(), be->Name());
        }
        std::fprintf(out, "\n");
    }
    struct Agg {
        u32 ok = 0;
        u64 samples = 0;
        std::vector<double> ms;
        double guest = 0, bytes = 0;
        std::map<std::string, std::pair<u32, u64>> reasons;  // count, samples
    };
    std::vector<Agg> agg(backends.size());
    u64 total = 0, front_ok_samples = 0;
    u32 front_ok = 0;
    double front_ms = 0;
    std::map<std::string, std::pair<u32, u64>> front_reasons;
    std::map<std::string, std::pair<u64, u64>> opcodes;  // static count, samples of functions using it
    u64 front_guest = 0;
    const auto clean = [](std::string r) {
        // opcode numbers to names
        for (const char* key : {"opcode ", "from opcode "}) {
            const size_t at = r.find(key);
            if (at != std::string::npos) {
                const size_t num = at + std::strlen(key);
                size_t end = num;
                while (end < r.size() && std::isdigit(static_cast<unsigned char>(r[end]))) {
                    ++end;
                }
                if (end > num) {
                    r = r.substr(0, num) + OpcodeName(static_cast<u16>(std::stoi(r.substr(num, end - num)))) + r.substr(end);
                }
            }
        }
        const size_t colon = r.find(": ");
        if (colon != std::string::npos && colon < 10) {
            r = r.substr(colon + 2);
        }
        return r;
    };
    for (const auto& [entry, samples] : list) {
        total += samples;
        SlotTable slots;
        FunctionIR fn = BuildFunction(entry, 0, read, slots, [&](u64 pc) { return table.IsStart(pc); });
        if (fn.error.empty()) {
            annotate(fn);
        }
        if (out) {
            std::fprintf(out, "%llx,%llu,%zu,%u,%zu,%.3f,%s", (unsigned long long)entry, (unsigned long long)samples, fn.blocks.size(), fn.guest_insts,
                         fn.insts.size(), fn.front_ms, fn.error.c_str());
        }
        if (!fn.error.empty()) {
            std::pair<u32, u64>& r = front_reasons[fn.error];
            r.first++;
            r.second += samples;
            if (out) {
                std::fprintf(out, "\n");
            }
            continue;
        }
        front_ok++;
        front_ok_samples += samples;
        front_ms += fn.front_ms;
        front_guest += fn.guest_insts;
        for (const auto& [name, count] : OpcodeHistogram(fn)) {
            std::pair<u64, u64>& o = opcodes[name];
            o.first += count;
            o.second += samples;
        }
        for (size_t b = 0; b < backends.size(); ++b) {
            if (std::getenv("C20_VERBOSE")) {
                std::fprintf(stderr, "%llx %s\n", (unsigned long long)entry, backends[b]->Name());
            }
            CompiledCode cc;
            const std::string err = backends[b]->Compile(fn, cc);
            Agg& a = agg[b];
            if (err.empty()) {
                a.ok++;
                a.samples += samples;
                a.ms.push_back(cc.compile_ms);
                a.guest += fn.guest_insts;
                a.bytes += static_cast<double>(cc.size);
            } else {
                std::pair<u32, u64>& r = a.reasons[clean(err)];
                r.first++;
                r.second += samples;
            }
            if (out) {
                std::string ce = clean(err);
                std::replace(ce.begin(), ce.end(), ',', ';');
                std::fprintf(out, ",%d,%.3f,%zu,%s", err.empty() ? 1 : 0, cc.compile_ms, cc.size, ce.c_str());
            }
        }
        if (out) {
            std::fprintf(out, "\n");
        }
    }
    if (out) {
        std::fclose(out);
    }
    const auto pct = [&](u64 s) { return 100.0 * static_cast<double>(s) / static_cast<double>(std::max<u64>(total, 1)); };
    std::printf("corpus: %zu functions, %llu samples\n", list.size(), (unsigned long long)total);
    std::printf("front end: %u built (%.1f%% of samples), %llu A64 instructions, %.1f ms total (%.3f ms per 1000)\n", front_ok,
                pct(front_ok_samples), (unsigned long long)front_guest, front_ms, front_guest ? 1000.0 * front_ms / static_cast<double>(front_guest) : 0.0);
    std::printf("distinct IR opcodes: %zu (list in %s/corpus_opcodes.txt)\n", opcodes.size(), dump.c_str());
    if (std::FILE* of = std::fopen((dump + "/corpus_opcodes.txt").c_str(), "w")) {
        std::vector<std::pair<std::string, std::pair<u64, u64>>> v(opcodes.begin(), opcodes.end());
        std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.second.second > y.second.second; });
        for (const auto& [name, cs] : v) {
            std::fprintf(of, "%-40s %8llu %6.1f%%\n", name.c_str(), (unsigned long long)cs.first, pct(cs.second));
        }
        std::fclose(of);
    }
    for (const auto& [r, cs] : front_reasons) {
        std::printf("    %4u fn %5.1f%%  %s\n", cs.first, pct(cs.second), r.c_str());
    }
    for (size_t b = 0; b < backends.size(); ++b) {
        Agg& a = agg[b];
        std::sort(a.ms.begin(), a.ms.end());
        const auto q = [&](double p) { return a.ms.empty() ? 0.0 : a.ms[std::min(a.ms.size() - 1, static_cast<size_t>(p * static_cast<double>(a.ms.size())))]; };
        double sum = 0;
        for (double m : a.ms) {
            sum += m;
        }
        std::printf("%-10s compiled %u (%.1f%% of samples)  ms: total %.1f median %.3f p90 %.3f max %.3f  %.3f ms per 1000 A64 insts  %.1f bytes per A64 inst\n",
                    backends[b]->Name(), a.ok, pct(a.samples), sum, q(0.5), q(0.9), a.ms.empty() ? 0.0 : a.ms.back(),
                    a.guest > 0 ? 1000.0 * sum / a.guest : 0.0, a.guest > 0 ? a.bytes / a.guest : 0.0);
        std::vector<std::pair<std::string, std::pair<u32, u64>>> rs(a.reasons.begin(), a.reasons.end());
        std::sort(rs.begin(), rs.end(), [](const auto& x, const auto& y) { return x.second.first > y.second.first; });
        for (size_t k = 0; k < rs.size() && k < 25; ++k) {
            std::printf("    %4u fn %5.1f%%  %s\n", rs[k].second.first, pct(rs[k].second.second), rs[k].first.c_str());
        }
    }
    std::printf("per function: %s\n", csv.c_str());
    return 0;
}


// ---- differential fuzz: random A64 sequences, Dynarmic (callbacks only) vs one backend ---------
// Each sequence is a guest function at kFuzzCode called by the driver, ending with SVC: the
// backend's exit path must store every guest register. Memory accesses outside the two data
// windows make Dynarmic skip the sequence, so the backend only sees addresses that are mapped.
// The write tracking map starts clear: every changed page must be marked by the backend.
constexpr u64 kFuzzCode = kDriver + 0x100;
constexpr u64 kFuzzData = kHeap;
constexpr u64 kFuzzWindow = 0x10000;
constexpr u64 kFuzzStack = kStackTop - kFuzzWindow;

struct FuzzPattern {
    std::string fn;
    u32 mask, expected;
};

std::vector<FuzzPattern> FuzzPatterns(const std::string& only) {
    struct Raw {
        const char* fn;
        const char* bits;
    };
    static const Raw raw[] = {
#define INST(fn, name, bitstring) {#fn, bitstring},
#include "dynarmic/frontend/A64/decoder/a64.inc"
#undef INST
    };
    static const std::set<std::string> excluded{
        "SVC", "BRK", "HLT", "MSR_imm", "MSR_reg", "MRS", "SYS", "SYSL", "HINT", "WFE", "WFI", "YIELD", "SEV", "SEVL",
        "CLREX", "DSB", "DMB", "ISB", "BLR", "BR", "ERET", "RET", "BL", "BLRA", "BRA", "ERETA", "RETA",
        "STXP", "STLXP", "LDXP", "LDAXP",
        "DC_IVAC", "DC_ISW", "DC_CSW", "DC_CISW", "DC_ZVA", "DC_CVAC", "DC_CVAU", "DC_CVAP", "DC_CIVAC",
        "IC_IALLU", "IC_IALLUIS", "IC_IVAU"};
    std::vector<FuzzPattern> out;
    for (const Raw& r : raw) {
        if (excluded.count(r.fn) || std::strncmp(r.fn, "UnallocatedEncoding", 19) == 0) {
            continue;
        }
        if (!only.empty() && ("," + only + ",").find("," + std::string(r.fn) + ",") == std::string::npos) {
            continue;
        }
        u32 mask = 0, expected = 0;
        for (int i = 0; i < 32; i++) {
            const u32 bit = 1u << (31 - i);
            if (r.bits[i] == '0') {
                mask |= bit;
            } else if (r.bits[i] == '1') {
                mask |= bit;
                expected |= bit;
            }
        }
        out.push_back({r.fn, mask, expected});
    }
    return out;
}

bool FuzzIsBranch(const std::string& fn) {
    return fn == "B_cond" || fn == "CBZ" || fn == "CBNZ" || fn == "TBZ" || fn == "TBNZ" || fn == "B_uncond";
}

u32 FuzzForwardBranch(const std::string& fn, u32 inst, u32 k) {
    if (fn == "B_cond" || fn == "CBZ" || fn == "CBNZ") {
        return (inst & ~(0x7FFFFu << 5)) | (k << 5);
    }
    if (fn == "TBZ" || fn == "TBNZ") {
        return (inst & ~(0x3FFFu << 5)) | (k << 5);
    }
    if (fn == "B_uncond") {
        return (inst & ~0x3FFFFFFu) | k;
    }
    return inst;
}

// Dynarmic with no fastmem and no page table: every access goes through these callbacks
struct FuzzEnv final : Dynarmic::A64::UserCallbacks {
    GuestMemory* mem = nullptr;
    Dynarmic::A64::Jit* jit = nullptr;
    std::string error;
    bool svc = false;
    bool Ok(u64 a, size_t n, bool write) const {
        const auto in = [&](u64 b, u64 size) { return a >= b && a + n <= b + size && a + n >= a; };
        return in(kFuzzData, kFuzzWindow) || in(kFuzzStack, kFuzzWindow) || (!write && in(kDriver, 0x1000));
    }
    void Bad(const char* why) {
        if (error.empty()) {
            error = why;
        }
        jit->HaltExecution(CpuHaltReason::BreakLoop);
    }
    template<typename T>
    T Load(u64 a) {
        if (!Ok(a, sizeof(T), false)) {
            Bad("address");
            return 0;
        }
        T v;
        std::memcpy(&v, mem->base + a, sizeof(T));
        return v;
    }
    template<typename T>
    void Store(u64 a, T v) {
        if (!Ok(a, sizeof(T), true)) {
            Bad("address");
            return;
        }
        std::memcpy(mem->base + a, &v, sizeof(T));
    }
    std::optional<u32> MemoryReadCode(u64 a) override {
        if (a >= kDriver && a < kDriver + 0x1000) {
            return mem->Read32(a);
        }
        return 0xD4000001u;
    }
    u8 MemoryRead8(u64 a) override { return Load<u8>(a); }
    u16 MemoryRead16(u64 a) override { return Load<u16>(a); }
    u32 MemoryRead32(u64 a) override { return Load<u32>(a); }
    u64 MemoryRead64(u64 a) override { return Load<u64>(a); }
    Dynarmic::A64::Vector MemoryRead128(u64 a) override { return {Load<u64>(a), Load<u64>(a + 8)}; }
    void MemoryWrite8(u64 a, u8 v) override { Store(a, v); }
    void MemoryWrite16(u64 a, u16 v) override { Store(a, v); }
    void MemoryWrite32(u64 a, u32 v) override { Store(a, v); }
    void MemoryWrite64(u64 a, u64 v) override { Store(a, v); }
    void MemoryWrite128(u64 a, Dynarmic::A64::Vector v) override {
        Store(a, v[0]);
        Store(a + 8, v[1]);
    }
    template<typename T>
    bool StoreExcl(u64 a, T value, T expected) {
        if (!Ok(a, sizeof(T), true)) {
            Bad("address");
            return false;
        }
        T cur;
        std::memcpy(&cur, mem->base + a, sizeof(T));
        if (cur != expected) {
            return false;
        }
        std::memcpy(mem->base + a, &value, sizeof(T));
        return true;
    }
    bool MemoryWriteExclusive8(u64 a, u8 v, u8 e) override { return StoreExcl(a, v, e); }
    bool MemoryWriteExclusive16(u64 a, u16 v, u16 e) override { return StoreExcl(a, v, e); }
    bool MemoryWriteExclusive32(u64 a, u32 v, u32 e) override { return StoreExcl(a, v, e); }
    bool MemoryWriteExclusive64(u64 a, u64 v, u64 e) override { return StoreExcl(a, v, e); }
    bool MemoryWriteExclusive128(u64 a, Dynarmic::A64::Vector v, Dynarmic::A64::Vector e) override {
        if (!Ok(a, 16, true)) {
            Bad("address");
            return false;
        }
        u64 cur0 = 0, cur1 = 0;
        std::memcpy(&cur0, mem->base + a, 8);
        std::memcpy(&cur1, mem->base + a + 8, 8);
        if (cur0 != e[0] || cur1 != e[1]) {
            return false;
        }
        std::memcpy(mem->base + a, &v[0], 8);
        std::memcpy(mem->base + a + 8, &v[1], 8);
        return true;
    }
    void InterpreterFallback(u64, size_t) override { Bad("interpreter fallback"); }
    void CallSVC(u32) override {
        svc = true;
        jit->HaltExecution(CpuHaltReason::BreakLoop);
    }
    void ExceptionRaised(u64, Dynarmic::A64::Exception) override { Bad("exception"); }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return ~u64{0} >> 1; }
    u64 GetCNTPCT() override { return 0; }
};


#ifdef _WIN32
// Runs a compiled driver and turns an access violation inside the code arena into a return:
// the trampoline saves every Windows callee-saved register and its stack pointer, the vectored
// handler resumes at the trampoline's exit with that stack. Only for the fuzzer: the backend may
// touch addresses a reference run did not (Dynarmic drops unused loads).
struct FaultGuard : Xbyak::CodeGenerator {
    static inline u64 saved_rsp = 0;
    static inline const u8* resume = nullptr;
    static inline const CodeArena* arena = nullptr;
    static inline bool active = false, faulted = false;
    static inline u64 fault_rip = 0, fault_addr = 0, fault_r14 = 0, fault_r15 = 0;
    static inline u64 fault_recoveries = 0;
    using Fn = void (*)(GuestState*, u8*, const u8*);
    Fn entry = nullptr;
    PVOID handler = nullptr;
    explicit FaultGuard(const CodeArena& a) : CodeGenerator(4096, Xbyak::AutoGrow) {
        using namespace Xbyak::util;
        for (const Xbyak::Reg64& r : {rbx, rbp, rsi, rdi, r12, r13, r14, r15}) push(r);
        sub(rsp, 200);
        for (int k = 0; k < 10; ++k) movups(ptr[rsp + 32 + 16 * k], Xbyak::Xmm(6 + k));
        mov(rax, reinterpret_cast<u64>(&saved_rsp));
        mov(ptr[rax], rsp);
        call(r8);
        Xbyak::Label out;
        L(out);
        for (int k = 0; k < 10; ++k) movups(Xbyak::Xmm(6 + k), ptr[rsp + 32 + 16 * k]);
        add(rsp, 200);
        for (const Xbyak::Reg64& r : {r15, r14, r13, r12, rdi, rsi, rbp, rbx}) pop(r);
        ret();
        ready(Xbyak::CodeGenerator::PROTECT_RWE);
        entry = getCode<Fn>();
        resume = out.getAddress();
        arena = &a;
        handler = AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS* e) -> LONG {
            if (!active || e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
                !arena->Contains(e->ExceptionRecord->ExceptionAddress)) {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            uintptr_t code_base = 0;
            NxCpu::Aot::Fault::Site site;
            if (FindFaultSite(static_cast<uintptr_t>(e->ContextRecord->Rip), code_base, site) &&
                NxCpu::Aot::Fault::Emulate(*e->ContextRecord, site, code_base)) {
                ++fault_recoveries;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            faulted = true;
            fault_rip = e->ContextRecord->Rip;
            fault_addr = e->ExceptionRecord->NumberParameters >= 2 ? e->ExceptionRecord->ExceptionInformation[1] : 0;
            fault_r14 = e->ContextRecord->R14;
            fault_r15 = e->ContextRecord->R15;
            e->ContextRecord->Rsp = saved_rsp;
            e->ContextRecord->Rip = reinterpret_cast<DWORD64>(resume);
            return EXCEPTION_CONTINUE_EXECUTION;
        });
    }
    ~FaultGuard() {
        if (handler) RemoveVectoredExceptionHandler(handler);
    }
    // false: the code faulted
    bool Run(const u8* fn, GuestState* st, u8* membase) {
        faulted = false;
        active = true;
        entry(st, membase, fn);
        active = false;
        return !faulted;
    }
};
#endif
const std::vector<u32>* g_fuzz_seq = nullptr;  // printed by the crash handler
std::vector<u32> g_fuzz_fixed;                 // --seq

int RunFuzz(GuestMemory& mem, CodeArena& arena, Backend& be, u64 count, u64 seed, int len, const std::string& only, bool minimize,
            const std::vector<u32>& pool_in, bool slices = false) {
    using Dynarmic::OptimizationFlag;
    const std::vector<FuzzPattern> pats = FuzzPatterns(only);
    if (pats.empty()) {
        std::fprintf(stderr, "no instruction patterns\n");
        return 1;
    }
    FuzzEnv env;
    env.mem = &mem;
    Dynarmic::ExclusiveMonitor monitor{1};
    u64 tpidrro = kTls, tpidr = 0;
    Dynarmic::A64::UserConfig config;
    config.callbacks = &env;
    config.processor_id = 0;
    config.global_monitor = &monitor;
    config.tpidrro_el0 = &tpidrro;
    config.tpidr_el0 = &tpidr;
    config.dczid_el0 = 4;
    config.ctr_el0 = 0x8444c004;
    config.cntfrq_el0 = 19200000;
    config.define_unpredictable_behaviour = true;
    config.wall_clock_cntpct = true;
    config.enable_cycle_counting = false;
    config.code_cache_size = 64u * 1024 * 1024;
    config.unsafe_optimizations = true;  // same flags as the reference runner
    config.optimizations |= OptimizationFlag::Unsafe_UnfuseFMA;
    config.optimizations |= OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
    // Do not drop dead loads in the reference: otherwise an unmapped dead load across a folded
    // branch is skipped by Dynarmic but faults in backends that split basic blocks.
    config.optimizations &= ~OptimizationFlag::GetSetElimination;
    Dynarmic::A64::Jit jit{config};
    env.jit = &jit;

    std::mt19937_64 rng(seed);
    std::vector<u8> data_init(kFuzzWindow), stack_init(kFuzzWindow);
    const size_t arena_mark = arena.Mark();
    const CodeReader read = [&](u64 pc) -> std::optional<u32> { return mem.Read32(pc); };

    // Fill registers: data window pointers, small values, random bits, FP specials
    struct Init {
        GuestState st;
    };
    const auto make_state = [&](GuestState& st) {
        std::memset(&st, 0, sizeof(st));
        st.pc = kDriver;
        st.sp = kFuzzStack + kFuzzWindow / 2 + 16 * (rng() % 64);
        for (int i = 0; i < 31; ++i) {
            switch (rng() % 4) {
            case 0:
            case 1: st.x[i] = kFuzzData + 0x1000 + (rng() % (kFuzzWindow - 0x2000)); break;
            case 2: st.x[i] = rng() % 256; break;
            default: st.x[i] = rng(); break;
            }
        }
        if (slices && (rng() & 1)) {
            st.x[29] = st.sp + 16 * (rng() % 16);
        }
        static const u64 fp64[] = {0, 0x8000000000000000ull, 0x3FF0000000000000ull, 0x7FF0000000000000ull, 0x7FF8000000000001ull,
                                   0x7FF4000000000000ull, 0x0000000000000001ull, 0xC00921FB54442D18ull};
        static const u32 fp32[] = {0, 0x80000000u, 0x3F800000u, 0x7F800000u, 0x7FC00001u, 0x7FA00000u, 0x00000001u, 0xC0490FDBu};
        for (int i = 0; i < 32; ++i) {
            for (int h = 0; h < 2; ++h) {
                switch (rng() % 4) {
                case 0: st.v[i][h] = fp64[rng() % 8]; break;
                case 1: st.v[i][h] = (u64{fp32[rng() % 8]} << 32) | fp32[rng() % 8]; break;
                default: st.v[i][h] = rng(); break;
                }
            }
        }
        st.nzcv = static_cast<u32>(rng() % 16) << 28;
        st.tpidrro = kTls;
        st.excl_addr = ~u64{0};
        st.write_track_map = reinterpret_cast<u64>(mem.write_track.data());
        st.wt_l2_offset = kWriteTrackL2;
        st.wt_l1_offset = kWriteTrackL1;
        st.wt_pages = kPages;
        st.mark_page = &MarkPage;
        st.nan_fixup = &NanFixup;
        st.mem_fallback = reinterpret_cast<u64>(&SpikeMemFallback);
        st.crc32_ieee_table = NxCpu::Aot::AotCrc32IeeeTable();
        st.hle_math_table = NxCpu::Aot::AotHleMathTable();
        if (const char* fz_env = std::getenv("C20_FUZZ_FPCR"); fz_env && *fz_env) {
            st.fpcr = static_cast<u32>(std::strtoul(fz_env, nullptr, 0));
        }
    };
    const auto fill_memory = [&] {
        std::memcpy(mem.base + kFuzzData, data_init.data(), kFuzzWindow);
        std::memcpy(mem.base + kFuzzStack, stack_init.data(), kFuzzWindow);
    };
    // Write the driver: bl fuzz; svc
    mem.Write32(kDriver, Bl(kDriver, kFuzzCode));
    mem.Write32(kDriver + 4, 0xD4000001u);

    // Returns "" when identical, "skip:<why>" when the sequence is not usable, else the difference
    const auto run_one = [&](const std::vector<u32>& seq, const GuestState& init) -> std::string {
        for (size_t i = 0; i < seq.size(); ++i) {
            mem.Write32(kFuzzCode + 4 * i, seq[i]);
        }
        mem.Write32(kFuzzCode + 4 * seq.size(), 0xD4000001u);
        // Reference
        fill_memory();
        jit.ClearCache();
        env.error.clear();
        env.svc = false;
        for (size_t i = 0; i < 31; ++i) {
            jit.SetRegister(i, init.x[i]);
        }
        jit.SetSP(init.sp);
        jit.SetPC(init.pc);
        jit.SetPstate(init.nzcv);
        for (size_t i = 0; i < 32; ++i) {
            jit.SetVector(i, {init.v[i][0], init.v[i][1]});
        }
        jit.SetFpcr(init.fpcr);
        jit.SetFpsr(0);
        g_active_fpcr = init.fpcr;
        jit.ClearExclusiveState();
        const bool trace = std::getenv("C20_FUZZ_TRACE") != nullptr;
        if (trace) std::fprintf(stderr, "  reference\n");
        jit.Run();
        if (trace) std::fprintf(stderr, "  reference done: %s\n", env.error.c_str());
        if (!env.error.empty()) {
            return "skip:" + env.error;
        }
        if (!env.svc) {
            return "skip:no svc";
        }
        GuestState ref = init;
        for (size_t i = 0; i < 31; ++i) {
            ref.x[i] = jit.GetRegister(i);
        }
        ref.sp = jit.GetSP();
        ref.nzcv = jit.GetPstate() & 0xF0000000;
        for (size_t i = 0; i < 32; ++i) {
            const Dynarmic::A64::Vector v = jit.GetVector(i);
            ref.v[i][0] = v[0];
            ref.v[i][1] = v[1];
        }
        std::vector<u8> ref_data(mem.base + kFuzzData, mem.base + kFuzzData + kFuzzWindow);
        std::vector<u8> ref_stack(mem.base + kFuzzStack, mem.base + kFuzzStack + kFuzzWindow);

        // Backend
        arena.Rewind(arena_mark);
        ClearFaultSites();
        SlotTable slots;
        const auto is_start = [](u64 pc) { return pc == kDriver || pc == kFuzzCode; };
        FunctionIR fd = BuildFunction(kDriver, 0, read, slots, is_start);
        FunctionIR ff = BuildFunction(kFuzzCode, 0, read, slots, is_start);
        if (!ff.error.empty()) {
            return "skip:front " + ff.error;
        }
        if (std::getenv("C20_FUZZ_IR")) {
            for (size_t b = 0; b < ff.blocks.size(); ++b) {
                const BlockRec& br = ff.blocks[b];
                std::printf("block %zu pc %llx kind %u insts %u..%u\n", b, (unsigned long long)br.pc, br.kind, br.first_inst, br.first_inst + br.num_insts);
                for (u32 k = br.first_inst; k < br.first_inst + br.num_insts; ++k) {
                    const InstRec& ir = ff.insts[k];
                    std::printf("  %%%u = %s", k, OpcodeName(ir.opcode).c_str());
                    for (int a = 0; a < ir.nargs; ++a) {
                        if (ir.args[a].kind == 1) std::printf(" %%%u", ir.args[a].ref);
                        else std::printf(" #%llx", (unsigned long long)ir.args[a].imm);
                    }
                    std::printf("\n");
                }
            }
        }
        Runtime rt;
        const u64 missing_fn = be.MissingStub() ? reinterpret_cast<u64>(be.MissingStub()) : reinterpret_cast<u64>(&MissingSlot);
        rt.slots.assign(slots.pcs.size(), missing_fn);
        for (const FunctionIR* fn : {&fd, &ff}) {
            CompiledCode cc;
            if (std::string e = be.Compile(*fn, cc); !e.empty()) {
                return "skip:" + e;
            }
            rt.Register(fn->entry, cc.code);
        }
        for (size_t i = 0; i < slots.pcs.size(); ++i) {
            if (const std::map<u64, const u8*>::iterator it = rt.entries.find(slots.pcs[i]); it != rt.entries.end()) {
                rt.slots[i] = reinterpret_cast<u64>(it->second);
            }
        }
        arena.SyncSlots(rt.slots);
        fill_memory();
        std::fill(mem.write_track.begin(), mem.write_track.end(), u8{0});
        GuestState st = init;
        st.fast_table = rt.dispatch.FastTable();
        g_fuzz_seq = &seq;
        if (trace) std::fprintf(stderr, "  backend\n");
#ifdef _WIN32
        static FaultGuard guard{arena};
        static const bool fault_pages = [] {
            const char* e = std::getenv("C20_FAULT_PAGES");
            return e && e[0] == '1';
        }();
        DWORD prot_old = 0;
        g_fault_membase = mem.base;
        static_assert(kFuzzData == kFaultWindowA && kFuzzStack == kFaultWindowB && kFuzzWindow == kFaultWindowSize);
        g_fault_pages_on = fault_pages;
        if (fault_pages) {
            VirtualProtect(mem.base + kFuzzData, kFuzzWindow, PAGE_NOACCESS, &prot_old);
            VirtualProtect(mem.base + kFuzzStack, kFuzzWindow, PAGE_NOACCESS, &prot_old);
        }
        const bool ran_ok = guard.Run(rt.entries.at(kDriver), &st, mem.base);
        if (fault_pages) {
            VirtualProtect(mem.base + kFuzzData, kFuzzWindow, PAGE_READWRITE, &prot_old);
            VirtualProtect(mem.base + kFuzzStack, kFuzzWindow, PAGE_READWRITE, &prot_old);
        }
#else
        reinterpret_cast<CompiledFn>(rt.entries.at(kDriver))(&st, mem.base);
#endif
        g_fuzz_seq = nullptr;
#ifdef _WIN32
        if (!ran_ok) {
            char fbuf[160];
            std::snprintf(fbuf, sizeof(fbuf), "backend fault (rip=%p off=%lld va=%llx)",
                          reinterpret_cast<void*>(FaultGuard::fault_rip),
                          static_cast<long long>(FaultGuard::fault_rip - reinterpret_cast<u64>(rt.entries.at(kFuzzCode))),
                          static_cast<unsigned long long>(FaultGuard::fault_addr - FaultGuard::fault_r14));
            return fbuf;
        }
#endif
        std::string diff;
        if (st.exit != ExitSvc) {
            diff = "exit " + std::to_string(st.exit);
        } else if (std::string d = CompareStates(ref, st); !d.empty()) {
            diff = d;
        } else {
            for (int w = 0; w < 2 && diff.empty(); ++w) {
                const u64 base = w ? kFuzzStack : kFuzzData;
                const std::vector<u8>& r = w ? ref_stack : ref_data;
                const std::vector<u8>& before = w ? stack_init : data_init;
                for (u64 off = 0; off < kFuzzWindow; ++off) {
                    if (mem.base[base + off] != r[off]) {
                        char buf[64];
                        std::snprintf(buf, sizeof(buf), "memory %llx", (unsigned long long)(base + off));
                        diff = buf;
                        break;
                    }
                }
                for (u64 page = 0; diff.empty() && page < kFuzzWindow / 4096; ++page) {
                    const u64 pg = (base >> 12) + page;
                    const bool changed = std::memcmp(r.data() + page * 4096, before.data() + page * 4096, 4096) != 0;
                    const bool marked = mem.write_track[pg] && mem.write_track[kWriteTrackL2 + (pg >> 9)] && mem.write_track[kWriteTrackL1 + (pg >> 18)];
                    if (changed && !marked) {
                        char buf[64];
                        std::snprintf(buf, sizeof(buf), "write track page %llx not marked", (unsigned long long)pg);
                        diff = buf;
                    }
                }
            }
        }
        return diff;
    };

    const auto name_of = [&](u32 inst) -> std::string {
        for (const FuzzPattern& p : pats) {
            if ((inst & p.mask) == p.expected) {
                return p.fn;
            }
        }
        return "?";
    };

    if (!g_fuzz_fixed.empty()) {  // --seq: one given sequence, states from the seed
        u64 bad = 0, skipped = 0;
        for (u64 iter = 0; iter < count; ++iter) {
            for (u64 b = 0; b < kFuzzWindow; b += 8) {
                const u64 r1 = rng(), r2 = rng();
                std::memcpy(&data_init[b], &r1, 8);
                std::memcpy(&stack_init[b], &r2, 8);
            }
            GuestState init;
            make_state(init);
            const std::string r = run_one(g_fuzz_fixed, init);
            if (r.rfind("skip:", 0) == 0) {
                if (!skipped++) std::printf("first skip: %s\n", r.c_str());
            } else if (!r.empty()) {
                ++bad;
                if (bad <= 5) std::printf("iter %llu: %s\n", (unsigned long long)iter, r.c_str());
            }
        }
        std::printf("sequence: %llu runs, %llu skipped, %llu not identical\n",
                    (unsigned long long)(count - skipped), (unsigned long long)skipped, (unsigned long long)bad);
        return bad ? 3 : (skipped == count ? 2 : 0);
    }
    std::map<std::string, u64> skips;
    std::map<std::string, u64> fail_by_inst;
    std::set<std::string> printed;  // one example per minimized instruction list
    u64 ran = 0, failed = 0;
    // Pool of real instructions (from the hot functions): keep the ones the patterns allow
    std::vector<std::pair<u32, size_t>> pool;
    std::vector<int> pool_pat_idx;
    if (slices) {
        pool_pat_idx.assign(pool_in.size(), -1);
    }
    for (size_t idx = 0; idx < pool_in.size(); ++idx) {
        const u32 inst = pool_in[idx];
        for (size_t k = 0; k < pats.size(); ++k) {
            if ((inst & pats[k].mask) == pats[k].expected) {
                if (slices) pool_pat_idx[idx] = static_cast<int>(k);
                else pool.emplace_back(inst, k);
                break;
            }
        }
    }
    if (!pool_in.empty()) {
        std::printf("instruction pool: %zu of %zu instructions%s\n",
                    slices ? pool_in.size() : pool.size(), pool_in.size(),
                    slices ? " (contiguous slices)" : "");
    }
    std::vector<u32> seq;
    for (u64 iter = 0; iter < count; ++iter) {
        for (u64 b = 0; b < kFuzzWindow; b += 8) {
            const u64 r1 = rng(), r2 = rng();
            std::memcpy(&data_init[b], &r1, 8);
            std::memcpy(&stack_init[b], &r2, 8);
        }
        seq.clear();
        if (slices && pool_in.size() > 8) {
            const int n = std::min<int>(static_cast<int>(pool_in.size()), std::max(8, len));
            const size_t start = rng() % (pool_in.size() - static_cast<size_t>(n) + 1);
            for (int i = 0; i < n; ++i) {
                const int pk = pool_pat_idx[start + static_cast<size_t>(i)];
                if (pk < 0) {
                    seq.push_back(0xD503201Fu);  // NOP for calls/sys/unsupported in slice
                    continue;
                }
                u32 inst = pool_in[start + static_cast<size_t>(i)];
                const FuzzPattern& p = pats[static_cast<size_t>(pk)];
                if (FuzzIsBranch(p.fn)) {
                    inst = FuzzForwardBranch(p.fn, inst, 1 + static_cast<u32>(rng() % (n - i)));
                }
                seq.push_back(inst);
            }
        } else {
            const int n = 1 + static_cast<int>(rng() % len);
            for (int i = 0; i < n; ++i) {
                const size_t pick = pool.empty() ? 0 : rng() % pool.size();
                const FuzzPattern& p = pool.empty() ? pats[rng() % pats.size()] : pats[pool[pick].second];
                u32 inst = pool.empty() ? (static_cast<u32>(rng()) & ~p.mask) | p.expected : pool[pick].first;
                if (FuzzIsBranch(p.fn)) {
                    inst = FuzzForwardBranch(p.fn, inst, 1 + static_cast<u32>(rng() % (n - i)));
                }
                seq.push_back(inst);
            }
        }
        GuestState init;
        make_state(init);
        if (std::getenv("C20_FUZZ_TRACE")) {
            std::fprintf(stderr, "iter %llu:", (unsigned long long)iter);
            for (u32 inst : seq) std::fprintf(stderr, " %08x", inst);
            std::fprintf(stderr, "\n");
        }
        const std::string r = run_one(seq, init);
        if (r.rfind("skip:", 0) == 0) {
            std::string why = r.substr(5);
            if (why.size() > 60) why.resize(60);
            skips[why]++;
            continue;
        }
        ++ran;
        if (r.empty()) {
            continue;
        }
        ++failed;
        // Minimize: replace instructions by NOP while the difference stays
        std::vector<u32> m = seq;
        if (minimize) {
            for (size_t i = 0; i < m.size(); ++i) {
                if (m[i] == 0xD503201Fu) continue;
                const u32 keep = m[i];
                m[i] = 0xD503201Fu;
                const std::string again = run_one(m, init);
                if (again.empty() || again.rfind("skip:", 0) == 0) {
                    m[i] = keep;
                }
            }
        }
        std::string names;
        for (u32 inst : m) {
            if (inst != 0xD503201Fu) {
                names += name_of(inst) + " ";
                fail_by_inst[name_of(inst)]++;
            }
        }
        if (printed.insert(names).second && printed.size() <= 300) {
            std::printf("FAIL iter %llu: %s\n  --seed-state %llu --seq ", (unsigned long long)iter, run_one(m, init).c_str(), (unsigned long long)iter);
            for (size_t q = 0; q < m.size(); ++q) std::printf("%s%08x", q ? "," : "", m[q]);
            std::printf("\n  ");
            for (u32 inst : m) {
                if (inst != 0xD503201Fu) {
                    std::printf("%08x %s  ", inst, name_of(inst).c_str());
                }
            }
            std::printf("\n");
        }
    }
    std::printf("fuzz %s: %llu sequences, %llu ran, %llu failed (seed %llu, len %d)\n", be.Name(), (unsigned long long)count,
                (unsigned long long)ran, (unsigned long long)failed, (unsigned long long)seed, len);
#ifdef _WIN32
    if (FaultGuard::fault_recoveries != 0) {
        std::printf("  faults recovered through the fault table: %llu\n", (unsigned long long)FaultGuard::fault_recoveries);
    }
#endif
    std::vector<std::pair<u64, std::string>> sk;
    for (const auto& [k, v] : skips) sk.emplace_back(v, k);
    std::sort(sk.rbegin(), sk.rend());
    for (size_t i = 0; i < sk.size() && i < 20; ++i) {
        std::printf("  skip %6llu  %s\n", (unsigned long long)sk[i].first, sk[i].second.c_str());
    }
    std::vector<std::pair<u64, std::string>> fi;
    for (const auto& [k, v] : fail_by_inst) fi.emplace_back(v, k);
    std::sort(fi.rbegin(), fi.rend());
    for (size_t i = 0; i < fi.size() && i < 200; ++i) {
        std::printf("  in failures %5llu  %s\n", (unsigned long long)fi[i].first, fi[i].second.c_str());
    }
    return failed ? 3 : 0;
}
// ---- Axis 3: Native NVN CommandBufferBindVertexStreamState (0x8463fca0) prototype ---------
// Preserves the exact Maxwell pushbuffer wire format and write-tracking semantics.
// Never hardcoded in production; lives only in the spike for word-for-word verification and timing.
static inline void MarkGuestRange(GuestState* st, u64 addr, u64 len) {
    if (!len || !st->write_track_map) return;
    u8* wt = reinterpret_cast<u8*>(st->write_track_map);
    const u64 p0 = addr >> 12;
    const u64 p1 = (addr + len - 1) >> 12;
    for (u64 p = p0; p <= p1; ++p) {
        if (wt[p] == 0) {
            MarkPage(st, p);
        }
    }
}

// Pure Maxwell word generator (no bounds/write-track checks): measures the theoretical kernel floor.
static inline u64 NvnBindVertexStreamsKernel(u8* membase, u64 cur, s32 count, u64 streams_va) {
    u32* out = reinterpret_cast<u32*>(membase + cur);
    if (count >= 1) {
        const u32* in = reinterpret_cast<const u32*>(membase + streams_va);
        const u32 n = static_cast<u32>(count);
        for (u32 i = 0; i < n; ++i) {
            const u32 stride = in[i * 2];
            const u32 divisor = in[i * 2 + 1];
            const u32 reg_1c00 = 0x1c00u + i * 0x10u;
            const u32 w0 = 0x90000000u | ((stride & 0xFFFu) << 16) | (reg_1c00 >> 2);
            const u32 reg_620 = (0x620u + i) & 0x3FFFFFFFu;
            out[0] = w0;
            if (divisor == 0) {
                out[1] = 0x80000000u | reg_620;
                out += 2;
            } else {
                out[1] = 0x80010000u | reg_620;
                out[2] = 0x20010000u | ((reg_1c00 + 0xcu) >> 2);
                out[3] = divisor;
                out += 4;
            }
        }
    }
    const u32 start_j = count > 0 ? static_cast<u32>(count) : 0u;
    for (u32 j = start_j; j < 16u; ++j) {
        const u32 reg_1c00 = 0x1c00u + j * 0x10u;
        *out++ = 0x80000000u | ((reg_1c00 >> 2) & 0x3FFFFFFFu);
    }
    return static_cast<u64>(reinterpret_cast<u8*>(out) - membase);
}

// Full wrapper with overflow guard, guest-memory bounds check, write-track marking, and fallback signal.
static bool NvnBindVertexStreamsFull(GuestState* st, u8* membase, u64 cmdbuf_va, s32 count, u64 streams_va) {
    u64 cur = 0, end = 0;
    std::memcpy(&cur, membase + cmdbuf_va, 8);
    std::memcpy(&end, membase + cmdbuf_va + 8, 8);
    const u64 need = count > 16 ? static_cast<u64>(count) * 16ull : 0x100ull;
    if (count > 64 || cur + need < cur || cur + need > end) {
        return false;  // fallback to guest routine (0x8460b2c8 command buffer flush/grow)
    }
    const u64 new_cur = NvnBindVertexStreamsKernel(membase, cur, count, streams_va);
    std::memcpy(membase + cmdbuf_va, &new_cur, 8);
    MarkGuestRange(st, cur, new_cur - cur);
    MarkGuestRange(st, cmdbuf_va, 8);
    return true;
}

int RunNvnProto(GuestMemory& mem, CodeArena& arena, const CodeReader& read, const FunctionTable& table,
                Backend& own_be, int reps) {
    DynarmicRunner dyn{mem};
    std::mt19937_64 rng(0x4E564E31ull);

    // 1. Differential word-for-word verification against Dynarmic across 200 random cases
    constexpr int kCases = 200;
    int fallbacks = 0;
    for (int tc = 0; tc < kCases; ++tc) {
        mem.Restore();
        Heap h;
        const u64 cmdbuf = h.Alloc(0x40);
        const bool tight = (tc % 20 == 19);
        const u64 buf_size = tight ? 0x80 : 0x4000;
        const u64 buffer = h.Alloc(buf_size, 4096) + (tc % 7) * 0x3f0;  // cross 4KB pages
        const s32 count = (tc % 25 == 0) ? -1 :
                          (tc % 25 == 1) ? 0 :
                          (tc % 25 == 2) ? 16 :
                          (tc % 25 == 3) ? 32 :
                          static_cast<s32>(rng() % 17);
        const u64 entries = h.Alloc(std::max<u64>(64, static_cast<u64>(std::max(count, 0)) * 8));
        mem.Write64(cmdbuf + 0, buffer);
        mem.Write64(cmdbuf + 8, buffer + (tight ? 0x80 : 0x1000));
        mem.base[cmdbuf + 0x16] = 0;
        for (int i = 0; i < std::max(count, 0); ++i) {
            mem.Write32(entries + i * 8, static_cast<u32>(rng()));  // includes high bits > 0xfff
            mem.Write32(entries + i * 8 + 4, (rng() % 3 == 0) ? 0u : static_cast<u32>(rng()));
        }
        TestCase t;
        t.name = "nvn_check";
        t.entry = 0x8463fca0;
        t.args = {cmdbuf, static_cast<u64>(static_cast<u32>(count)), entries, buffer};
        WriteDriver(mem, t);
        const std::vector<std::vector<u8>> clean = mem.Capture();

        // Reference: Dynarmic
        if (tight) {
            // Confirm wrapper triggers fallback cleanly without touching memory
            GuestState st{};
            InitState(st, t, 1, mem);
            const bool handled = NvnBindVertexStreamsFull(&st, mem.base, cmdbuf, count, entries);
            if (handled) {
                std::fprintf(stderr, "nvn-proto FAIL case %d: tight buffer did not trigger fallback\n", tc);
                return 1;
            }
            ++fallbacks;
            continue;
        }
        GuestState ref{};
        InitState(ref, t, 1, mem);
        std::memset(mem.write_track.data(), 0, mem.write_track.size());
        dyn.ClearCache();
        if (const std::string e = dyn.Run(ref); !e.empty()) {
            std::fprintf(stderr, "nvn-proto dynarmic failed case %d: %s\n", tc, e.c_str());
            return 1;
        }
        u64 ref_cur = 0;
        std::memcpy(&ref_cur, mem.base + cmdbuf, 8);
        const u64 written_bytes = ref_cur - buffer;
        std::vector<u8> ref_words(written_bytes);
        std::memcpy(ref_words.data(), mem.base + buffer, written_bytes);

        // Restore clean memory & run native wrapper
        for (size_t i = 0; i < mem.regions.size(); ++i) {
            std::memcpy(mem.base + mem.regions[i].base, clean[i].data(), clean[i].size());
        }
        std::memset(mem.write_track.data(), 0, mem.write_track.size());
        GuestState st{};
        InitState(st, t, 1, mem);
        if (!NvnBindVertexStreamsFull(&st, mem.base, cmdbuf, count, entries)) {
            std::fprintf(stderr, "nvn-proto FAIL case %d (count=%d): unexpected fallback\n", tc, count);
            return 1;
        }
        u64 got_cur = 0;
        std::memcpy(&got_cur, mem.base + cmdbuf, 8);
        if (got_cur != ref_cur) {
            std::fprintf(stderr, "nvn-proto FAIL case %d (count=%d): cur %llx != ref %llx\n",
                         tc, count, (unsigned long long)got_cur, (unsigned long long)ref_cur);
            return 1;
        }
        if (std::memcmp(mem.base + buffer, ref_words.data(), written_bytes) != 0) {
            for (u64 off = 0; off < written_bytes; off += 4) {
                u32 gw = 0, rw = 0;
                std::memcpy(&gw, mem.base + buffer + off, 4);
                std::memcpy(&rw, ref_words.data() + off, 4);
                if (gw != rw) {
                    std::fprintf(stderr, "nvn-proto FAIL case %d (count=%d) word +%llu: got %08x != ref %08x\n",
                                 tc, count, (unsigned long long)off, gw, rw);
                    return 1;
                }
            }
        }
        // Verify write_track marked all written pages
        for (u64 p = buffer >> 12; p <= (got_cur - 1) >> 12; ++p) {
            if (mem.write_track[p] == 0) {
                std::fprintf(stderr, "nvn-proto FAIL case %d: page %llx not marked dirty\n", tc, (unsigned long long)p);
                return 1;
            }
        }
    }
    std::printf("nvn-proto differential check: %d/%d identical (%d overflow fallbacks verified)\n",
                kCases, kCases, fallbacks);

    // 2. Benchmark Dynarmic vs AOT (own safe) vs Native full wrapper vs Native kernel-only
    for (s32 streams : {16, 32}) {
        mem.Restore();
        Heap h;
        const u64 cmdbuf = h.Alloc(0x40);
        const u64 buffer = h.Alloc(0x10000);
        const u64 entries = h.Alloc(static_cast<u64>(streams) * 8);
        mem.Write64(cmdbuf + 0, buffer);
        mem.Write64(cmdbuf + 8, buffer + 0x10000);
        for (s32 i = 0; i < streams; ++i) {
            mem.Write32(entries + i * 8, 0x100u + static_cast<u32>(i) * 3u);
            mem.Write32(entries + i * 8 + 4, (i % 3) ? (0x2000u + static_cast<u32>(i)) : 0u);
        }
        TestCase t;
        t.name = streams == 16 ? "nvn_16" : "nvn_32";
        t.entry = 0x8463fca0;
        t.iterations = 200000;
        t.args = {cmdbuf, static_cast<u64>(streams), entries, buffer};
        t.prologue = {StrX(23, 20, 0)};
        WriteDriver(mem, t);
        const std::vector<std::vector<u8>> clean = mem.Capture();
        const auto restore = [&] {
            for (size_t i = 0; i < mem.regions.size(); ++i) {
                std::memcpy(mem.base + mem.regions[i].base, clean[i].data(), clean[i].size());
            }
        };

        // Dynarmic
        dyn.ClearCache();
        double best_dyn = 1e30;
        for (int r = 0; r < reps; ++r) {
            restore();
            GuestState st{};
            InitState(st, t, t.iterations, mem);
            const double t0 = Now();
            dyn.Run(st);
            best_dyn = std::min(best_dyn, Now() - t0);
        }
        const double ns_dyn = best_dyn * 1e9 / static_cast<double>(t.iterations);

        // AOT (own)
        SlotTable slots;
        const size_t mark = arena.Mark();
        FunctionIR fn_drv = BuildFunction(kDriver, 0, read, slots, [&](u64 pc) { return table.IsStart(pc); });
        FunctionIR fn_nvn = BuildFunction(t.entry, 0, read, slots, [&](u64 pc) { return table.IsStart(pc); });
        CompiledCode cc_drv, cc_nvn;
        own_be.Compile(fn_drv, cc_drv);
        own_be.Compile(fn_nvn, cc_nvn);
        Runtime rt;
        const u64 missing_fn = own_be.MissingStub() ? reinterpret_cast<u64>(own_be.MissingStub()) : reinterpret_cast<u64>(&MissingSlot);
        rt.slots.assign(slots.pcs.size(), missing_fn);
        rt.Register(kDriver, cc_drv.code);
        rt.Register(t.entry, cc_nvn.code);
        for (size_t i = 0; i < slots.pcs.size(); ++i) {
            std::map<u64, const u8*>::iterator it = rt.entries.find(slots.pcs[i]);
            if (it != rt.entries.end()) {
                rt.slots[i] = reinterpret_cast<u64>(it->second);
            }
        }
        arena.SyncSlots(rt.slots);
        double best_aot = 1e30;
        for (int r = 0; r < reps; ++r) {
            restore();
            GuestState st{};
            InitState(st, t, t.iterations, mem);
            st.fast_table = rt.dispatch.FastTable();
            const double t0 = Now();
            reinterpret_cast<void (*)(GuestState*, u8*)>(cc_drv.code)(&st, mem.base);
            best_aot = std::min(best_aot, Now() - t0);
        }
        arena.Rewind(mark);
        const double ns_aot = best_aot * 1e9 / static_cast<double>(t.iterations);

        // Native full wrapper (hot write-track + bounds + guest pointer)
        double best_full = 1e30;
        volatile u64 sink = 0;
        for (int r = 0; r < reps; ++r) {
            restore();
            GuestState st{};
            InitState(st, t, t.iterations, mem);
            std::memset(mem.write_track.data(), 1, mem.write_track.size());  // steady-state dirty pages
            const double t0 = Now();
            for (u64 it = 0; it < t.iterations; ++it) {
                std::memcpy(mem.base + cmdbuf, &buffer, 8);
                NvnBindVertexStreamsFull(&st, mem.base, cmdbuf, streams, entries);
            }
            best_full = std::min(best_full, Now() - t0);
            u64 tmp_cur = 0;
            std::memcpy(&tmp_cur, mem.base + cmdbuf, 8);
            sink = tmp_cur;
        }
        const double ns_full = best_full * 1e9 / static_cast<double>(t.iterations);

        // Native kernel only (no bounds, no write-track, no fallback)
        double best_kern = 1e30;
        for (int r = 0; r < reps; ++r) {
            restore();
            const double t0 = Now();
            u64 last = 0;
            for (u64 it = 0; it < t.iterations; ++it) {
                last = NvnBindVertexStreamsKernel(mem.base, buffer, streams, entries);
            }
            best_kern = std::min(best_kern, Now() - t0);
            sink = last;
        }
        const double ns_kern = best_kern * 1e9 / static_cast<double>(t.iterations);
        (void)sink;

        std::printf("  %-8s dynarmic %6.1f ns | aot-own %5.1f ns (%.2fx) | native-full %5.1f ns (%.2fx vs dyn, %.2fx vs aot) | native-kernel %4.1f ns (%.2fx vs dyn)\n",
                    t.name.c_str(), ns_dyn, ns_aot, ns_dyn / ns_aot, ns_full, ns_dyn / ns_full, ns_aot / ns_full,
                    ns_kern, ns_dyn / ns_kern);
    }
    return 0;
}
}  // namespace
}  // namespace C20

int main(int argc, char** argv) {
    using namespace C20;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* e) -> LONG {
        const CONTEXT* c = e->ContextRecord;
        std::fprintf(stderr, "crash %08lx at %p rsp %llx rax %llx rcx %llx rdx %llx r14 %llx r15 %llx\n", e->ExceptionRecord->ExceptionCode,
                     e->ExceptionRecord->ExceptionAddress, c->Rsp, c->Rax, c->Rcx, c->Rdx, c->R14, c->R15);
        if (C20::g_fuzz_seq) {
            std::fprintf(stderr, "  fuzz sequence:");
            for (C20::u32 inst : *C20::g_fuzz_seq) {
                std::fprintf(stderr, " %08x", inst);
            }
            std::fprintf(stderr, "\n");
        }
        HANDLE proc = GetCurrentProcess();
        SymInitialize(proc, nullptr, TRUE);
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256] = {};
        SYMBOL_INFO* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        const DWORD64 addr = reinterpret_cast<DWORD64>(e->ExceptionRecord->ExceptionAddress);
        if (SymFromAddr(proc, addr, &disp, sym)) {
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof(line);
            DWORD ld = 0;
            const bool has_line = SymGetLineFromAddr64(proc, addr, &ld, &line) != 0;
            std::fprintf(stderr, "  in %s+0x%llx %s:%lu\n", sym->Name, (unsigned long long)disp, has_line ? line.FileName : "?",
                         has_line ? line.LineNumber : 0ul);
        }
        return EXCEPTION_EXECUTE_HANDLER;
    });
#endif
    if (argc < 2) {
        std::fprintf(stderr, "usage: c20-spike <dump dir> [--iters-scale X] [--only name] [--ir] [--csv file] [--reps N]\n");
        return 2;
    }
    const std::string dump = argv[1];
    std::string only, csv_path, corpus_path, fuzz_only, fuzz_backend = "own";
    u64 fuzz_count = 0, fuzz_seed = 1;
    int fuzz_len = 12;
    bool fuzz_minimize = true;
    bool fuzz_pool = false;
    bool fuzz_slices = false;
    bool massive_fuzz = false;
    MassiveFuzzConfig massive_cfg;
    bool dump_ir = false;
    bool full_closure = false;  // also compile direct callees the test does not reach
    bool run_recomp = false;    // also benchmark own-recomp (HW-WT + Fast-NaN + AAPCS64 + HLE memcpy + global alloc)
    bool run_nvn_proto = false; // Axis 3: verify & benchmark native NVN BindVertexStreamState prototype
    double scale = 1.0;
    int reps = 5;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--only" && i + 1 < argc) {
            only = argv[++i];
        } else if (a == "--closure") {
            full_closure = true;
        } else if (a == "--recomp") {
            run_recomp = true;
        } else if (a == "--nvn-proto") {
            run_nvn_proto = true;
        } else if (a == "--ir") {
            dump_ir = true;
        } else if (a == "--csv" && i + 1 < argc) {
            csv_path = argv[++i];
        } else if (a == "--iters-scale" && i + 1 < argc) {
            scale = std::atof(argv[++i]);
        } else if (a == "--reps" && i + 1 < argc) {
            reps = std::atoi(argv[++i]);
        } else if (a == "--corpus" && i + 1 < argc) {
            corpus_path = argv[++i];
        } else if (a == "--fuzz" && i + 1 < argc) {
            fuzz_count = std::strtoull(argv[++i], nullptr, 10);
        } else if (a == "--seed" && i + 1 < argc) {
            fuzz_seed = std::strtoull(argv[++i], nullptr, 10);
        } else if (a == "--len" && i + 1 < argc) {
            fuzz_len = std::atoi(argv[++i]);
        } else if (a == "--insts" && i + 1 < argc) {
            fuzz_only = argv[++i];
        } else if (a == "--fuzz-backend" && i + 1 < argc) {
            fuzz_backend = argv[++i];
        } else if (a == "--seq" && i + 1 < argc) {
            for (const char* q = argv[++i]; *q;) {
                char* end = nullptr;
                C20::g_fuzz_fixed.push_back(static_cast<u32>(std::strtoul(q, &end, 16)));
                q = *end ? end + 1 : end;
            }
        } else if (a == "--pool-hot") {
            fuzz_pool = true;
        } else if (a == "--pool-slices") {
            fuzz_pool = true;
            fuzz_slices = true;
        } else if (a == "--no-minimize") {
            fuzz_minimize = false;
        } else if (a == "--fuzz-massive" && i + 1 < argc) {
            massive_fuzz = true;
            massive_cfg.count = std::strtoull(argv[++i], nullptr, 10);
        } else if (a == "--fuzz-seconds" && i + 1 < argc) {
            massive_fuzz = true;
            massive_cfg.seconds = std::atof(argv[++i]);
        } else if (a == "--fuzz-mode" && i + 1 < argc) {
            massive_cfg.mode = argv[++i];
        } else if (a == "--threads" && i + 1 < argc) {
            massive_cfg.threads = std::atoi(argv[++i]);
        } else if (a == "--states" && i + 1 < argc) {
            massive_cfg.states_per_prog = std::atoi(argv[++i]);
        } else if (a == "--fault-pages") {
            massive_cfg.fault_pages = true;
        } else if (a == "--checked-access") {
            massive_cfg.backend_opts.checked_access = true;
        } else if (a == "--test-unmapped") {
            massive_cfg.test_unmapped_writes = true;
        } else if (a == "--out-repro" && i + 1 < argc) {
            massive_cfg.out_repro = argv[++i];
        }
    }
#ifdef _WIN32
    if (!massive_fuzz) {
        SetThreadAffinityMask(GetCurrentThread(), 1ull << 2);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }
#endif

    GuestMemory mem;
    FunctionTable table;
    if (!mem.Init() || !table.Load(dump + "/functions.txt")) {
        std::fprintf(stderr, "cannot reserve memory or read %s/functions.txt\n", dump.c_str());
        return 1;
    }
    bool ok = mem.Commit(kHeap, kHeapSize) && mem.Commit(kStackLow, kStackTop - kStackLow) && mem.Commit(kTls, 0x10000) && mem.Commit(kDriver, 0x1000)
              && mem.Commit(0x80000000, 0x83AE6000 - 0x80000000) && mem.Commit(kSdkBase, 0xB86000 + (8u << 20));
    ok = ok && mem.LoadFile(dump + "/main.bin", kMainBase) && mem.LoadFile(dump + "/sdk.bin", kSdkBase);
    if (!ok) {
        std::fprintf(stderr, "cannot load the images from %s\n", dump.c_str());
        return 1;
    }
    mem.Snapshot();
    const CodeReader read = [&](u64 pc) -> std::optional<u32> { return mem.Read32(pc); };

    // Verified ABI facts (AbiScan): one scanner per image, over its text segment
    struct Image {
        u64 base = 0, size = 0;
        std::unique_ptr<NxCpu::Aot::AbiScan::Scanner> scan;
    };
    std::vector<Image> images;
    const auto in_text = [&](u64 pc) {
        for (const Image& im : images) {
            if (pc >= im.base && pc + 4 <= im.base + im.size) return true;
        }
        return false;
    };
    const NxCpu::Aot::AbiScan::Summarize summarize = [&](u64 pc, NxCpu::Aot::AbiScan::Block& out) {
        return in_text(pc) && SummarizeBlock(pc, read, out);
    };
    const auto load_images = [&](bool scan_abi) {
        for (const auto& [name, base] : {std::pair<std::string, u64>{"main", kMainBase}, {"sdk", kSdkBase}}) {
            std::ifstream f(dump + "/" + name + ".segs");
            std::string line;
            unsigned long long off = 0, vaddr = 0, size = 0;
            if (!std::getline(f, line) || std::sscanf(line.c_str(), "[(%llu, %llu, %llu", &off, &vaddr, &size) != 3) {
                std::fprintf(stderr, "cannot read %s.segs: no verified ABI facts\n", name.c_str());
                images.clear();
                return;
            }
            if (vaddr + base < base || size < 4 ||
                !std::any_of(mem.regions.begin(), mem.regions.end(), [&](const Region& r) {
                    return size <= r.size && base + vaddr - r.base <= r.size - size;
                })) {
                images.clear();
                return;
            }
            images.push_back(Image{base + vaddr, size, nullptr});
        }
        if (!scan_abi) return;
        for (Image& im : images) {
            const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
            im.scan = std::make_unique<NxCpu::Aot::AbiScan::Scanner>(mem.base + im.base, im.base, im.size, summarize);
            std::printf("abi scan %llx: %zu function starts, index %.1f ms\n", (unsigned long long)im.base, im.scan->NumStarts(),
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
    };
#ifdef C20_PRODUCTION_COMPILER
    // Exercise NXemu's own module boundaries and compiler with no function table hints.
    if (!corpus_path.empty() && std::getenv("C20_PROD_CORPUS")) {
        namespace Aot = NxCpu::Aot;
        using Clock = std::chrono::steady_clock;
        load_images(false);
        if (images.empty()) return 1;
        Aot::HotFunctionProfiler profiler;
        const std::chrono::steady_clock::time_point start = Clock::now();
        size_t index_bytes = 0;
        for (const Image& im : images) {
            const u8* text = mem.base + im.base;
            NxCpu::Aot::CallTargets bits = Aot::IndexCallTargets(text, im.size);
            index_bytes += bits->size() * sizeof(uint64_t);
            profiler.RegisterModule(im.base, im.size, Aot::MakeModuleKey(text, im.size, im.base), std::move(bits));
        }
        const std::chrono::steady_clock::time_point indexed = Clock::now();
        NxCpu::Aot::AotCompilerOptions opts = run_recomp ? Aot::AotCompilerOptions::Recomp() : Aot::AotCompilerOptions::Strict();
        opts.preempt_check = opts.fastmem_traps = true;
        opts.hw_write_track = false;
        const auto enabled = [](const char* name) {
            const char* value = std::getenv(name);
            return value && std::strcmp(value, "1") == 0;
        };
        opts.inline_leaves = enabled("NXEMU_AOT_INLINE_LEAVES");
        opts.local_branch = enabled("NXEMU_AOT_LOCAL_BR");
        opts.group_imports = enabled("NXEMU_AOT_GROUP_IMPORTS");
        opts.run_until_exit = opts.group_imports;
        opts.group_leaves = enabled("NXEMU_AOT_GROUP_LEAVES");
        opts.pin_x8 = enabled("NXEMU_AOT_PIN_X8");
        opts.call_liveness = enabled("NXEMU_AOT_CALL_LIVENESS");
        opts.resume_entries = enabled("NXEMU_AOT_RESUME_ENTRIES");
        opts.join_suffixes = enabled("NXEMU_AOT_JOIN_SUFFIXES");
        const Aot::CodeBlockReader read_block = [&](u64 addr, void* dst, size_t sz) -> bool {
            for (const Region& r : mem.regions) {
                if (addr >= r.base && sz <= r.size && addr - r.base <= r.size - sz) {
                    std::memcpy(dst, mem.base + addr, sz);
                    return true;
                }
            }
            return false;
        };
        Aot::AotCompiler compiler(opts);
        std::ifstream hot(corpus_path);
        u64 pc, samples, hits = 0, total = 0;
        size_t count = 0, built = 0, bytes = 0, insts = 0, links = 0;
        while (hot >> std::hex >> pc >> std::dec >> samples) {
            ++count;
            total += samples;
            std::optional<NxCpu::Aot::HotFunctionJob> job = profiler.ResolveAddress(pc);
            Aot::AotEntry entry;
            std::string err;
            if (!job || !compiler.CompileFunction(*job, read, {}, 0, entry, &err, nullptr, read_block)) {
                std::printf("skip %llx: %s\n", (unsigned long long)pc, job ? err.c_str() : "outside text");
                continue;
            }
            ++built;
            hits += samples;
            links += entry.relocations.size();
            insts += entry.guest_inst_count;
            bytes += entry.code.size();
        }
        if (!total || !hot.eof()) return 1;
        std::printf("module hashes + BL index %.2f ms (%zu index bytes)\n",
                    std::chrono::duration<double, std::milli>(indexed - start).count(), index_bytes);
        std::printf("Slot relocations %zu\n", links);
        std::printf("NXemu compiler: %zu/%zu (%.2f%% of samples), %zu A64 instructions, %zu bytes, %.2f ms\n",
                    built, count, 100.0 * hits / total, insts, bytes,
                    std::chrono::duration<double, std::milli>(Clock::now() - indexed).count());
        return 0;
    }
#endif
    const auto annotate = [&](FunctionIR& fn) {
        for (Image& im : images) {
            if (fn.entry < im.base || fn.entry >= im.base + im.size) continue;
            const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
            NxCpu::Aot::AbiScan::Annotate<FunctionIR, BlockKind>(fn, *im.scan);
            int calls = 0, calls_clean = 0;
            for (const auto& [ret_pc, r] : fn.call_keep) {
                ++calls;
                calls_clean += r.Empty();
            }
            if (std::getenv("C20_ABI_DEBUG")) {
                for (const auto& [site, r] : im.scan->ExplainRetKeep(fn.entry)) {
                    std::printf("    %s %llx: x %08x q %08x nzcv %d\n", (site >> 63) ? "tail" : "bl", (unsigned long long)(site & ~(u64{1} << 63)), r.x, r.q, r.nzcv ? 1 : 0);
                }
            }
            std::printf("  abi %llx: keep at return x %08x q %08x nzcv %d; calls %d (%d with nothing to keep); %.2f ms, %zu blocks translated\n",
                        (unsigned long long)fn.entry, fn.ret_keep.x, fn.ret_keep.q, fn.ret_keep.nzcv ? 1 : 0, calls, calls_clean,
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), im.scan->BlocksTranslated());
        }
    };

    CodeArena arena;
    std::vector<std::unique_ptr<Backend>> backends;
    // C20_OWN_SAFE=1|p|t: the emulator's safety code (preempt checks, fastmem fault stubs) in `own`
    OwnOptions so;
    // (p = preempt checks only, t = fault stubs only)
    if (const char* e = std::getenv("C20_OWN_SAFE"); e && e[0] != '\0' && e[0] != '0') {
        so.preempt_check = e[0] != 't';
        so.fastmem_traps = e[0] != 'p';
    }
    backends.push_back(MakeOwnBackend(arena, so));
    if (run_recomp) {
        OwnOptions ro;
        // C20_RECOMP_OPTS=hw,nan,aapcs,hle,aggr,vabi,safe picks the options. Default: the exact ones the
        // emulator uses with a write-track map (Vulkan reactive flushing): hle only.
        const char* sel = std::getenv("C20_RECOMP_OPTS");
        const std::string opt_list = sel ? sel : "hle";
        const auto has = [&](const char* o) { return ("," + opt_list + ",").find("," + std::string(o) + ",") != std::string::npos; };
        ro.hw_write_track = has("hw");
        ro.fast_nan = has("nan");
        ro.aapcs_abi = has("aapcs");
        ro.hle_mem = has("hle");
        ro.aggressive_alloc = has("aggr");
        ro.verified_abi = has("vabi");
        ro.preempt_check = ro.fastmem_traps = has("safe");
        ro.call_liveness = has("calllive");
        ro.pin_x8 = has("pinx8");
        ro.name = "own-recomp";
        if (ro.verified_abi) {
            load_images(true);
        }
        backends.push_back(MakeOwnBackend(arena, ro));
    }

    if (massive_fuzz) {
        massive_cfg.seed = fuzz_seed;
        // Exact production options from cpu_manager.cpp (Recomp + safe + call_liveness + pin_x8 + hle)
        massive_cfg.backend_opts.hw_write_track = false;
        massive_cfg.backend_opts.fast_nan = false;
        massive_cfg.backend_opts.aapcs_abi = false;
        massive_cfg.backend_opts.hle_mem = true;
        massive_cfg.backend_opts.aggressive_alloc = true;
        massive_cfg.backend_opts.verified_abi = false;
        massive_cfg.backend_opts.preempt_check = true;
        massive_cfg.backend_opts.fastmem_traps = true;
        massive_cfg.backend_opts.call_liveness = true;
        massive_cfg.backend_opts.pin_x8 = true;
        massive_cfg.backend_opts.local_branch = true;
        massive_cfg.backend_opts.name = "prod-aot";

        std::vector<u32> hot_pool;
        std::vector<u64> real_pcs;
        // Dynarmic runs its C++ block lookup under the guest MXCSR, so MRS FPSR may see a host
        // inexact flag the guest never raised. The tier reads the exact value: skip those functions.
        const auto reads_fpsr = [&](u64 pc, u64 end) {
            for (; pc < end; pc += 4) {
                if ((mem.Read32(pc) & 0xFFFFFFE0u) == 0xD53B4420u) return true;
            }
            return false;
        };
        if (std::FILE* hf = std::fopen((dump + "/hot.txt").c_str(), "r")) {
            unsigned long long e, cnt;
            while (std::fscanf(hf, "%llx %llu", &e, &cnt) == 2) {
                if (reads_fpsr(e, std::min<u64>(table.End(e), e + 0x40000))) continue;
                real_pcs.push_back(e);
                for (u64 pc = e; pc < table.End(e) && pc < e + 0x40000; pc += 4) {
                    hot_pool.push_back(mem.Read32(pc));
                }
            }
            std::fclose(hf);
        }
        // C20_REAL_HOT_ONLY: fuzz only the functions of hot.txt (a targeted list)
        for (const auto& [fn_pc, fn_end] : table.ranges) {
            if (std::getenv("C20_REAL_HOT_ONLY")) break;
            const u64 sz = fn_end > fn_pc ? (fn_end - fn_pc) : 0;
            if (sz >= 8 && sz <= 1600 && !reads_fpsr(fn_pc, fn_end)) real_pcs.push_back(fn_pc);
        }
        return RunMassiveFuzz(massive_cfg, mem, real_pcs, hot_pool);
    }
    if (fuzz_count > 0) {
        for (std::unique_ptr<Backend>& be : backends) {
            if (fuzz_backend == be->Name()) {
                std::vector<u32> pool;
                if (fuzz_pool) {  // the instructions of the hottest functions (hot.txt)
                    if (std::FILE* hf = std::fopen((dump + "/hot.txt").c_str(), "r")) {
                        unsigned long long e, cnt;
                        while (std::fscanf(hf, "%llx %llu", &e, &cnt) == 2) {
                            for (u64 pc = e; pc < table.End(e) && pc < e + 0x40000; pc += 4) {
                                pool.push_back(mem.Read32(pc));
                            }
                        }
                        std::fclose(hf);
                    }
                }
                return RunFuzz(mem, arena, *be, fuzz_count, fuzz_seed, fuzz_len, fuzz_only, fuzz_minimize, pool, fuzz_slices);
            }
        }
        std::fprintf(stderr, "no backend %s\n", fuzz_backend.c_str());
        return 1;
    }
    if (run_nvn_proto) {
        return RunNvnProto(mem, arena, read, table, *backends[0], reps);
    }
    if (!corpus_path.empty()) {
        return RunCorpus(corpus_path, dump, read, table, backends, annotate);
    }

    std::vector<Result> results;
    DynarmicRunner dyn{mem};
    std::vector<TestCase> tests = MakeTests();
    for (TestCase& t : tests) {
        if (!only.empty() && t.name != only && !(only.back() == '*' && t.name.rfind(only.substr(0, only.size() - 1), 0) == 0)) {
            continue;
        }
        t.iterations = std::max<u64>(1, static_cast<u64>(static_cast<double>(t.iterations) * scale));
        mem.Restore();
        t.setup(mem, t);
        WriteDriver(mem, t);
        const std::vector<std::vector<u8>> clean = mem.Capture();
        const auto restore = [&] {
            for (size_t i = 0; i < mem.regions.size(); ++i) {
                std::memcpy(mem.base + mem.regions[i].base, clean[i].data(), clean[i].size());
            }
        };
        std::printf("== %s (%s) entry %llx\n", t.name.c_str(), t.kind.c_str(), (unsigned long long)t.entry);

        // Reference: Dynarmic, 3 iterations for the check, then timed runs
        constexpr u64 check_iters = 3;
        GuestState ref{};
        InitState(ref, t, check_iters, mem);
        dyn.ClearCache();
        if (const std::string e = dyn.Run(ref); !e.empty()) {
            std::printf("  dynarmic failed: %s\n", e.c_str());
            continue;
        }
        const std::vector<std::vector<u8>> ref_mem = mem.Capture();
        double best = 1e30;
        for (int r = 0; r < reps; ++r) {
            restore();
            GuestState st{};
            InitState(st, t, t.iterations, mem);
            const double t0 = Now();
            dyn.Run(st);
            best = std::min(best, Now() - t0);
        }
        Result dr;
        dr.test = t.name;
        dr.backend = "dynarmic";
        dr.ns_per_call = best * 1e9 / static_cast<double>(t.iterations);
        dr.check = "reference";
        results.push_back(dr);
        std::printf("  %-10s %9.1f ns/call\n", "dynarmic", dr.ns_per_call);

        // Function closure: driver, entry, direct call targets, listed indirect targets
        SlotTable slots;
        std::vector<FunctionIR> fns;
        std::set<u64> seen;
        std::vector<u64> work{kDriver, t.entry};
        for (u64 e : t.extra_functions) {
            work.push_back(e);
        }
        while (!work.empty()) {
            const u64 e = work.back();
            work.pop_back();
            if (!seen.insert(e).second) {
                continue;
            }
            FunctionIR fn = BuildFunction(e, 0, read, slots, [&](u64 pc) { return table.IsStart(pc); });
            annotate(fn);
            for (const BlockRec& b : fn.blocks) {
                if (full_closure && (b.kind == static_cast<u32>(BlockKind::Call) || b.kind == static_cast<u32>(BlockKind::TailCall))) {
                    work.push_back(b.call_target);
                }
            }
            fns.push_back(std::move(fn));
        }
#ifdef C20_PRODUCTION_COMPILER
        if (std::getenv("C20_BENCH_SLICES")) {
            restore();
            if (!BenchSlices(dyn, mem, t, read, table, seen, reps, restore)) {
                std::fprintf(stderr, "slice mismatch or fallback in %s\n", t.name.c_str());
                return 1;
            }
        }
#endif
        u32 guest_insts = 0;
        double front_ms = 0;
        for (const FunctionIR& fn : fns) {
            if (fn.entry != kDriver) {
                guest_insts += fn.guest_insts;
                front_ms += fn.front_ms;
            }
            std::printf("  function %llx: %zu blocks, %u A64 instructions, %zu IR instructions, front end %.3f ms%s%s\n",
                        (unsigned long long)fn.entry, fn.blocks.size(), fn.guest_insts, fn.insts.size(), fn.front_ms,
                        fn.error.empty() ? "" : ", ERROR: ", fn.error.c_str());
            if (dump_ir) {
                for (const auto& [name, count] : OpcodeHistogram(fn)) {
                    std::printf("      %-40s %llu\n", name.c_str(), static_cast<unsigned long long>(count));
                }
            }
        }

        for (std::unique_ptr<Backend>& be : backends) {
            Result r;
            r.test = t.name;
            r.backend = be->Name();
            r.guest_insts = guest_insts;
            r.front_ms = front_ms;
            bool check_abi = be->AapcsCheck();
            Runtime rt;
            const u64 missing_fn = be->MissingStub() ? reinterpret_cast<u64>(be->MissingStub()) : reinterpret_cast<u64>(&MissingSlot);
            rt.slots.assign(slots.pcs.size(), missing_fn);
            std::string err;
            for (const FunctionIR& fn : fns) {
                CompiledCode cc;
                if (!fn.error.empty()) {
                    err = fn.error;
                    break;
                }
                if (std::string e = be->Compile(fn, cc); !e.empty()) {
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "%llx: ", (unsigned long long)fn.entry);
                    err = buf + e;
                    break;
                }
                rt.Register(fn.entry, cc.code);
                if (std::getenv("C20_VERBOSE")) {
                    std::printf("    %s %llx at %p size %zu\n", be->Name(), (unsigned long long)fn.entry, (const void*)cc.code, cc.size);
                }
                if (fn.entry != kDriver) {
                    check_abi |= cc.hle_memcpy;
                    r.compile_ms += cc.compile_ms;
                    r.code_bytes += cc.size;
                    r.trap_sites += cc.trap_sites;
                    r.call_sites += cc.call_sites;
                    r.relocations += cc.relocations;
                    r.functions++;
                }
            }
            if (!err.empty()) {
                r.check = "compile failed: " + err;
                std::printf("  %-10s %s\n", r.backend.c_str(), r.check.c_str());
                results.push_back(r);
                continue;
            }
            for (size_t i = 0; i < slots.pcs.size(); ++i) {
                if (const std::map<u64, const u8*>::iterator it = rt.entries.find(slots.pcs[i]); it != rt.entries.end()) {
                    rt.slots[i] = reinterpret_cast<u64>(it->second);
                }
            }
            arena.SyncSlots(rt.slots);
            const CompiledFn driver = reinterpret_cast<CompiledFn>(rt.entries.at(kDriver));
            // Check
            restore();
            GuestState st{};
            InitState(st, t, check_iters, mem);
            st.fast_table = rt.dispatch.FastTable();
            bool check_marks = !be->HwWriteTrack();
            if (check_marks) {
                std::fill(mem.write_track.begin(), mem.write_track.end(), u8{0});
            }
            driver(&st, mem.base);
            std::string diff;
            if (check_marks) {  // every page the check run changed must be marked
                for (size_t ri = 0; ri < mem.regions.size() && diff.empty(); ++ri) {
                    const Region& rg = mem.regions[ri];
                    for (u64 off = 0; off < rg.size && diff.empty(); off += 4096) {
                        const u64 n = std::min<u64>(4096, rg.size - off);
                        if (std::memcmp(mem.base + rg.base + off, clean[ri].data() + off, n) == 0) continue;
                        for (u64 a = rg.base + off; a < rg.base + off + n && diff.empty(); a = (a | 4095) + 1) {
                            const u64 pg = a >> 12;
                            if (!(mem.write_track[pg] && mem.write_track[kWriteTrackL2 + (pg >> 9)] && mem.write_track[kWriteTrackL1 + (pg >> 18)])) {
                                char buf[64];
                                std::snprintf(buf, sizeof(buf), "write track page %llx not marked", (unsigned long long)pg);
                                diff = buf;
                            }
                        }
                    }
                }
                std::fill(mem.write_track.begin(), mem.write_track.end(), u8{1});
            }
            if (!diff.empty()) {
            } else if (st.exit != ExitSvc) {
                diff = "exit " + std::to_string(st.exit) + " at pc " + std::to_string(st.pc);
            } else if (std::string d = CompareStates(ref, st, check_abi); !d.empty()) {
                diff = d;
            } else if (const u64 at = GuestMemory::Diff(ref_mem, mem.Capture(), mem.regions); at != ~u64{0}) {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "memory differs at %llx", (unsigned long long)at);
                diff = buf;
            }
            r.check = diff.empty() ? (check_abi ? "identical (aapcs)" : "identical") : diff;
            double bt = 1e30;
            if (diff.empty()) {
                for (int rep = 0; rep < reps; ++rep) {
                    restore();
                    InitState(st, t, t.iterations, mem);
                    st.fast_table = rt.dispatch.FastTable();
                    const double t0 = Now();
                    driver(&st, mem.base);
                    bt = std::min(bt, Now() - t0);
                }
                r.ns_per_call = bt * 1e9 / static_cast<double>(t.iterations);
            }
            std::printf("  %-10s %9.1f ns/call (%.2fx)  compile %.3f ms  code %zu B  traps %u calls %u relocs %u  %s\n", r.backend.c_str(),
                        r.ns_per_call, r.ns_per_call > 0 ? dr.ns_per_call / r.ns_per_call : 0.0, r.compile_ms, r.code_bytes, r.trap_sites,
                        r.call_sites, r.relocations, r.check.c_str());
            results.push_back(r);
        }
        restore();
    }

    if (!csv_path.empty()) {
        if (std::FILE* f = std::fopen(csv_path.c_str(), "w")) {
            std::fprintf(f, "test,backend,ns_per_call,compile_ms,front_ms,code_bytes,guest_insts,functions,trap_sites,call_sites,relocations,check\n");
            for (const Result& r : results) {
                std::fprintf(f, "%s,%s,%.2f,%.4f,%.4f,%zu,%u,%u,%u,%u,%u,%s\n", r.test.c_str(), r.backend.c_str(), r.ns_per_call, r.compile_ms, r.front_ms,
                             r.code_bytes, r.guest_insts, r.functions, r.trap_sites, r.call_sites, r.relocations, r.check.c_str());
            }
            std::fclose(f);
        }
    }
    return 0;
}
