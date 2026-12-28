// C2.0 spike: guest memory arena and the Dynarmic reference run (tier 0 as configured by
// ArmDynarmic64::MakeJit with the default "Auto" CPU accuracy).
#include "harness.h"

#include <cstdio>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/interface/optimization_flags.h"

namespace C20 {

// ---- GuestMemory ------------------------------------------------------------------------------

constexpr u64 kLowGuard = u64{16} << 20;  // guard below r14 so small negative offsets (e.g. [0 - 8]) fault cleanly

bool GuestMemory::Init() {
#ifdef _WIN32
    u8* raw = static_cast<u8*>(VirtualAlloc(nullptr, kLowGuard + kGuestSpace, MEM_RESERVE, PAGE_NOACCESS));
    base = raw ? raw + kLowGuard : nullptr;
#else
    void* p = mmap(nullptr, kLowGuard + kGuestSpace, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    base = p == MAP_FAILED ? nullptr : static_cast<u8*>(p) + kLowGuard;
#endif
    write_track.assign(kWriteTrackL1 + 64, 1);  // steady state: every page already marked
    return base != nullptr;
}

// Where the benchmark puts things: data, the driver code, the images (not the page Windows owns at 0x7FFE0000)
constexpr Region kIdentityWindows[] = {{0x10000000, 0x10000000}, {0x7F000000, 0xFE0000}, {0x80000000, 0x10000000}};

bool GuestMemory::InitIdentity() {
    base = nullptr;
    identity = true;
    write_track.assign(kWriteTrackL1 + 64, 1);
    for (const Region& w : kIdentityWindows) {
        void* const want = reinterpret_cast<void*>(w.base);
#ifdef _WIN32
        if (VirtualAlloc(want, w.size, MEM_RESERVE, PAGE_NOACCESS) != want) return false;
#else
        if (mmap(want, w.size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0) != want) return false;
#endif
    }
    return true;
}

void GuestMemory::Release() {
    const auto unmap = [](u8* at, u64 size) {
#ifdef _WIN32
        (void)size;
        VirtualFree(at, 0, MEM_RELEASE);
#else
        munmap(at, size);
#endif
    };
    if (identity) {
        for (const Region& w : kIdentityWindows) unmap(reinterpret_cast<u8*>(w.base), w.size);
    } else if (base) {
        unmap(base - kLowGuard, kLowGuard + kGuestSpace);
    }
    base = nullptr;
    regions.clear();
}

bool GuestMemory::Commit(u64 addr, u64 size) {
    size = (size + 0xFFF) & ~u64{0xFFF};
#ifdef _WIN32
    if (!VirtualAlloc(base + addr, size, MEM_COMMIT, PAGE_READWRITE)) {
        return false;
    }
#else
    if (mprotect(base + addr, size, PROT_READ | PROT_WRITE) != 0) {
        return false;
    }
#endif
    regions.push_back({addr, size});
    return true;
}

bool GuestMemory::LoadFile(const std::string& path, u64 addr, u64 limit) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        return false;
    }
    std::fseek(f, 0, SEEK_END);
    const u64 size = std::min<u64>(static_cast<u64>(std::ftell(f)), limit);
    std::fseek(f, 0, SEEK_SET);
    const size_t got = std::fread(base + addr, 1, size, f);
    std::fclose(f);
    return got == size;
}

std::vector<std::vector<u8>> GuestMemory::Capture() const {
    std::vector<std::vector<u8>> out;
    out.reserve(regions.size());
    for (const Region& r : regions) {
        out.emplace_back(base + r.base, base + r.base + r.size);
    }
    return out;
}

void GuestMemory::Snapshot() {
    snapshot = Capture();
}

void GuestMemory::Restore() {
    for (size_t i = 0; i < regions.size(); ++i) {
        std::memcpy(base + regions[i].base, snapshot[i].data(), snapshot[i].size());
    }
}

u64 GuestMemory::Diff(const std::vector<std::vector<u8>>& a, const std::vector<std::vector<u8>>& b, const std::vector<Region>& regions) {
    for (size_t i = 0; i < regions.size(); ++i) {
        if (a[i] == b[i]) {
            continue;
        }
        for (size_t j = 0; j < a[i].size(); ++j) {
            if (a[i][j] != b[i][j]) {
                return regions[i].base + j;
            }
        }
    }
    return ~u64{0};
}

// ---- Dynarmic reference -----------------------------------------------------------------------

namespace {

struct Env final : Dynarmic::A64::UserCallbacks {
    GuestMemory* mem = nullptr;
    Dynarmic::A64::Jit* jit = nullptr;
    std::string error;
    bool svc = false;

    template<typename T>
    T Load(u64 a) {
        T v;
        std::memcpy(&v, mem->base + a, sizeof(T));
        return v;
    }
    template<typename T>
    void Store(u64 a, T v) {
        std::memcpy(mem->base + a, &v, sizeof(T));
    }
    std::optional<u32> MemoryReadCode(u64 a) override { return Load<u32>(a); }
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
    bool Exclusive(u64 a, T v, T expected) {
        if (Load<T>(a) != expected) {
            return false;
        }
        Store(a, v);
        return true;
    }
    bool MemoryWriteExclusive8(u64 a, u8 v, u8 e) override { return Exclusive(a, v, e); }
    bool MemoryWriteExclusive16(u64 a, u16 v, u16 e) override { return Exclusive(a, v, e); }
    bool MemoryWriteExclusive32(u64 a, u32 v, u32 e) override { return Exclusive(a, v, e); }
    bool MemoryWriteExclusive64(u64 a, u64 v, u64 e) override { return Exclusive(a, v, e); }
    void InterpreterFallback(u64 pc, size_t) override {
        error = "interpreter fallback at " + std::to_string(pc);
        jit->HaltExecution(CpuHaltReason::BreakLoop);
    }
    void CallSVC(u32) override {
        svc = true;
        jit->HaltExecution(CpuHaltReason::BreakLoop);
    }
    void ExceptionRaised(u64 pc, Dynarmic::A64::Exception e) override {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "exception %d at %llx", static_cast<int>(e), static_cast<unsigned long long>(pc));
        error = buf;
        jit->HaltExecution(CpuHaltReason::BreakLoop);
    }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return ~u64{0} >> 1; }
    u64 GetCNTPCT() override { return 0; }
};

}  // namespace

struct DynarmicRunner::Impl {
    Env env;
    Dynarmic::ExclusiveMonitor monitor{1};
    std::vector<void*> page_table;
    u64 tpidrro = 0;
    u64 tpidr = 0;
    std::unique_ptr<Dynarmic::A64::Jit> jit;
};

DynarmicRunner::DynarmicRunner(GuestMemory& mem) : impl(std::make_unique<Impl>()) {
    using Dynarmic::OptimizationFlag;
    impl->env.mem = &mem;
    impl->page_table.assign(kPages, nullptr);
    Dynarmic::A64::UserConfig config;
    config.callbacks = &impl->env;
    // Memory, as ArmDynarmic64::MakeJit: page table for the slow path, unchecked fastmem
    config.page_table = impl->page_table.data();
    config.page_table_address_space_bits = 32;
    config.page_table_pointer_mask_bits = 2;
    config.silently_mirror_page_table = false;
    config.absolute_offset_page_table = true;
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    config.fastmem_pointer = mem.base;
    config.write_track_map = mem.write_track.data();
    config.write_track_l2_offset = kWriteTrackL2;
    config.write_track_l1_offset = kWriteTrackL1;
    config.fastmem_address_space_bits = 64;  // Auto accuracy
    config.silently_mirror_fastmem = false;
    config.fastmem_exclusive_access = true;
    config.recompile_on_exclusive_fastmem_failure = true;
    config.processor_id = 0;
    config.global_monitor = &impl->monitor;
    config.tpidrro_el0 = &impl->tpidrro;
    config.tpidr_el0 = &impl->tpidr;
    config.dczid_el0 = 4;
    config.ctr_el0 = 0x8444c004;
    config.cntfrq_el0 = 19200000;
    config.define_unpredictable_behaviour = true;
    // Multicore: wall clock, no cycle counting
    config.wall_clock_cntpct = true;
    config.enable_cycle_counting = false;
    config.code_cache_size = 256u * 1024 * 1024;
    config.unsafe_optimizations = true;
    config.optimizations |= OptimizationFlag::Unsafe_UnfuseFMA;
    config.optimizations |= OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
    impl->jit = std::make_unique<Dynarmic::A64::Jit>(config);
    impl->env.jit = impl->jit.get();
}

DynarmicRunner::~DynarmicRunner() = default;

Dynarmic::A64::Jit& DynarmicRunner::Load(const GuestState& st) {
    Dynarmic::A64::Jit& jit = *impl->jit;
    impl->env.error.clear();
    impl->env.svc = false;
    for (size_t i = 0; i < 31; ++i) {
        jit.SetRegister(i, st.x[i]);
    }
    jit.SetSP(st.sp);
    jit.SetPC(st.pc);
    jit.SetPstate(st.nzcv);
    for (size_t i = 0; i < 32; ++i) {
        jit.SetVector(i, {st.v[i][0], st.v[i][1]});
    }
    jit.SetFpcr(st.fpcr);
    jit.SetFpsr(0);
    impl->tpidrro = st.tpidrro;
    impl->tpidr = st.tpidr;
    return jit;
}

bool DynarmicRunner::RunSlice() {
    impl->env.svc = false;
    impl->jit->Run();
    return impl->env.svc && impl->env.error.empty();
}

void DynarmicRunner::Save(GuestState& st) const {
    Dynarmic::A64::Jit& jit = *impl->jit;
    for (size_t i = 0; i < 31; ++i) {
        st.x[i] = jit.GetRegister(i);
    }
    st.sp = jit.GetSP();
    st.pc = jit.GetPC();
    st.nzcv = jit.GetPstate() & 0xF0000000;
    for (size_t i = 0; i < 32; ++i) {
        const Dynarmic::A64::Vector v = jit.GetVector(i);
        st.v[i][0] = v[0];
        st.v[i][1] = v[1];
    }
    st.fpsr = jit.GetFpsr();
}

std::string DynarmicRunner::Run(GuestState& st) {
    Load(st).ClearExclusiveState();
    RunSlice();
    Save(st);
    if (!impl->env.error.empty()) {
        return impl->env.error;
    }
    return impl->env.svc ? std::string{} : std::string{"halted without SVC"};
}

void DynarmicRunner::ClearCache() {
    impl->jit->ClearCache();
}

}  // namespace C20
