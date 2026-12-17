// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "aot_runtime.h"
#include "aot_recipe.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#if (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
#include <signal.h>
#ifdef __APPLE__
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#endif
#endif

namespace NxCpu::Aot {

// ---- ExecutableArena -------------------------------------------------------------------------

// Reserve the writable, non-executable slots next to the code so that
// x64 calls use a single RIP-relative read. Never modify published code.
ExecutableArena::ExecutableArena(size_t capacity_bytes, size_t slot_bytes)
    : m_slot_bytes(slot_bytes), m_capacity(capacity_bytes) {
    if (!m_capacity || m_slot_bytes > SIZE_MAX - m_capacity) return;
    const size_t bytes = m_slot_bytes + m_capacity;
#ifdef _WIN32
    m_reservation = static_cast<uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS));
    if (!m_reservation) return;
    if (slot_bytes && !VirtualAlloc(m_reservation, slot_bytes, MEM_COMMIT, PAGE_READWRITE)) {
        VirtualFree(m_reservation, 0, MEM_RELEASE);
        m_reservation = nullptr;
        return;
    }
#else
    void* ptr = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED) return;
    m_reservation = static_cast<uint8_t*>(ptr);
    if (mprotect(m_reservation + slot_bytes, m_capacity, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        munmap(ptr, bytes);
        m_reservation = nullptr;
        return;
    }
#endif
    m_base = m_reservation + slot_bytes;
    if (slot_bytes) ::new (m_reservation) uint64_t[slot_bytes / sizeof(uint64_t)]{};
}

ExecutableArena::~ExecutableArena() {
    if (!m_reservation) return;
#ifdef _WIN32
    VirtualFree(m_reservation, 0, MEM_RELEASE);
#else
    munmap(m_reservation, m_capacity + m_slot_bytes);
#endif
}

const uint8_t* ExecutableArena::Place(const uint8_t* code, size_t size, std::span<const SlotFixup> fixups) {
    if (!m_base || !code || size == 0) return nullptr;
    std::lock_guard lock(m_mutex);
    const size_t aligned = (m_used + 15u) & ~size_t{15};
    if (aligned > m_capacity || size > m_capacity - aligned) return nullptr;
#ifdef _WIN32
    // Keep host addresses stable while charging commit only for code in use.
    if (aligned + size > m_committed) {
        constexpr size_t chunk = 256 * 1024;
        const size_t end = std::min(m_capacity, (aligned + size + chunk - 1) & ~(chunk - 1));
        if (!VirtualAlloc(m_base + m_committed, end - m_committed, MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
            return nullptr;
        }
        m_committed = end;
    }
#endif
    uint8_t* dst = m_base + aligned;
    std::memcpy(dst, code, size);
    for (const SlotFixup& fix : fixups) {
        if (size_t(fix.offset) + 4 > size || fix.slot >= m_slot_bytes / sizeof(uint64_t)) return nullptr;
        const std::ptrdiff_t delta = reinterpret_cast<const uint8_t*>(SlotBase() + fix.slot) - (dst + fix.offset + 4);
        if (delta < INT32_MIN || delta > INT32_MAX) return nullptr;
        const int32_t disp = static_cast<int32_t>(delta);
        std::memcpy(dst + fix.offset, &disp, sizeof(disp));
    }
#ifdef _WIN32
    FlushInstructionCache(GetCurrentProcess(), dst, size);
#else
    __builtin___clear_cache(reinterpret_cast<char*>(dst), reinterpret_cast<char*>(dst + size));
#endif
    m_used = aligned + size;
    return dst;
}

size_t ExecutableArena::UsedBytes() const {
    std::lock_guard lock(m_mutex);
    return m_used;
}

// ---- AotDispatchTable ------------------------------------------------------------------------

const AotDispatchTable::Target* AotDispatchTable::Find(uint64_t pc) const noexcept {
    const Target* node = Bucket(pc).load(std::memory_order_acquire);
    while (node && node->pc != pc) node = node->next.load(std::memory_order_acquire);
    return node;
}

void AotDispatchTable::Publish(const Target& target) {
    if (target.pc == kEmptyKey || target.pc == kTombstoneKey || !target.host) return;
    std::lock_guard lock(m_write_mutex);
    Link* link = &Bucket(target.pc);
    const Target* node = link->load(std::memory_order_relaxed);
    while (node && node->pc != target.pc) {
        link = &node->next;
        node = link->load(std::memory_order_relaxed);
    }
    if (node == &target) {
        return;
    }
    if (!node) ++m_count;
    // Keep the first published address hot. Replace an existing PC in place
    // so readers see either complete descriptor with no transient gap.
    target.next.store(node ? node->next.load(std::memory_order_relaxed) : nullptr, std::memory_order_relaxed);
    link->store(&target, std::memory_order_release);
}

void AotDispatchTable::Revoke(uint64_t pc) {
    std::lock_guard lock(m_write_mutex);
    Link* link = &Bucket(pc);
    while (const Target* node = link->load(std::memory_order_relaxed)) {
        if (node->pc == pc) {
            link->store(node->next.load(std::memory_order_relaxed), std::memory_order_release);
            --m_count;
            return;
        }
        link = &node->next;
    }
}

size_t AotDispatchTable::RevokeRange(uint64_t guest_addr, uint64_t size) {
    if (!size) return 0;
    std::lock_guard lock(m_write_mutex);
    size_t removed = 0;
    for (size_t i = 0; i < kFastCount; ++i) {
        Link* link = &m_fast[i];
        while (const Target* node = link->load(std::memory_order_relaxed)) {
            if (node->pc >= guest_addr && node->pc - guest_addr < size) {
                link->store(node->next.load(std::memory_order_relaxed), std::memory_order_release);
                ++removed;
            } else {
                link = &node->next;
            }
        }
    }
    m_count -= removed;
    return removed;
}

void AotDispatchTable::Clear() {
    std::lock_guard lock(m_write_mutex);
    if (!m_count) return;
    for (size_t i = 0; i < kFastCount; ++i) {
        m_fast[i].store(nullptr, std::memory_order_release);
    }
    m_count = 0;
}

size_t AotDispatchTable::Size() const {
    std::lock_guard lock(m_write_mutex);
    return m_count;
}

// ---- AotSlotTable ----------------------------------------------------------------------------

namespace {

// Emits a 31-byte x86-64 fallback stub:
//   mov rax, target_pc
//   mov qword [r15 + 256], rax      ; st->pc = target_pc
//   mov dword [r15 + 268], 4        ; st->exit = AotExitUnsupported
//   xor eax, eax
//   ret
void EmitMissingTargetStubBytes(uint64_t target_pc, uint8_t out[31]) {
    out[0] = 0x48;
    out[1] = 0xB8;
    std::memcpy(out + 2, &target_pc, sizeof(target_pc));
    static constexpr uint8_t kTail[21] = {
        0x49, 0x89, 0x87, 0x00, 0x01, 0x00, 0x00,              // mov [r15 + 0x100], rax
        0x41, 0xC7, 0x87, 0x0C, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,  // mov dword [r15 + 0x10C], 4
        0x31, 0xC0,                                            // xor eax, eax
        0xC3,                                                  // ret
    };
    std::memcpy(out + 10, kTail, sizeof(kTail));
}

thread_local AotBackgroundTier* g_active_tier = nullptr;

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
LONG CALLBACK AotVectoredExceptionHandler(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    AotBackgroundTier* tier = g_active_tier;
    if (!tier) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const uintptr_t rip = static_cast<uintptr_t>(ep->ContextRecord->Rip);
    if (!tier->ContainsCodeAddress(reinterpret_cast<const void*>(rip))) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    uintptr_t code_base = 0;
    uint64_t owner_pc = 0;
    Fault::Site site;
    if (!tier->FindTrapSite(rip, code_base, site, &owner_pc)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Redo the access through the memory system and step over it
    if (!Fault::Emulate(*ep->ContextRecord, site, code_base)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    tier->NoteFault(rip, owner_pc, site);
    return EXCEPTION_CONTINUE_EXECUTION;
}
#elif (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
std::mutex g_posix_sig_mutex;
size_t g_posix_sig_refs = 0;
struct sigaction g_prev_sa_segv{};
#ifdef __APPLE__
struct sigaction g_prev_sa_bus{};
#endif

void AotPosixSigAction(int sig, siginfo_t* info, void* raw_ctx) {
    if (raw_ctx != nullptr) {
        if (AotBackgroundTier* tier = g_active_tier) {
            ucontext_t* uc = static_cast<ucontext_t*>(raw_ctx);
#if defined(__APPLE__)
            const uintptr_t rip = static_cast<uintptr_t>(uc->uc_mcontext->__ss.__rip);
#else
            const uintptr_t rip = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
#endif
            if (tier->ContainsCodeAddress(reinterpret_cast<const void*>(rip))) {
                uintptr_t code_base = 0;
                uint64_t owner_pc = 0;
                Fault::Site site;
                if (tier->FindTrapSite(rip, code_base, site, &owner_pc) && Fault::EmulatePosix(*uc, site, code_base)) {
                    tier->NoteFault(rip, owner_pc, site);
                    return;
                }
            }
        }
    }

#ifdef __APPLE__
    const struct sigaction& prev = (sig == SIGBUS) ? g_prev_sa_bus : g_prev_sa_segv;
#else
    const struct sigaction& prev = g_prev_sa_segv;
#endif
    if ((prev.sa_flags & SA_SIGINFO) && prev.sa_sigaction != nullptr) {
        prev.sa_sigaction(sig, info, raw_ctx);
        return;
    }
    if (prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN) {
        prev.sa_handler(sig);
        return;
    }
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, nullptr);
    raise(sig);
}

bool InstallPosixFaultHandler() {
    std::lock_guard lock(g_posix_sig_mutex);
    if (g_posix_sig_refs > 0) {
        ++g_posix_sig_refs;
        return true;
    }
    struct sigaction sa{};
    sa.sa_sigaction = &AotPosixSigAction;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &g_prev_sa_segv) != 0) {
        return false;
    }
#ifdef __APPLE__
    if (sigaction(SIGBUS, &sa, &g_prev_sa_bus) != 0) {
        sigaction(SIGSEGV, &g_prev_sa_segv, nullptr);
        return false;
    }
#endif
    ++g_posix_sig_refs;
    return true;
}

void UninstallPosixFaultHandler() {
    std::lock_guard lock(g_posix_sig_mutex);
    if (g_posix_sig_refs == 0 || --g_posix_sig_refs != 0) {
        return;
    }
    sigaction(SIGSEGV, &g_prev_sa_segv, nullptr);
#ifdef __APPLE__
    sigaction(SIGBUS, &g_prev_sa_bus, nullptr);
#endif
}
#endif

}  // namespace

uint32_t AotSlotTable::GetOrAllocDirectSlot(uint64_t target_pc, ExecutableArena& arena,
                                            const AotDispatchTable& dispatch) {
    std::lock_guard lock(m_mutex);
    if (std::unordered_map<uint64_t, DirectEntry>::iterator it = m_direct_by_pc.find(target_pc); it != m_direct_by_pc.end()) {
        return it->second.slot;
    }
    if (!m_slots || m_next_slot >= kMaxSlots) {
        return ~uint32_t{0};
    }
    uint8_t stub_bytes[31]{};
    EmitMissingTargetStubBytes(target_pc, stub_bytes);
    const uint8_t* stub = arena.Place(stub_bytes, sizeof(stub_bytes));
    if (!stub) {
        return ~uint32_t{0};
    }
    const uint32_t slot = static_cast<uint32_t>(m_next_slot++);
    const AotDispatchTable::Target* existing = dispatch.Find(target_pc);
    const uint8_t* bound = existing ? (existing->fast_host ? existing->fast_host : existing->host) : stub;
    const uint64_t initial = reinterpret_cast<uint64_t>(bound);
    std::atomic_ref<uint64_t>(m_slots[slot]).store(initial, std::memory_order_release);
    m_direct_by_pc.emplace(target_pc, DirectEntry{slot, stub});
    return slot;
}

void AotSlotTable::BindTarget(uint64_t guest_pc, const uint8_t* host_ptr) {
    if (!host_ptr) return;
    std::lock_guard lock(m_mutex);
    if (std::unordered_map<uint64_t, DirectEntry>::iterator it = m_direct_by_pc.find(guest_pc); it != m_direct_by_pc.end()) {
        std::atomic_ref<uint64_t>(m_slots[it->second.slot])
            .store(reinterpret_cast<uint64_t>(host_ptr), std::memory_order_release);
    }
}

void AotSlotTable::UnbindTarget(uint64_t pc) {
    std::lock_guard lock(m_mutex);
    if (std::unordered_map<uint64_t, DirectEntry>::iterator it = m_direct_by_pc.find(pc); it != m_direct_by_pc.end()) {
        const DirectEntry& entry = it->second;
        std::atomic_ref<uint64_t>(m_slots[entry.slot])
            .store(reinterpret_cast<uint64_t>(entry.fallback_stub), std::memory_order_release);
    }
}

void AotSlotTable::UnbindAll() {
    std::lock_guard lock(m_mutex);
    for (const auto& [pc, entry] : m_direct_by_pc) {
        (void)pc;
        std::atomic_ref<uint64_t>(m_slots[entry.slot])
            .store(reinterpret_cast<uint64_t>(entry.fallback_stub), std::memory_order_release);
    }
}

// ---- AotBackgroundTier -----------------------------------------------------------------------

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
// Diagnostic only. Sample the threads which actually entered this tier.
// Attribute by host RIP, including nested calls and mid-function hot loops,
// independently of guest polls. Never hold a suspended thread during I/O,
// allocation or lock acquisition. Keep FPS runs separate from sampling.
struct AotBackgroundTier::HostSampler {
    explicit HostSampler(FILE* out) : file(out), worker([this] { Run(); }) {}
    ~HostSampler() {
        Stop();
        for (HANDLE handle : threads) CloseHandle(handle);
        std::fclose(file);
    }

    void Stop() {
        stop.store(true, std::memory_order_release);
        if (worker.joinable()) worker.join();
    }

    void RegisterThread() {
        static thread_local uint64_t registered = 0;
        if (registered == id) return;
        HANDLE thread{};
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread,
                             THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | SYNCHRONIZE, FALSE, 0)) return;
        std::lock_guard lock(mutex);
        threads.push_back(thread);
        registered = id;
    }

    void Record(const uint8_t* code, const PlacedCode* placement) {
        std::lock_guard lock(mutex);
        regions.emplace(reinterpret_cast<uintptr_t>(code), placement);
    }

    void Run() {
        std::vector<HANDLE> current;
        while (!stop.load(std::memory_order_acquire)) {
            Sleep(2);
            {
                std::lock_guard lock(mutex);
                current = threads;
            }
            for (HANDLE handle : current) {
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL;
                if (WaitForSingleObject(handle, 0) != WAIT_TIMEOUT || SuspendThread(handle) == DWORD(-1)) continue;
                const BOOL ok = GetThreadContext(handle, &ctx);
                ResumeThread(handle);
                if (!ok) continue;
                const double time = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
                uintptr_t start;
                const PlacedCode* placement;
                {
                    std::lock_guard lock(mutex);
                    std::map<uintptr_t, const PlacedCode*>::iterator it = regions.upper_bound(ctx.Rip);
                    if (it == regions.begin()) continue;
                    --it;
                    start = it->first;
                    placement = it->second;
                }
                const uint64_t offset = ctx.Rip - start;
                const size_t size = size_t(placement->entry->CodeSize());
                if (offset >= size) continue;
                std::fprintf(file, "%.6f,%llx,%zu,%u,%zu,", time, (unsigned long long)placement->target.pc,
                             size, placement->target.guest_insts, size_t(offset));
                const uint8_t* code = reinterpret_cast<const uint8_t*>(start);
                for (uint64_t pos = offset; pos < size && pos < offset + 15; ++pos)
                    std::fprintf(file, "%02x", unsigned(code[pos]));
                std::fputc('\n', file);
            }
        }
        std::fflush(file);
    }

    inline static std::atomic<uint64_t> next_id{1};
    const uint64_t id = next_id.fetch_add(1, std::memory_order_relaxed);
    FILE* file;
    std::atomic<bool> stop{false};
    std::mutex mutex;
    std::vector<HANDLE> threads;
    std::map<uintptr_t, const PlacedCode*> regions;
    std::thread worker;
};
#endif

AotBackgroundTier::AotBackgroundTier(BackgroundTierOptions opts, CompileCallback compile_fn)
    : m_opts(std::move(opts)),
      m_compile_fn(std::move(compile_fn)),
      m_arena(m_opts.code_arena_bytes, AotSlotTable::kMaxSlots * sizeof(uint64_t)),
      m_store(m_opts.cache_dir, m_opts.cache_config, m_opts.max_ram_cache_bytes),
      m_profiler(m_opts.hot_threshold, m_opts.max_tracked, m_opts.chain_threshold, m_opts.late_threshold),
      m_slot_table(m_arena.SlotBase()),
      m_trap_heads(std::make_unique<TrapHead[]>(m_arena.Base() ? m_arena.CapacityBytes() / kTrapBucketBytes + 1 : 0)) {
    const uint32_t nworkers = std::max<uint32_t>(1, m_opts.worker_threads);
    m_workers.reserve(nworkers);
    for (uint32_t i = 0; i < nworkers; ++i) {
        m_workers.emplace_back([this] { WorkerLoop(); });
    }
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    if (const char* path = std::getenv("NXEMU_AOT_HOST_PROFILE"); path && *path) {
        if (std::FILE* file = std::fopen(path, "a")) m_sampler = std::make_unique<HostSampler>(file);
    }
    // Register last (First == 0) so HostMemory's GPU page-fault handler runs first.
    m_veh_handle = AddVectoredExceptionHandler(0, &AotVectoredExceptionHandler);
#elif (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
    m_posix_fault_installed = InstallPosixFaultHandler();
#endif
}

AotBackgroundTier::~AotBackgroundTier() {
    Shutdown();
}

// Keep secondary entries out of the hot dispatch table until promoted.
// No native body, trap table or disk cache entry is copied for an adapter.
void AotBackgroundTier::IndexResumes(const PlacedCode& owner) {
    if (!(m_opts.cache_config.ir_options & IrOptResumeEntries)) return;
    for (const AotResumeSite& site : owner.entry->resume_sites) {
        const uint64_t pc = owner.module_base + site.guest_pc_offset;
        if (!m_dispatch.Lookup(pc)) m_resumes.try_emplace(pc, ResumeCandidate{&owner, &site});
    }
}

bool AotBackgroundTier::BindResume(uint64_t guest_pc) {
    const std::unordered_map<uint64_t, ResumeCandidate>::iterator it = m_resumes.find(guest_pc);
    if (it == m_resumes.end() || m_dispatch.Lookup(guest_pc)) return false;
    ResumeCandidate& candidate = it->second;
    const PlacedCode& owner = *candidate.owner;
    const uint8_t* base = owner.target.host - owner.entry->entry_offset;
    const uint64_t block = reinterpret_cast<uint64_t>(base + candidate.site->block_offset);
    const uint64_t prologue = reinterpret_cast<uint64_t>(base + candidate.site->prologue_offset);
    // mov rax,block / mov rcx,guest_pc / mov rdx,prologue / jmp rdx
    uint8_t adapter[32]{};
    adapter[0] = adapter[10] = adapter[20] = 0x48;
    adapter[1] = 0xb8;
    adapter[11] = 0xb9;
    adapter[21] = 0xba;
    adapter[30] = 0xff;
    adapter[31] = 0xe2;
    std::memcpy(adapter + 2, &block, 8);
    std::memcpy(adapter + 12, &guest_pc, 8);
    std::memcpy(adapter + 22, &prologue, 8);
    const uint8_t* host = m_arena.Place(adapter, sizeof(adapter));
    if (!host) return false;
    AotDispatchTable::Target& target = m_adapters.emplace_back();
    target.pc = guest_pc;
    target.host = host;
    target.resume = true;
    candidate.bound = &target;
    m_dispatch.Publish(target);
    m_slot_table.BindTarget(guest_pc, host);
    m_profiler.MarkCompiled(guest_pc);
    return true;
}

bool AotBackgroundTier::HasEntryOrResume(uint64_t guest_pc) {
    if (m_dispatch.Lookup(guest_pc)) return true;
    if (!(m_opts.cache_config.ir_options & IrOptResumeEntries)) return false;
    std::lock_guard lock(m_placed_mutex);
    return BindResume(guest_pc);
}

void AotBackgroundTier::DropResumes(const PlacedCode& owner) {
    for (const AotResumeSite& site : owner.entry->resume_sites) {
        const uint64_t pc = owner.module_base + site.guest_pc_offset;
        const std::unordered_map<uint64_t, ResumeCandidate>::iterator it = m_resumes.find(pc);
        if (it == m_resumes.end() || it->second.owner != &owner) continue;
        if (it->second.bound && m_dispatch.Find(pc) == it->second.bound) {
            m_dispatch.Revoke(pc);
            m_slot_table.UnbindTarget(pc);
            m_profiler.Forget(pc);
        }
        m_resumes.erase(it);
    }
}

bool AotBackgroundTier::PublishEntry(uint64_t guest_pc, uint64_t module_base, std::shared_ptr<AotEntry>& shared) {
    AotEntry& entry = *shared;
    if (entry.entry_offset >= entry.code.size() || entry.fast_entry_offset >= entry.code.size()) return false;
    // Validate relocations and normalize their 4-byte placeholders before hashing/placement so
    // code reloaded from disk and code reconstructed from ExecutableArena are identical.
    for (const AotRelocation& r : entry.relocations) {
        if (r.kind != RelocKind::RipSlot || r.addend != 0 || r.target_index >= entry.slots.size() ||
            size_t(r.code_offset) + 4 > entry.code.size()) return false;
        const AotSlot& slot = entry.slots[r.target_index];
        if (slot.slot_index != r.target_index || slot.reserved > 1 ||
            (slot.kind != SlotKind::DirectCall && slot.kind != SlotKind::TailCall)) return false;
        static constexpr uint32_t kZeroDisp = 0;
        std::memcpy(entry.code.data() + r.code_offset, &kZeroDisp, sizeof(kZeroDisp));
    }
    uint32_t previous = 0;
    for (const AotTrapSite& ts : entry.trap_sites) {
        if (ts.host_offset < previous || ts.host_offset >= entry.code.size() ||
            ts.resume_offset >= entry.code.size() || ts.va_reg >= 16 || ts.data_reg >= 16) return false;
        previous = ts.host_offset + 1;
    }
    entry.code_hash = HashBytes64(entry.code.data(), entry.code.size());

    // The arena is never freed (other cores may still run its code), so the same compiled
    // function published again (after ClearAll) reuses its placed copy and its slots.
    std::deque<PlacedCode>& placed_list = m_placed[guest_pc];
    for (const PlacedCode& pc : placed_list) {
        if (pc.module_base == module_base && pc.entry->SameCompiledBody(entry)) {
            entry.placed_code = pc.entry->placed_code;
            entry.placed_code_size = pc.entry->placed_code_size;
            std::vector<uint8_t>{}.swap(entry.code);
            m_dispatch.Publish(pc.target);
            m_slot_table.BindTarget(guest_pc, pc.target.fast_host ? pc.target.fast_host : pc.target.host);
            m_profiler.MarkCompiled(guest_pc);
            const std::unordered_map<uint64_t, const PlacedCode*>::iterator prev = m_live.find(guest_pc);
            if (prev != m_live.end()) {
                if (prev->second != &pc) DropResumes(*prev->second);
                UnindexLivePages(guest_pc, *prev->second);
            }
            m_live[guest_pc] = &pc;
            IndexLivePages(guest_pc, pc);
            IndexResumes(pc);
            return true;
        }
    }
    // The compiler numbers slots densely. Resolve only referenced targets:
    // inlining can leave unused slots, which need neither a stub nor a binding.
    std::vector<ExecutableArena::SlotFixup> fixups;
    fixups.reserve(entry.relocations.size());
    for (const AotRelocation& r : entry.relocations) {
        const AotSlot& slot = entry.slots[r.target_index];
        const uint64_t target_pc = (slot.reserved ? module_base : 0) + slot.target_module_offset;
        const uint32_t global = m_slot_table.GetOrAllocDirectSlot(target_pc, m_arena, m_dispatch);
        if (global == ~uint32_t{0}) return false;
        fixups.push_back({r.code_offset, global});
    }
    const size_t code_size = entry.code.size();
    const uint8_t* placed = m_arena.Place(entry.code.data(), code_size, fixups);
    if (!placed) return false;
    // Release the duplicate heap code buffer now that the arena owns the placed bytes.
    entry.placed_code = placed;
    entry.placed_code_size = static_cast<uint32_t>(code_size);
    std::vector<uint8_t>{}.swap(entry.code);
    entry.guest_ranges.shrink_to_fit();
    entry.slots.shrink_to_fit();
    entry.relocations.shrink_to_fit();
    entry.trap_sites.shrink_to_fit();
    entry.resume_sites.shrink_to_fit();
    entry.exit_sites.shrink_to_fit();

    const uint8_t* host_entry = placed + entry.entry_offset;
    const uint8_t* host_fast_entry = entry.fast_entry_offset ? placed + entry.fast_entry_offset : host_entry;
    PlacedCode& placed_code = placed_list.emplace_back();
    placed_code.module_base = module_base;
    placed_code.entry = shared;
    placed_code.target.pc = guest_pc;
    placed_code.target.host = host_entry;
    placed_code.target.fast_host = host_fast_entry;
    placed_code.target.guest_insts = entry.guest_inst_count;
    if (!entry.trap_sites.empty()) {
        placed_code.previous_trapped = m_last_trapped;
        m_last_trapped = &placed_code;
        const size_t start = placed - m_arena.Base();
        const size_t last = (start + code_size - 1) / kTrapBucketBytes;
        for (size_t i = start / kTrapBucketBytes; i <= last; ++i) {
            m_trap_heads[i].store(&placed_code, std::memory_order_release);
        }
    }
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    if (m_sampler) m_sampler->Record(placed, &placed_code);
#endif
    const std::unordered_map<uint64_t, const PlacedCode*>::iterator prev = m_live.find(guest_pc);
    if (prev != m_live.end()) {
        // The replaced copy owns resume adapters: an invalidation of the new copy would miss them
        DropResumes(*prev->second);
        UnindexLivePages(guest_pc, *prev->second);
    }
    m_live[guest_pc] = &placed_list.back();
    IndexLivePages(guest_pc, placed_list.back());
    m_dispatch.Publish(placed_list.back().target);
    IndexResumes(placed_code);
    m_slot_table.BindTarget(guest_pc, host_fast_entry);
    m_profiler.MarkCompiled(guest_pc);
    return true;
}

size_t AotBackgroundTier::RegisterModule(uint64_t base_addr, uint64_t size, const AotModuleKey& key, CallTargets targets) {
    // Revoke any previously published functions if a module is reloaded over an overlapping VA range.
    {
        std::lock_guard app_lock(m_app_mutex);
        if (std::find(m_session_modules.begin(), m_session_modules.end(), key) == m_session_modules.end()) {
            m_session_modules.push_back(key);
        }
    }
    std::lock_guard lock(m_placed_mutex);
    (void)InvalidateLocked(base_addr, size);
    m_profiler.RegisterModule(base_addr, size, key, std::move(targets));
    // Per-function hashes cannot validate callers outside the compiled ranges.
    if (m_opts.cache_config.ir_options & IrOptVerifiedAbi) return 0;
    std::vector<uint8_t> text;
    const auto valid_range = [&](const AotCodeRange& r) {
        if (!r.size || r.size > size || r.module_offset > size - r.size) return false;
        if (!m_opts.read_code_block) return true;
        if (r.size > 65536 * 4) return false;
        text.resize(r.size);
        return m_opts.read_code_block(base_addr + r.module_offset, text.data(), r.size) &&
               HashBytes64(text.data(), text.size()) == r.content_hash;
    };
    size_t published = 0;
    m_store.ReadModule(key, [&](AotEntry&& e) {
        if (m_opts.read_code_block && e.guest_ranges.empty()) return;
        if (std::any_of(e.resume_sites.begin(), e.resume_sites.end(), [&](const AotResumeSite& site) {
                return site.guest_pc_offset >= size || (site.guest_pc_offset & 3) ||
                       site.block_offset >= e.code.size() || site.prologue_offset >= e.code.size();
            })) return;
        if (e.module_offset < size && std::all_of(e.guest_ranges.begin(), e.guest_ranges.end(), valid_range)) {
            const uint64_t guest_pc = base_addr + e.module_offset;
            std::shared_ptr<AotEntry> shared = std::make_shared<AotEntry>(std::move(e));
            if (!PublishEntry(guest_pc, base_addr, shared)) return;
            m_store.PutShared(key, std::move(shared));
            ++published;
        }
    });
    m_loaded_from_disk.fetch_add(published, std::memory_order_relaxed);
    QueueRecipe(base_addr, size, key);
    return published;
}

void AotBackgroundTier::QueueRecipe(uint64_t base_addr, uint64_t size, const AotModuleKey& key) {
    if (!m_opts.use_recipes) return;
    AotRecipe recipe;
    if (!ReadRecipeFile(m_store.RecipePath(key), recipe) || recipe.key != key) return;
    // Checks name accesses of one code generator's translation
    const bool same_codegen = recipe.codegen_id == m_opts.cache_config.codegen_id &&
                              recipe.codegen_version == m_opts.cache_config.codegen_version;
    std::lock_guard lock(m_queue_mutex);
    if (m_stop) return;
    for (AotRecipeEntry& e : recipe.entries) {
        if (e.module_offset >= size || m_dispatch.Lookup(base_addr + e.module_offset)) continue;
        RecipeWork work{base_addr + e.module_offset, key, {}};
        if (same_codegen) work.checked_sites = std::move(e.checked_sites);
        m_recipe_queue.push_back(std::move(work));
    }
    m_queue_cv.notify_all();
}

bool AotBackgroundTier::PopJobLocked(HotFunctionJob& job) {
    if (!m_queue.empty()) {
        job = std::move(m_queue.front());
        m_queue.pop_front();
        return true;
    }
    while (!m_recipe_queue.empty()) {
        RecipeWork work = std::move(m_recipe_queue.front());
        m_recipe_queue.pop_front();
        // Already compiled because it became hot, or its module left
        if (m_dispatch.Lookup(work.guest_pc)) continue;
        std::optional<HotFunctionJob> resolved = m_profiler.ResolveAddress(work.guest_pc);
        if (!resolved || resolved->module_key != work.key) continue;
        job = std::move(*resolved);
        job.from_recipe = true;
        job.checked_sites = std::move(work.checked_sites);
        return true;
    }
    return false;
}

bool AotBackgroundTier::SaveRecipe(const AotModuleKey& key) {
    AotRecipe recipe;
    recipe.key = key;
    recipe.codegen_id = m_opts.cache_config.codegen_id;
    recipe.codegen_version = m_opts.cache_config.codegen_version;
    m_store.ForEachEntry(key, [&](const AotEntry& e) {
        AotRecipeEntry r{e.module_offset, {}};
        for (const AotTrapSite& site : e.trap_sites) {
            if (site.id & Fault::kSiteChecked) r.checked_sites.push_back(site.id & ~Fault::kSiteChecked);
        }
        std::sort(r.checked_sites.begin(), r.checked_sites.end());
        r.checked_sites.erase(std::unique(r.checked_sites.begin(), r.checked_sites.end()), r.checked_sites.end());
        recipe.entries.push_back(std::move(r));
    });
    std::sort(recipe.entries.begin(), recipe.entries.end(),
              [](const AotRecipeEntry& a, const AotRecipeEntry& b) { return a.module_offset < b.module_offset; });
    const std::filesystem::path path = m_store.RecipePath(key);
    // Functions evicted from RAM, or compiled by an older build, stay in the recipe
    AotRecipe on_disk;
    if (ReadRecipeFile(path, on_disk) && on_disk.key == key) {
        MergeRecipe(recipe, on_disk);
        if (recipe.entries == on_disk.entries && recipe.codegen_id == on_disk.codegen_id &&
            recipe.codegen_version == on_disk.codegen_version) {
            return true;
        }
    }
    return !recipe.entries.empty() && WriteRecipeFile(path, recipe);
}

void AotBackgroundTier::UnregisterModule(uint64_t base_addr, uint64_t size) {
    std::lock_guard lock(m_placed_mutex);
    // Leave the profiler first: the invalidation then finds no module to erase from the cache.
    m_profiler.UnregisterModule(base_addr);
    (void)InvalidateLocked(base_addr, size);
    std::lock_guard qlock(m_queue_mutex);
    std::erase_if(m_recipe_queue, [&](const RecipeWork& w) { return w.guest_pc - base_addr < size; });
}

const uint8_t* AotBackgroundTier::LookupOrProfile(uint64_t guest_pc, bool from_compiled) {
    if (const uint8_t* ptr = m_dispatch.Lookup(guest_pc)) {
        return ptr;
    }
    // A prepared resume site (loop header, after a call) is bound at once: the core stopped
    // there (preemption, chain budget, return without a native frame) and would otherwise go on
    // in Dynarmic.
    if (HasEntryOrResume(guest_pc)) {
        return m_dispatch.Lookup(guest_pc);
    }
    const uint64_t generation = m_generation.load();
    if (std::optional<HotFunctionJob> job = m_profiler.RecordCall(guest_pc, from_compiled)) {
        std::lock_guard lock(m_queue_mutex);
        if (!m_stop && generation == m_generation.load() && m_queue.size() < m_opts.max_pending_jobs) {
            m_queue.push_back(std::move(*job));
            m_queue_cv.notify_one();
        } else if (!m_stop) {
            m_profiler.Retry(guest_pc);
        }
    }
    return nullptr;
}

size_t AotBackgroundTier::InvalidateRange(uint64_t guest_addr, uint64_t size) {
    std::lock_guard lock(m_placed_mutex);
    return InvalidateLocked(guest_addr, size);
}

bool AotBackgroundTier::Change::Overlaps(uint64_t start, uint64_t bytes) const {
    return !size || (start >= address ? start - address < size : address - start < bytes);
}

bool AotBackgroundTier::Change::Affects(uint64_t pc, uint64_t base, const AotEntry& entry) const {
    if (Overlaps(pc, 4)) return true;
    return std::any_of(entry.guest_ranges.begin(), entry.guest_ranges.end(), [&](const AotCodeRange& r) {
        return r.size && Overlaps(base + r.module_offset, r.size);
    });
}

void AotBackgroundTier::IndexLivePages(uint64_t guest_pc, const PlacedCode& placed) {
    std::vector<uint64_t> pages;
    pages.push_back(guest_pc >> 12);
    for (const AotCodeRange& r : placed.entry->guest_ranges) {
        if (!r.size) continue;
        const uint64_t start = placed.module_base + r.module_offset;
        const uint64_t last = start + r.size - 1;
        for (uint64_t p = start >> 12; p <= (last >> 12); ++p) {
            pages.push_back(p);
        }
    }
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    for (uint64_t p : pages) {
        m_page_live[p].push_back(guest_pc);
    }
}

void AotBackgroundTier::UnindexLivePages(uint64_t guest_pc, const PlacedCode& placed) {
    std::vector<uint64_t> pages;
    pages.push_back(guest_pc >> 12);
    for (const AotCodeRange& r : placed.entry->guest_ranges) {
        if (!r.size) continue;
        const uint64_t start = placed.module_base + r.module_offset;
        const uint64_t last = start + r.size - 1;
        for (uint64_t p = start >> 12; p <= (last >> 12); ++p) {
            pages.push_back(p);
        }
    }
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    for (uint64_t p : pages) {
        const std::unordered_map<uint64_t, std::vector<uint64_t>>::iterator it = m_page_live.find(p);
        if (it == m_page_live.end()) continue;
        std::vector<uint64_t>& vec = it->second;
        vec.erase(std::remove(vec.begin(), vec.end(), guest_pc), vec.end());
        if (vec.empty()) {
            m_page_live.erase(it);
        }
    }
}

size_t AotBackgroundTier::InvalidateLocked(uint64_t guest_addr, uint64_t size) {
    if (!size) return 0;
    if ((m_opts.cache_config.ir_options & IrOptVerifiedAbi) && !m_abi_revoked &&
        m_profiler.OverlapsModule(guest_addr, size)) {
        // A patch may add a new caller anywhere. Discard in-flight results too,
        // and use strict register preservation for the rest of this tier.
        const size_t count = m_live.size();
        ClearLocked();
        return count;
    }
    const Change change{guest_addr, size};
    size_t revoked = 0;
    const auto revoke_pc = [&](uint64_t pc, const PlacedCode& placed) {
        DropResumes(placed);
        UnindexLivePages(pc, placed);
        m_dispatch.Revoke(pc);
        m_slot_table.UnbindTarget(pc);
        m_profiler.Forget(pc);
        if (std::optional<HotFunctionJob> mod = m_profiler.ResolveAddress(pc)) {
            m_store.Erase(mod->module_key, mod->module_offset);
            std::lock_guard lock(m_dirty_mutex);
            m_dirty_modules[mod->module_key] = true;
        }
        ++revoked;
    };
    // A patched block may be far from the function entry. For small/medium ranges
    // (such as 64-byte IC IVAU invalidations), consult the 4 KiB page index instead
    // of scanning every live function.
    const uint64_t end = (guest_addr > (std::numeric_limits<uint64_t>::max)() - size)
                             ? (std::numeric_limits<uint64_t>::max)()
                             : guest_addr + size;
    const uint64_t first_page = guest_addr >> 12;
    const uint64_t last_page = (end - 1) >> 12;
    if (last_page - first_page < 256) {
        std::vector<uint64_t> candidates;
        for (uint64_t p = first_page; p <= last_page; ++p) {
            const std::unordered_map<uint64_t, std::vector<uint64_t>>::const_iterator pit = m_page_live.find(p);
            if (pit != m_page_live.end()) {
                candidates.insert(candidates.end(), pit->second.begin(), pit->second.end());
            }
        }
        if (candidates.size() > 1) {
            std::sort(candidates.begin(), candidates.end());
            candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
        }
        for (uint64_t pc : candidates) {
            const std::unordered_map<uint64_t, const PlacedCode*>::iterator it = m_live.find(pc);
            if (it == m_live.end()) continue;
            const PlacedCode& placed = *it->second;
            if (!change.Affects(pc, placed.module_base, *placed.entry)) continue;
            revoke_pc(pc, placed);
            m_live.erase(it);
        }
    } else {
        for (std::unordered_map<uint64_t, const PlacedCode*>::iterator it = m_live.begin(); it != m_live.end();) {
            const PlacedCode& placed = *it->second;
            const uint64_t pc = it->first;
            if (!change.Affects(pc, placed.module_base, *placed.entry)) {
                ++it;
                continue;
            }
            revoke_pc(pc, placed);
            it = m_live.erase(it);
        }
    }
    m_profiler.InvalidateRange(guest_addr, size);
    {
        std::lock_guard lock(m_queue_mutex);
        m_changes[m_generation.load() % m_changes.size()] = change;
        ++m_generation;
        std::erase_if(m_queue, [&](const HotFunctionJob& job) { return change.Overlaps(job.guest_pc, 4); });
        if (m_queue.empty() && !m_active_workers) m_idle_cv.notify_all();
    }
    return revoked;
}

void AotBackgroundTier::ClearAll() {
    std::lock_guard lock(m_placed_mutex);
    ClearLocked();
}

void AotBackgroundTier::ClearLocked() {
    {
        std::lock_guard qlock(m_queue_mutex);
        m_abi_revoked = true;
        m_changes[m_generation.load() % m_changes.size()] = {};
        ++m_generation;
        m_queue.clear();
        m_recipe_queue.clear();
        if (!m_active_workers) m_idle_cv.notify_all();
    }
    m_dispatch.Clear();
    m_slot_table.UnbindAll();
    m_live.clear();
    m_page_live.clear();
    m_resumes.clear();
    m_profiler.ResetTracking();
}

bool AotBackgroundTier::InstallTrampoline(const uint8_t* code, size_t size, std::span<const uint8_t> checked_access) {
    // Never enter code that depends on a fault handler we failed to install.
    if (m_opts.cache_config.ir_options & IrOptFastmemTrap) {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        if (!m_veh_handle) return false;
#elif (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
        if (!m_posix_fault_installed) return false;
#else
        return false;
#endif
    }
    const uint8_t* placed = m_arena.Place(code, size);
    if (!placed) return false;
    if (!checked_access.empty()) {
        m_checked_access = m_arena.Place(checked_access.data(), checked_access.size());
        if (!m_checked_access) return false;
    }
    m_trampoline = reinterpret_cast<HostTrampolineFn>(const_cast<uint8_t*>(placed));
    return true;
}

uint64_t AotBackgroundTier::ExecuteRaw(void* guest_state, uint8_t* membase, const uint8_t* host_entry) {
    if (!m_trampoline || !guest_state || !membase || !host_entry) return 0;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    if (m_sampler) m_sampler->RegisterThread();
#endif
    AotBackgroundTier* prev = g_active_tier;
    g_active_tier = this;
    const uint64_t next_pc = m_trampoline(guest_state, membase, host_entry);
    g_active_tier = prev;
    return next_pc;
}

bool AotBackgroundTier::FindTrapSite(uintptr_t faulting_rip, uintptr_t& code_base, Fault::Site& site,
                                     uint64_t* owner_pc) const {
    const uintptr_t relative = faulting_rip - reinterpret_cast<uintptr_t>(m_arena.Base());
    if (!m_arena.Base() || relative >= m_arena.CapacityBytes()) return false;
    const PlacedCode* blob = m_trap_heads[relative / kTrapBucketBytes].load(std::memory_order_acquire);
    while (blob) {
        code_base = reinterpret_cast<uintptr_t>(blob->target.host) - blob->entry->entry_offset;
        if (code_base <= faulting_rip) break;
        blob = blob->previous_trapped;
    }
    if (!blob) return false;
    const uintptr_t offset = faulting_rip - code_base;
    const std::vector<AotTrapSite>& sites = blob->entry->trap_sites;
    const std::vector<AotTrapSite>::const_iterator ts = std::lower_bound(sites.begin(), sites.end(), offset,
                                     [](const AotTrapSite& t, uintptr_t off) { return t.host_offset < off; });
    if (ts == sites.end() || ts->host_offset != offset) return false;
    site = {ts->host_offset, ts->resume_offset, ts->kind, ts->bytes, ts->va_reg, ts->data_reg, ts->disp, ts->imm,
            ts->id};
    if (owner_pc) *owner_pc = blob->target.pc;
    return true;
}

void AotBackgroundTier::NoteFault(uintptr_t rip, uint64_t owner_pc, const Fault::Site& site) {
    if (!site.id || (site.id & Fault::kSiteChecked) || !m_checked_access) return;
    const size_t start = static_cast<size_t>(uint64_t{rip} * 0x9E3779B97F4A7C15ull >> 52);
    static_assert(kFaultCounts == size_t{1} << 12);
    for (size_t probe = 0; probe < 8; ++probe) {
        FaultCount& slot = m_fault_counts[(start + probe) & (kFaultCounts - 1)];
        uintptr_t seen = slot.rip.load(std::memory_order_relaxed);
        if (seen == 0 && slot.rip.compare_exchange_strong(seen, rip, std::memory_order_relaxed)) seen = rip;
        if (seen != rip) continue;
        // Ask again now and then: a patch can drop the request, or code can stay in the old copy
        const uint32_t count = slot.count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count >= kFaultsBeforeCheck && std::has_single_bit(count)) RequestCheck(owner_pc, site.id);
        return;
    }
}

// Runs on the faulting guest thread. Compiled code holds no lock of this tier.
void AotBackgroundTier::RequestCheck(uint64_t owner_pc, uint32_t id) {
    std::optional<HotFunctionJob> job = m_profiler.ResolveAddress(owner_pc);
    if (!job) return;
    std::lock_guard lock(m_queue_mutex);
    if (m_stop) return;
    for (HotFunctionJob& queued : m_queue) {
        if (queued.guest_pc == owner_pc && !queued.checked_sites.empty()) {
            queued.checked_sites.push_back(id);
            return;
        }
    }
    if (m_queue.size() >= m_opts.max_pending_jobs) return;
    job->checked_sites.push_back(id);
    m_queue.push_back(std::move(*job));
    m_queue_cv.notify_one();
}

// Adds the checks the published copy already has. False when it has them all, or was revoked.
bool AotBackgroundTier::MergeChecks(HotFunctionJob& job) {
    std::lock_guard lock(m_placed_mutex);
    const std::unordered_map<uint64_t, const PlacedCode*>::iterator live = m_live.find(job.guest_pc);
    if (live == m_live.end()) return false;
    std::vector<uint32_t> present;
    for (const AotTrapSite& site : live->second->entry->trap_sites) {
        if (site.id & Fault::kSiteChecked) present.push_back(site.id & ~Fault::kSiteChecked);
    }
    const bool missing = std::any_of(job.checked_sites.begin(), job.checked_sites.end(), [&](uint32_t id) {
        return std::find(present.begin(), present.end(), id) == present.end();
    });
    job.checked_sites.insert(job.checked_sites.end(), present.begin(), present.end());
    std::sort(job.checked_sites.begin(), job.checked_sites.end());
    job.checked_sites.erase(std::unique(job.checked_sites.begin(), job.checked_sites.end()), job.checked_sites.end());
    return missing;
}

void AotBackgroundTier::CheckedAccess(Fault::PortableContext* ctx) noexcept {
    uintptr_t code_base = 0;
    Fault::Site site;
    // Without a site the access runs as it is, and faults into the usual path
    if (g_active_tier && g_active_tier->FindTrapSite(static_cast<uintptr_t>(ctx->Rip), code_base, site)) {
        (void)Fault::Emulate(*ctx, site, code_base);
    }
}

void AotBackgroundTier::WaitIdle() {
    std::unique_lock lock(m_queue_mutex);
    m_idle_cv.wait(lock, [&] { return m_queue.empty() && m_recipe_queue.empty() && m_active_workers == 0; });
}

size_t AotBackgroundTier::FlushToDisk() {
    if (m_opts.cache_config.ir_options & IrOptVerifiedAbi) return 0;
    std::vector<AotModuleKey> to_save;
    {
        std::lock_guard lock(m_dirty_mutex);
        for (auto& [k, dirty] : m_dirty_modules) {
            if (dirty) {
                to_save.push_back(k);
                dirty = false;
            }
        }
    }
    size_t saved = 0;
    for (const AotModuleKey& k : to_save) {
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        const bool ok = m_store.SaveModule(k);
        if (ok) {
            ++saved;
            (void)SaveRecipe(k);
        } else {
            std::lock_guard lock(m_dirty_mutex);
            m_dirty_modules[k] = true;
        }
        if (const char* path = std::getenv("NXEMU_AOT_CACHE_STATS"); path && *path) {
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            std::error_code ec;
            const std::uintmax_t bytes = ok ? std::filesystem::file_size(m_store.ModulePath(k), ec) : 0;
            if (std::FILE* file = std::fopen(path, "a")) {
                std::fprintf(file, "save,%d,%.6f,%llu\n", int(ok), seconds,
                             (unsigned long long)(ec ? 0 : bytes));
                std::fclose(file);
            }
        }
    }
    return saved;
}

void AotBackgroundTier::Shutdown() {
    std::lock_guard shutdown_lock(m_shutdown_mutex);
    {
        std::lock_guard lock(m_queue_mutex);
        if (m_stop) return;
        m_stop = true;
        m_is_shutdown.store(true, std::memory_order_release);
        m_queue.clear();
        m_recipe_queue.clear();
    }
    m_idle_cv.notify_all();
    m_queue_cv.notify_all();
    for (std::thread& t : m_workers) {
        if (t.joinable()) t.join();
    }
    m_workers.clear();
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    if (m_sampler) m_sampler->Stop();
    if (m_veh_handle) {
        RemoveVectoredExceptionHandler(m_veh_handle);
        m_veh_handle = nullptr;
    }
#elif (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
    if (m_posix_fault_installed) {
        UninstallPosixFaultHandler();
        m_posix_fault_installed = false;
    }
#endif
    (void)FlushToDisk();
    SaveTitleManifest();
}

void AotBackgroundTier::SetApplication(uint64_t title_id, const std::string& version) {
    std::lock_guard lock(m_app_mutex);
    m_title_id = title_id;
    m_title_version = version.substr(0, 31);
}

void AotBackgroundTier::SaveTitleManifest() {
    if (m_opts.cache_dir.empty()) return;
    std::vector<AotModuleKey> modules;
    AotTitleManifest manifest;
    {
        std::lock_guard lock(m_app_mutex);
        modules = m_session_modules;
        manifest = AotTitleManifest{m_title_id, m_title_version, {}};
    }
    for (const AotModuleKey& key : modules) {
        std::error_code ec;
        // A cache made before recipes, or a run that compiled nothing new, has none yet
        if (!std::filesystem::exists(m_store.RecipePath(key), ec)) (void)SaveRecipe(key);
        if (std::filesystem::exists(m_store.RecipePath(key), ec)) manifest.modules.push_back(key);
    }
    // Only the modules with a recipe: an export finds nothing else
    if (manifest.title_id != 0 && !manifest.modules.empty()) (void)UpdateTitleManifest(m_opts.cache_dir, manifest);
}

void AotBackgroundTier::WorkerLoop() {
#ifdef _WIN32
    // Keep background compilation below normal priority so guest CPU/GPU threads never stutter.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    while (true) {
        HotFunctionJob job;
        uint64_t generation;
        {
            std::unique_lock lock(m_queue_mutex);
            m_queue_cv.wait(lock, [&] { return m_stop || !m_queue.empty() || !m_recipe_queue.empty(); });
            if (m_stop) return;
            generation = m_generation.load();
            if (!PopJobLocked(job)) {
                if (m_active_workers == 0) m_idle_cv.notify_all();
                continue;
            }
            job.allow_abi = !m_abi_revoked;
            ++m_active_workers;
        }

        AotEntry entry;
        if (m_opts.cache_config.ir_options & IrOptShareRegions) job.linked = &m_dispatch;
        entry.module_offset = job.module_offset;
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        const bool recheck = !job.from_recipe && !job.checked_sites.empty();
        const bool wanted = !recheck || MergeChecks(job);
        bool resumed = false;
        if (!recheck && (m_opts.cache_config.ir_options & IrOptResumeEntries)) {
            std::lock_guard lock(m_placed_mutex);
            resumed = m_generation.load() == generation && BindResume(job.guest_pc);
        }
        const bool ok = wanted && !resumed && m_compile_fn && m_compile_fn(job, entry) && !entry.code.empty();
        m_compile_us.fetch_add(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count(), std::memory_order_relaxed);
        std::lock_guard publish(m_placed_mutex);
        const uint64_t current = m_generation.load();
        bool stale = current - generation > m_changes.size();
        for (; !stale && generation != current; ++generation) {
            // A failed job has no reliable list of guest ranges.
            stale = !ok || m_changes[generation % m_changes.size()].Affects(job.guest_pc, job.module_base, entry);
        }
        std::shared_ptr<AotEntry> shared = ok && !stale ? std::make_shared<AotEntry>(std::move(entry)) : nullptr;
        if (recheck) {
            const std::unordered_map<uint64_t, const PlacedCode*>::iterator live = m_live.find(job.guest_pc);
            // Keep the published copy if anything went wrong: it is correct, only slower
            if (shared && live != m_live.end()) {
                if (PublishEntry(job.guest_pc, job.module_base, shared)) {
                    m_store.PutShared(job.module_key, std::move(shared));
                    std::lock_guard dlock(m_dirty_mutex);
                    m_dirty_modules[job.module_key] = true;
                    m_checked_functions.fetch_add(1, std::memory_order_relaxed);
                }
            }
        } else if (resumed) {
            // Already published under the placement lock. Any intervening
            // invalidation revoked it together with its owner.
        } else if (stale) {
            m_profiler.Retry(job.guest_pc);
        } else if (shared && PublishEntry(job.guest_pc, job.module_base, shared)) {
            m_store.PutShared(job.module_key, std::move(shared));
            {
                std::lock_guard dlock(m_dirty_mutex);
                m_dirty_modules[job.module_key] = true;
            }
            m_compiled_ok.fetch_add(1, std::memory_order_relaxed);
            if (job.from_recipe) m_compiled_from_recipe.fetch_add(1, std::memory_order_relaxed);
        } else {
            m_profiler.MarkFailed(job.guest_pc);
            m_compiled_fail.fetch_add(1, std::memory_order_relaxed);
        }

        {
            std::lock_guard lock(m_queue_mutex);
            --m_active_workers;
            if (m_queue.empty() && m_recipe_queue.empty() && m_active_workers == 0) {
                m_idle_cv.notify_all();
            }
        }
    }
}

BackgroundTierStats AotBackgroundTier::GetStats() const {
    size_t pending = 0, recipe_pending = 0;
    {
        std::lock_guard lock(m_queue_mutex);
        pending = m_queue.size() + m_active_workers;
        recipe_pending = m_recipe_queue.size();
    }
    return BackgroundTierStats{
        m_store.GetStats(),
        m_profiler.GetStats(),
        m_arena.UsedBytes(),
        m_arena.CapacityBytes(),
        m_dispatch.Size(),
        pending,
        m_compiled_ok.load(std::memory_order_relaxed),
        m_compiled_fail.load(std::memory_order_relaxed),
        m_loaded_from_disk.load(std::memory_order_relaxed),
        m_compile_us.load(std::memory_order_relaxed),
        m_checked_functions.load(std::memory_order_relaxed),
        recipe_pending,
        m_compiled_from_recipe.load(std::memory_order_relaxed),
    };
}

}  // namespace NxCpu::Aot
