#pragma once
// SPDX-License-Identifier: GPL-2.0-or-later

#include "nce/arm_nce.h"
#include "nce/patcher.h"
#include "nxemu-os/core/hle/kernel/native_code_metadata.h"
#include <libkern/OSCacheControl.h>
#include <sys/mman.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace NceTest {
constexpr uint64_t Base = 0x7000000000, Size = 0x1000000;
inline void Check(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); std::abort(); }
}
struct Timing final : ICoreTiming {
    void AddTicks(uint64_t) override {}
    int64_t GetDowncount() const override { return 1000000; }
    uint64_t GetClockTicks() const override { return 0; }
    uint64_t NativeClockOffset() const override { return 0; }
    void BeginCpuRun(uint32_t) override {}
    void EndCpuRun(uint32_t) override {}
    bool CpuHleSynchronizationEnabled() const override { return false; }
    void CpuCompilation(uint32_t, bool) override {}
};
struct System final : ICoreSystem {
    NceTest::Timing timing;
    bool DebuggerEnabled() const override { return false; }
    ICoreTiming& Timing() override { return timing; }
};
// A 16 KiB host page of guest memory. The GPU holds its four guest pages one by one, as the GPU caches
// do. The table has the canonical memory of each page and whether native code may read and write it.
struct TrackedHostPage {
    static constexpr uint64_t HostSize = 0x4000, PageSize = 0x1000;
    static constexpr uint64_t Readable = 1, Writable = 2;
    uint64_t guest{};
    uint8_t* canonical{};
    uint64_t* table{};
    // Another page of the host page stays with the GPU: the host page can never be opened.
    bool neighbour_held{};
    std::mutex mutex;
    std::array<std::vector<uint8_t>, HostSize / PageSize> pending;
    std::atomic<uint64_t> reads{}, downloads{}, write_leases{};

    bool Contains(uint64_t a) const { return a >= guest && a - guest < HostSize; }
    std::atomic_ref<uint64_t> Entry(uint64_t a) const { return std::atomic_ref<uint64_t>(table[a >> 12]); }
    void Protect(int permission) { Check(mprotect(reinterpret_cast<void*>(guest), HostSize, permission) == 0, "tracked host page"); }
    // The GPU has newer data for a page than guest memory.
    void Hold(size_t page, std::vector<uint8_t> data) {
        std::scoped_lock lock(mutex);
        Protect(PROT_NONE);
        Entry(guest + page * PageSize).fetch_and(~(Readable | Writable));
        pending[page] = std::move(data);
    }
    // The GPU cache takes a page back; guest memory stays up to date.
    void Revoke(size_t page, uint64_t access) { Entry(guest + page * PageSize).fetch_and(~access); }
    bool TrackRead(uint64_t a) {
        ++reads;
        std::scoped_lock lock(mutex);
        if (neighbour_held) { Download((a - guest) / PageSize); return false; }
        for (size_t page = 0; page < pending.size(); ++page) Download(page);
        Protect(PROT_READ);
        return true;
    }
    bool PrepareWrite(uint64_t a) {
        ++write_leases;
        std::scoped_lock lock(mutex);
        Download((a - guest) / PageSize);
        Entry(a).fetch_or(Writable);
        return true;
    }
private:
    void Download(size_t page) {
        if (!pending[page].empty()) {
            std::memcpy(canonical + page * PageSize, pending[page].data(), pending[page].size());
            pending[page].clear();
            ++downloads;
        }
        Entry(guest + page * PageSize).fetch_or(Readable);
    }
};
struct Memory final : IMemory {
    bool IsValidVirtualAddressRange(uint64_t a, uint64_t n) const override { return a >= Base && a - Base + n <= Size; }
    // The GPU only holds pages of the tracked host page, if any.
    TrackedHostPage* tracked{};
    void UpdateGuestPageWatch(uint64_t, uint64_t, GuestPageWatch, int32_t) override {}
    bool ProtectsReadCachedRegions() override { return false; }
    const uint64_t* GpuHeldPages(bool, uint64_t& page_count) const override { page_count = 0; return nullptr; }
    bool ProtectsQueryResults() override { return false; }
    bool NceTrackReads(uint64_t a) override { return tracked && tracked->Contains(a) && tracked->TrackRead(a); }
    void RasterizerSetNativeReadAccess(uint64_t, uint64_t, bool) override {}
    bool WriteGpuReadback(uint64_t, uint8_t*, const uint8_t*, uint64_t, void (*)(uint8_t*, const uint8_t*, uint64_t, void*), void*) override { return false; }
    bool TryRunInPlaceGpuReadback(uint64_t, uint8_t*, uint64_t, void (*)(uint8_t*, uint64_t, void*), void*) override { return false; }
    bool NcePrepareCanonicalWrite(uint64_t a) override { return tracked && tracked->Contains(a) && tracked->PrepareWrite(a); }
    enum class FaultMode { Reject, Emulate, OpenOnWrite };
    FaultMode fault_mode{FaultMode::Reject};
    uint64_t redirect_begin{}, redirect_size{};
    uint8_t* redirect{};
    std::atomic<uint64_t> faults{};
    uint64_t* native_atomic_table{};
    uint8_t* GetPointerSilent(uint64_t a) override {
        if (tracked && tracked->Contains(a)) return tracked->canonical + (a - tracked->guest);
        return redirect && a >= redirect_begin && a - redirect_begin < redirect_size
            ? redirect + (a - redirect_begin) : reinterpret_cast<uint8_t*>(a);
    }
    bool InvalidateNCE(uint64_t, uint64_t) override {
        if (fault_mode == FaultMode::Emulate) ++faults;
        return false;
    }
    bool NceAccessAllowed(uint64_t, bool) override { return fault_mode != FaultMode::Reject; }
    bool NceTrackWrites(uint64_t a) override {
        if (fault_mode != FaultMode::OpenOnWrite) return false;
        ++faults;
        if (native_atomic_table) std::atomic_ref<uint64_t>(native_atomic_table[a >> 12]).fetch_or(2);
        return mprotect(reinterpret_cast<void*>(a & ~uint64_t(0x3fff)), 0x4000, PROT_READ | PROT_WRITE) == 0;
    }
#define ACCESS(bits) \
    uint##bits##_t Read##bits(uint64_t a) override { return *reinterpret_cast<uint##bits##_t*>(GetPointerSilent(a)); } \
    void Write##bits(uint64_t a, uint##bits##_t v) override { *reinterpret_cast<uint##bits##_t*>(GetPointerSilent(a)) = v; } \
    bool WriteExclusive##bits(uint64_t, uint##bits##_t, uint##bits##_t) override { std::abort(); }
    ACCESS(8) ACCESS(16) ACCESS(32) ACCESS(64)
#undef ACCESS
    bool ReadBlock(uint64_t a, void* p, uint64_t n) override { std::memcpy(p, GetPointerSilent(a), n); return true; }
    bool WriteBlock(uint64_t a, const void* p, uint64_t n) override { std::memcpy(GetPointerSilent(a), p, n); return true; }
    bool ReadBlockUnsafe(uint64_t a, void* p, uint64_t n) override { return ReadBlock(a, p, n); }
    bool WriteBlockUnsafe(uint64_t a, const void* p, uint64_t n) override { return WriteBlock(a, p, n); }
    uint8_t* GetSpan(uint64_t a, uint64_t) override { return GetPointerSilent(a); }
    bool WriteExclusive128(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) override { std::abort(); }
};
struct TestPageTable final : IKProcessPageTable {
    uint64_t atomic_table{};
    uint64_t GetNceAtomicTable() const override { return atomic_table; }
    uint32_t GetAddressSpaceWidth() const override { return 39; }
    uint8_t* FastmemArena() const override { return nullptr; }
    uint8_t* WriteTrackMap(uint32_t&, uint32_t&) const override { return nullptr; }
    void** PageTable() const override { return nullptr; }
    uint32_t GetNceWindows(uint64_t* starts, uint64_t* ends, uint32_t max) const override {
        if (!max) return 0;
        starts[0] = Base; ends[0] = Base + Size; return 1;
    }
};
struct Process final : IKernelProcess {
    NceTest::Memory memory;
    TestPageTable pages;
    Core::NCE::EntryTrampolines handlers;
    std::unordered_map<uint64_t, uint64_t> restarts;
    Core::NCE::EntryTrampolines atomics;
    bool force_signal_entry{};
    std::atomic<bool> atomics_enabled{};
    IKProcessPageTable& GetPageTable() override { return pages; }
    IMemory& GetMemory() override { return memory; }
    bool Is64Bit() const override { return true; }
    bool IsApplication() const override { return true; }
    uint64_t FindPostHandler(uint64_t pc) const override {
        if (force_signal_entry) return 0;
        const auto it = handlers.find(pc); return it == handlers.end() ? 0 : it->second;
    }
    void RegisterPostHandler(uint64_t a, uint64_t b) override { handlers.emplace(a, b); }
    void RegisterNativePatch(uint64_t, uint64_t) override {}
    void LogBacktrace(ICpuCore&) override {}
    uint64_t GetNceRestartPc(uint64_t pc) const override {
        if (auto it = restarts.find(pc); it != restarts.end()) return it->second;
        const uint64_t restart = thunk_restarts.FindRestart(pc);
        return restart ? restart : pc;
    }
    void RegisterNceRestartPc(uint64_t pc, uint64_t restart) override { restarts.emplace(pc, restart); }
    uint64_t FindNceAtomicHandler(uint64_t pc) const override {
        const auto it = atomics.find(pc); return it == atomics.end() ? 0 : it->second;
    }
    void RegisterNceAtomicHandler(uint64_t pc, uint64_t handler) override { atomics.emplace(pc, handler); }
    // Without an arena no thunk is installed, and faulting accesses are emulated.
    std::mutex thunk_mutex;
    std::unordered_map<uint64_t, uint64_t> thunks;
    uint64_t arena_cursor{}, arena_end{};
    Common::NativeCodeMetadata thunk_restarts;
    void InstallBranch(uint64_t pc, uint64_t target) {
        auto* word = reinterpret_cast<uint32_t*>(memory.GetPointerSilent(pc));
        const auto distance = static_cast<int64_t>(target) - static_cast<int64_t>(pc);
        std::atomic_ref<uint32_t>(*word).store(0x14000000u | ((distance >> 2) & 0x03ffffffu), std::memory_order_release);
        sys_dcache_flush(word, 4);
        sys_icache_invalidate(reinterpret_cast<void*>(pc), 4);
    }
    void RegisterNceReadHandler(uint64_t pc, uint64_t handler) override { std::scoped_lock lock(thunk_mutex); thunks.emplace(pc, handler); }
    uint64_t InstallNceReadHandler(uint64_t pc) override {
        std::scoped_lock lock(thunk_mutex);
        const auto it = thunks.find(pc);
        if (it == thunks.end()) return 0;
        InstallBranch(pc, it->second);
        return it->second;
    }
    void RegisterNceThunkArena(uint64_t base, uint64_t size) override { arena_cursor = base; arena_end = base + size; }
    uint64_t InstallNceDynamicThunk(uint64_t pc, size_t max_bytes, EmitNceThunkFn emit, void* ctx) override {
        std::scoped_lock lock(thunk_mutex);
        if (const auto it = thunks.find(pc); it != thunks.end()) { InstallBranch(pc, it->second); return it->second; }
        if (arena_cursor + max_bytes > arena_end) return 0;
        const uint64_t thunk = arena_cursor;
        std::array<uint32_t, 96> words{};
        std::array<NativeCodeEntry, 64> entries{};
        size_t word_count{}, entry_count{};
        if (!emit(ctx, thunk, words.data(), words.size(), &word_count, entries.data(), entries.size(), &entry_count) ||
            word_count == 0 || word_count * 4 > max_bytes) return 0;
        auto* code = memory.GetPointerSilent(thunk);
        std::memcpy(code, words.data(), word_count * 4);
        sys_dcache_flush(code, word_count * 4);
        sys_icache_invalidate(reinterpret_cast<void*>(thunk), word_count * 4);
        thunk_restarts.AppendRestarts({entries.data(), entry_count});
        arena_cursor = (thunk + word_count * 4 + 15) & ~uint64_t(15);
        thunks.emplace(pc, thunk);
        InstallBranch(pc, thunk);
        return thunk;
    }
    void EnableNceAtomicHandlers() override {
        if (atomics_enabled.exchange(true)) return;
        for (const auto& [pc, target] : atomics) {
            auto* word = reinterpret_cast<uint32_t*>(memory.GetPointerSilent(pc));
            const auto distance = static_cast<int64_t>(target) - static_cast<int64_t>(pc);
            std::atomic_ref<uint32_t>(*word).store(0x14000000u | ((distance >> 2) & 0x03ffffffu));
            sys_dcache_flush(word, 4);
            sys_icache_invalidate(reinterpret_cast<void*>(pc), 4);
        }
    }
};
struct Thread final : IKernelThread {
    Process* process{};
    NativeExecutionParameters params;
    CpuThreadContext context{};
    uint64_t svc_count{}, stack_top{};
    std::mutex mutex;
    IKernelProcess* GetOwnerProcess() const override { return process; }
    NativeExecutionParameters& GetNativeExecutionParameters() override { return params; }
};
struct CoreState {
    std::mutex guard;
    Core::ArmNce cpu;
    Thread* current{};
    CoreState(System& s, Process& p, size_t i) : cpu(s, false, p, i) {}
};

} // namespace NceTest
