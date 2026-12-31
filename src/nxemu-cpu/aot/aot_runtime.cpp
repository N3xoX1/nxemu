// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "aot_runtime.h"
#include "aot_recipe.h"
#include "aot_compiler.h"
#include "aot_float_trap.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <utility>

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
    const size_t aligned = (m_used + 63u) & ~size_t{63};  // a cache line, for the loops aligned inside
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

const AotDispatchTable::Target* AotDispatchTable::EmptyBucket(size_t bucket) noexcept {
    static const Target unmatchable[2]{{0, nullptr}, {4, nullptr}};  // PCs of buckets 0 and 1
    return &unmatchable[bucket == 0];
}

const AotDispatchTable::Target* AotDispatchTable::NoTarget() noexcept {
    static const Target none{0, nullptr};
    return &none;
}

void AotDispatchTable::Reset() {
    for (size_t i = 0; i < kFastCount; ++i) {
        m_fast[i].store(EmptyBucket(i), std::memory_order_release);
    }
}

const AotDispatchTable::Target* AotDispatchTable::Find(uint64_t pc) const noexcept {
    const Target* node = Bucket(pc).load(std::memory_order_acquire);
    while (node && node->pc != pc) node = node->next.load(std::memory_order_acquire);
    return node && node->host ? node : nullptr;
}

void AotDispatchTable::Publish(const Target& target) {
    if (target.pc < 8 || target.pc == kTombstoneKey || !target.host || !target.fast_host) return;
    std::lock_guard lock(m_write_mutex);
    Link* link = &Bucket(target.pc);
    const Target* node = link->load(std::memory_order_relaxed);
    if (!node->host) node = nullptr;  // empty bucket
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
    target.live_pc.store(target.pc, std::memory_order_relaxed);
    link->store(&target, std::memory_order_release);
    if (node) node->live_pc.store(kNoPc, std::memory_order_release);
}

void AotDispatchTable::Revoke(uint64_t pc) {
    std::lock_guard lock(m_write_mutex);
    Link* link = &Bucket(pc);
    while (const Target* node = link->load(std::memory_order_relaxed)) {
        if (node->pc == pc && node->host) {
            const Target* next = node->next.load(std::memory_order_relaxed);
            const bool first = link == &Bucket(pc);
            link->store(!next && first ? EmptyBucket(link - m_fast.get()) : next, std::memory_order_release);
            node->live_pc.store(kNoPc, std::memory_order_release);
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
            if (node == EmptyBucket(i)) break;
            if (node->pc >= guest_addr && node->pc - guest_addr < size) {
                const Target* next = node->next.load(std::memory_order_relaxed);
                link->store(!next && link == &m_fast[i] ? EmptyBucket(i) : next, std::memory_order_release);
                node->live_pc.store(kNoPc, std::memory_order_release);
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
        for (const Target* t = m_fast[i].load(std::memory_order_relaxed); t && t->host; t = t->next.load(std::memory_order_relaxed)) {
            t->live_pc.store(kNoPc, std::memory_order_release);
        }
    }
    Reset();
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

#if (defined(_WIN32) || defined(__linux__) || defined(__APPLE__)) && (defined(_M_X64) || defined(__x86_64__))
thread_local bool g_trying_float_trap = false;  // FloatTrapsWork

// An invalid float operation, with the exception unmasked
template <class Ctx>
bool HandleFloatTrap(Ctx& ctx, uint32_t& mxcsr) {
    if (std::exchange(g_trying_float_trap, false)) return Fault::EmulateFloat(ctx, mxcsr);
    AotBackgroundTier* const tier = g_active_tier;
    if (!tier || !tier->FloatTraps() || (mxcsr & Fault::kMxcsrInvalidMask)) return false;
    const uintptr_t rip = static_cast<uintptr_t>(ctx.Rip);
    if (tier->ContainsCodeAddress(reinterpret_cast<const void*>(rip)) && Fault::EmulateFloat(ctx, mxcsr)) {
        tier->NoteFloatTrap(rip);
        return true;
    }
    mxcsr |= Fault::kMxcsrInvalidMask;  // not compiled code: it expects the exception masked
    return true;
}
#endif

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
LONG CALLBACK AotVectoredExceptionHandler(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    constexpr DWORD kMultipleFaults = 0xC00002B4, kMultipleTraps = 0xC00002B5;  // for a vector
    if (code == EXCEPTION_FLT_INVALID_OPERATION || code == kMultipleFaults || code == kMultipleTraps) {
        uint32_t mxcsr = ep->ContextRecord->MxCsr;
        if (!HandleFloatTrap(*ep->ContextRecord, mxcsr)) return EXCEPTION_CONTINUE_SEARCH;
        ep->ContextRecord->MxCsr = ep->ContextRecord->FltSave.MxCsr = mxcsr;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != EXCEPTION_ACCESS_VIOLATION) {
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
struct sigaction g_prev_sa_fpe{};
#ifdef __APPLE__
struct sigaction g_prev_sa_bus{};
#endif

void AotPosixSigAction(int sig, siginfo_t* info, void* raw_ctx) {
    if (raw_ctx != nullptr && sig == SIGFPE) {
        ucontext_t* uc = static_cast<ucontext_t*>(raw_ctx);
        Fault::PortableContext ctx{};
        if (uint32_t* const mxcsr = info->si_code == FPE_FLTINV ? Fault::PosixMxcsr(*uc) : nullptr) {
            Fault::ReadPosix(*uc, ctx);
            if (HandleFloatTrap(ctx, *mxcsr)) {
                Fault::WritePosix(*uc, ctx);
                return;
            }
        }
    } else if (raw_ctx != nullptr) {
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
    const struct sigaction& prev = sig == SIGFPE ? g_prev_sa_fpe : (sig == SIGBUS) ? g_prev_sa_bus : g_prev_sa_segv;
#else
    const struct sigaction& prev = sig == SIGFPE ? g_prev_sa_fpe : g_prev_sa_segv;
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
    if (sigaction(SIGFPE, &sa, &g_prev_sa_fpe) != 0) {
        sigaction(SIGSEGV, &g_prev_sa_segv, nullptr);
        return false;
    }
#ifdef __APPLE__
    if (sigaction(SIGBUS, &sa, &g_prev_sa_bus) != 0) {
        sigaction(SIGSEGV, &g_prev_sa_segv, nullptr);
        sigaction(SIGFPE, &g_prev_sa_fpe, nullptr);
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
    sigaction(SIGFPE, &g_prev_sa_fpe, nullptr);
#ifdef __APPLE__
    sigaction(SIGBUS, &g_prev_sa_bus, nullptr);
#endif
}
#endif

}  // namespace

bool FloatTrapsWork() {
#if (defined(_WIN32) || defined(__linux__)) && (defined(_M_X64) || defined(__x86_64__))
    static const bool works = [] {
        ExecutableArena arena(4096, 0);
        // vdivss xmm0, xmm0, xmm1; ret. An emulated processor may not raise the exception.
        static constexpr uint8_t kDivide[] = {0xC5, 0xFA, 0x5E, 0xC1, 0xC3};
        const uint8_t* const code = arena.Place(kDivide, sizeof(kDivide));
        if (!code) return false;
#ifdef _WIN32
        void* const handler = AddVectoredExceptionHandler(0, &AotVectoredExceptionHandler);
        if (!handler) return false;
#else
        if (!InstallPosixFaultHandler()) return false;
#endif
        const uint32_t host = _mm_getcsr();
        _mm_setcsr(Fault::kMxcsrAllMasks & ~Fault::kMxcsrInvalidMask);
        g_trying_float_trap = true;
        const float nan = reinterpret_cast<float (*)(float, float)>(const_cast<uint8_t*>(code))(0.0f, 0.0f);
        _mm_setcsr(host);
#ifdef _WIN32
        RemoveVectoredExceptionHandler(handler);
#else
        UninstallPosixFaultHandler();
#endif
        return !std::exchange(g_trying_float_trap, false) && std::bit_cast<uint32_t>(nan) == 0x7FC00000u;
    }();
    return works;
#else
    return false;
#endif
}

void AotSlotTable::Store(uint32_t slot, const uint8_t* host) noexcept {
    std::atomic_ref<uint64_t>(m_slots[slot]).store(reinterpret_cast<uint64_t>(host), std::memory_order_release);
}

uint32_t AotSlotTable::GetOrAllocDirectSlot(uint64_t target_pc, ExecutableArena& arena, const AotDispatchTable& dispatch,
                                            const AotCalleeSummary& assumed, const AotCalleeSummary& published) {
    std::lock_guard lock(m_mutex);
    std::unordered_map<uint64_t, DirectEntry>::iterator it = m_direct_by_pc.find(target_pc);
    if (it != m_direct_by_pc.end()) {
        for (const DirectSlot& s : it->second.slots) {
            if (s.assumed == assumed) return s.slot;
        }
    }
    if (!m_slots || m_next_slot >= kMaxSlots) {
        return ~uint32_t{0};
    }
    if (it == m_direct_by_pc.end()) {
        uint8_t stub_bytes[31]{};
        EmitMissingTargetStubBytes(target_pc, stub_bytes);
        const uint8_t* stub = arena.Place(stub_bytes, sizeof(stub_bytes));
        if (!stub) {
            return ~uint32_t{0};
        }
        it = m_direct_by_pc.emplace(target_pc, DirectEntry{stub, {}}).first;
    }
    const uint32_t slot = static_cast<uint32_t>(m_next_slot++);
    const AotDispatchTable::Target* existing = dispatch.Find(target_pc);
    Store(slot, existing && published.Preserves(assumed) ? existing->fast_host : it->second.fallback_stub);
    it->second.slots.push_back({slot, assumed});
    return slot;
}

void AotSlotTable::BindTarget(uint64_t guest_pc, const uint8_t* host_ptr, const AotCalleeSummary& published) {
    if (!host_ptr) return;
    std::lock_guard lock(m_mutex);
    if (std::unordered_map<uint64_t, DirectEntry>::iterator it = m_direct_by_pc.find(guest_pc); it != m_direct_by_pc.end()) {
        for (const DirectSlot& s : it->second.slots) {
            Store(s.slot, published.Preserves(s.assumed) ? host_ptr : it->second.fallback_stub);
        }
    }
}

void AotSlotTable::UnbindTarget(uint64_t pc) {
    std::lock_guard lock(m_mutex);
    if (std::unordered_map<uint64_t, DirectEntry>::iterator it = m_direct_by_pc.find(pc); it != m_direct_by_pc.end()) {
        for (const DirectSlot& s : it->second.slots) Store(s.slot, it->second.fallback_stub);
    }
}

void AotSlotTable::UnbindAll() {
    std::lock_guard lock(m_mutex);
    for (const auto& [pc, entry] : m_direct_by_pc) {
        (void)pc;
        for (const DirectSlot& s : entry.slots) Store(s.slot, entry.fallback_stub);
    }
    const uint64_t none = reinterpret_cast<uint64_t>(AotDispatchTable::NoTarget());
    for (const TargetCell& cell : m_cells) std::atomic_ref<uint64_t>(m_slots[cell.slot]).store(none, std::memory_order_release);
    if (m_shared_cell != ~uint32_t{0}) std::atomic_ref<uint64_t>(m_slots[m_shared_cell]).store(none, std::memory_order_release);
}

uint32_t AotSlotTable::NewTargetSlot() {
    if (!m_slots || m_next_slot >= kMaxSlots) return ~uint32_t{0};
    const uint32_t slot = static_cast<uint32_t>(m_next_slot++);
    std::atomic_ref<uint64_t>(m_slots[slot]).store(reinterpret_cast<uint64_t>(AotDispatchTable::NoTarget()), std::memory_order_release);
    return slot;
}

uint32_t AotSlotTable::GetOrAllocTargetCell(uint64_t site, uint64_t owner) {
    std::lock_guard lock(m_mutex);
    if (const std::unordered_map<uint64_t, uint32_t>::iterator it = m_cell_by_site.find(site); it != m_cell_by_site.end()) {
        TargetCell& cell = m_cells[it->second];
        if (std::find(cell.owners.begin(), cell.owners.end(), owner) == cell.owners.end()) cell.owners.push_back(owner);
        return cell.slot;
    }
    if (m_shared_cell == ~uint32_t{0}) m_shared_cell = NewTargetSlot();
    if (m_cells.size() >= kMaxCells) return m_shared_cell;
    const uint32_t slot = NewTargetSlot();
    if (slot == ~uint32_t{0}) return m_shared_cell;
    m_cell_by_site.emplace(site, static_cast<uint32_t>(m_cells.size()));
    m_cells.push_back({.site = site, .slot = slot, .owners = {owner}});
    return slot;
}

void AotSlotTable::SampleTargets(CallProfile& settled, std::vector<uint64_t>& several) {
    std::lock_guard lock(m_mutex);
    const uint64_t none = reinterpret_cast<uint64_t>(AotDispatchTable::NoTarget());
    for (TargetCell& cell : m_cells) {
        std::atomic_ref<uint64_t> slot(m_slots[cell.slot]);
        if (cell.Rounds() >= kMaxRounds || slot.load(std::memory_order_relaxed) == none) continue;
        const uint64_t target = reinterpret_cast<const AotDispatchTable::Target*>(slot.exchange(none, std::memory_order_acq_rel))->pc;
        if (target == cell.target) {
            ++cell.same;
        } else if (cell.target == 0) {
            cell.target = target;
            cell.same = 1;
        } else if (target == cell.target2) {
            ++cell.same2;
            if (cell.same2 > cell.same) {
                std::swap(cell.target, cell.target2);
                std::swap(cell.same, cell.same2);
            }
        } else if (cell.target2 == 0) {
            cell.target2 = target;
            cell.same2 = 1;
        } else {
            if (++cell.others > cell.same2) {
                cell.others += cell.same2 - 1;
                cell.same2 = 1;
                cell.target2 = target;
            }
        }
        if (cell.Rounds() < kMaxRounds) continue;
        const CallProfileTargets v = cell.Verdict();
        settled.emplace(cell.site, v);
        // Recompile owners immediately for bimorphic (unlocks 2-target inline) or megamorphic (drops target cell overhead).
        if (!v.IsMonomorphic()) several.insert(several.end(), cell.owners.begin(), cell.owners.end());
    }
}

CallProfile AotSlotTable::TakeTargets() {
    std::lock_guard lock(m_mutex);
    CallProfile out;
    for (TargetCell& cell : m_cells) {
        if (cell.taken || cell.Rounds() < kMinRounds) continue;
        cell.taken = true;
        out.emplace(cell.site, cell.Verdict());
    }
    return out;
}

void AotSlotTable::ForgetTargets(uint64_t guest_addr, uint64_t size) {
    std::lock_guard lock(m_mutex);
    for (TargetCell& cell : m_cells) {
        if (cell.site - guest_addr >= size) continue;
        cell.target = cell.target2 = 0;
        cell.same = cell.same2 = cell.others = 0;
        cell.taken = false;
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
      m_profiler(m_opts.hot_threshold, m_opts.max_tracked, m_opts.chain_threshold),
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
        if (!m_dispatch.Lookup(pc)) {
            m_resumes.try_emplace(pc, ResumeCandidate{&owner, &site});
            m_resume_filter.Insert(pc);
        }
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
    target.host = target.fast_host = host;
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
    if (!m_resume_filter.MayContain(guest_pc)) return false;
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

AotCalleeSummary AotBackgroundTier::LookupSummary(uint64_t guest_pc) const {
    std::lock_guard lock(m_summary_mutex);
    const std::unordered_map<uint64_t, AotCalleeSummary>::const_iterator it = m_summaries.find(guest_pc);
    return it != m_summaries.end() ? it->second : AotCalleeSummary{};
}

bool AotBackgroundTier::IsHotPgo(uint64_t guest_pc) const {
    std::lock_guard lock(m_placed_mutex);
    const std::unordered_map<uint64_t, const PlacedCode*>::const_iterator it = m_live.find(guest_pc);
    return it != m_live.end() && it->second->hot_pgo;
}

bool AotBackgroundTier::SummariesHoldLocked(const AotEntry& entry) const {
    std::lock_guard slock(m_summary_mutex);
    return std::all_of(entry.summary_deps.begin(), entry.summary_deps.end(), [&](const auto& dep) {
        const std::unordered_map<uint64_t, AotCalleeSummary>::const_iterator it = m_summaries.find(dep.first);
        if (it != m_summaries.end()) return it->second.Preserves(dep.second);
        // Nothing published there: the slot waits for code that keeps to it. Code without a summary never does
        return !dep.second.Valid() || !m_dispatch.Lookup(dep.first);
    });
}

void AotBackgroundTier::QueueForSummaryLocked(uint64_t guest_pc) {
    const std::optional<HotFunctionJob> at = m_profiler.ResolveAddress(guest_pc);
    if (!at) return;
    uint8_t& count = m_summary_recompiles[guest_pc];
    count = static_cast<uint8_t>(std::min<uint32_t>(count + 1u, kMaxSummaryRecompiles + 1u));
    std::lock_guard lock(m_queue_mutex);
    if (m_stop) return;
    RecipeWork work{guest_pc, at->module_key};
    work.from_summary = true;
    work.no_summaries = count > kMaxSummaryRecompiles;
    m_recipe_queue.push_back(std::move(work));
    m_queue_cv.notify_all();
}

// Notes the summary of the code just published at `guest_pc`, then queues the callers it concerns: those
// that wait for one, and those whose calls no longer reach it because it does not keep to the former one.
void AotBackgroundTier::RecordSummaryLocked(uint64_t guest_pc, const AotEntry& entry) {
    const bool valid = entry.summary.Valid();
    bool callee_ready = false;
    {
        std::lock_guard slock(m_summary_mutex);
        if (valid) m_summaries[guest_pc] = entry.summary;
        else m_summaries.erase(guest_pc);
        callee_ready = std::any_of(entry.missing_summary_callees.begin(), entry.missing_summary_callees.end(),
                                   [&](uint64_t callee) { return m_summaries.contains(callee); });
    }
    for (const auto& [callee, assumed] : entry.summary_deps) {
        (void)assumed;
        std::vector<uint64_t>& callers = m_summary_dependents[callee];
        if (std::find(callers.begin(), callers.end(), guest_pc) == callers.end()) callers.push_back(guest_pc);
    }
    if (const std::unordered_map<uint64_t, std::vector<uint64_t>>::iterator it = m_summary_dependents.find(guest_pc); it != m_summary_dependents.end()) {
        std::vector<uint64_t> broken;
        std::erase_if(it->second, [&](uint64_t caller) {
            const std::unordered_map<uint64_t, const PlacedCode*>::iterator live = m_live.find(caller);
            if (live == m_live.end()) return true;
            const std::vector<std::pair<uint64_t, AotCalleeSummary>>& deps = live->second->entry->summary_deps;
            const std::vector<std::pair<uint64_t, AotCalleeSummary>>::const_iterator dep = std::find_if(deps.begin(), deps.end(), [&](const auto& d) { return d.first == guest_pc; });
            if (dep == deps.end()) return true;
            if (!entry.summary.Preserves(dep->second)) broken.push_back(caller);
            return false;
        });
        for (const uint64_t caller : broken) QueueForSummaryLocked(caller);
    }
    static constexpr uint8_t kMaxWaits = 2;
    if (valid) {
        if (std::unordered_map<uint64_t, std::vector<uint64_t>>::node_type waiting = m_summary_waiters.extract(guest_pc)) {
            for (const uint64_t caller : waiting.mapped()) {
                if (m_live.contains(caller) && m_summary_recompiles[caller] < kMaxWaits) QueueForSummaryLocked(caller);
            }
        }
    }
    if (entry.missing_summary_callees.empty() || m_summary_recompiles[guest_pc] >= kMaxWaits) return;
    if (callee_ready) {
        QueueForSummaryLocked(guest_pc);
        return;
    }
    for (const uint64_t callee : entry.missing_summary_callees) {
        std::vector<uint64_t>& waiters = m_summary_waiters[callee];
        if (std::find(waiters.begin(), waiters.end(), guest_pc) == waiters.end()) waiters.push_back(guest_pc);
    }
}

bool AotBackgroundTier::PublishEntry(uint64_t guest_pc, uint64_t module_base, std::shared_ptr<AotEntry>& shared) {
    AotEntry& entry = *shared;
    entry.summary_base = module_base;
    if (entry.entry_offset >= entry.code.size() || entry.fast_entry_offset >= entry.code.size()) return false;
    if (!SummariesHoldLocked(entry)) return false;
    // Validate relocations and normalize their 4-byte placeholders before hashing/placement so
    // code reloaded from disk and code reconstructed from ExecutableArena are identical.
    for (const AotRelocation& r : entry.relocations) {
        if (r.kind != RelocKind::RipSlot || r.addend != 0 || r.target_index >= entry.slots.size() ||
            size_t(r.code_offset) + 4 > entry.code.size()) return false;
        const AotSlot& slot = entry.slots[r.target_index];
        if (slot.slot_index != r.target_index || slot.reserved > 1 ||
            (slot.kind != SlotKind::DirectCall && slot.kind != SlotKind::TailCall && slot.kind != SlotKind::TargetCell)) return false;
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
    for (PlacedCode& pc : placed_list) {
        if (pc.module_base == module_base && pc.entry->SameCompiledBody(entry)) {
            entry.placed_code = pc.entry->placed_code;
            entry.placed_code_size = pc.entry->placed_code_size;
            std::vector<uint8_t>{}.swap(entry.code);
            pc.hot_pgo |= entry.summary.HotPgo();
            m_dispatch.Publish(pc.target);
            m_slot_table.BindTarget(guest_pc, pc.target.fast_host, entry.summary);
            m_profiler.MarkCompiled(guest_pc);
            const std::unordered_map<uint64_t, const PlacedCode*>::iterator prev = m_live.find(guest_pc);
            if (prev != m_live.end()) {
                if (prev->second != &pc) DropResumes(*prev->second);
                UnindexLivePages(guest_pc, *prev->second);
            }
            m_live[guest_pc] = &pc;
            IndexLivePages(guest_pc, pc);
            IndexResumes(pc);
            RecordSummaryLocked(guest_pc, entry);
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
        uint32_t global;
        if (slot.kind == SlotKind::TargetCell) {
            global = m_slot_table.GetOrAllocTargetCell(target_pc, guest_pc);
        } else {
            const std::vector<std::pair<uint64_t, AotCalleeSummary>>::iterator dep = std::find_if(entry.summary_deps.begin(), entry.summary_deps.end(),
                                          [&](const auto& d) { return d.first == target_pc; });
            const AotCalleeSummary assumed = dep != entry.summary_deps.end() ? dep->second : AotCalleeSummary{};
            global = m_slot_table.GetOrAllocDirectSlot(target_pc, m_arena, m_dispatch, assumed,
                                                       assumed.Valid() ? LookupSummary(target_pc) : AotCalleeSummary{});
        }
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
    placed_code.hot_pgo = entry.summary.HotPgo();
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
    m_slot_table.BindTarget(guest_pc, host_fast_entry, entry.summary);
    RecordSummaryLocked(guest_pc, entry);
    m_profiler.MarkCompiled(guest_pc);
    return true;
}

size_t AotBackgroundTier::RegisterModule(uint64_t base_addr, uint64_t size, const AotModuleKey& key, CallTargets targets,
                                         bool more) {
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
    std::erase_if(m_deferred, [&](const DeferredEntry& d) { return d.module.base_addr == base_addr; });
    const RegisteredModule module{base_addr, size, key, {}};
    size_t published = 0;
    m_store.ReadModule(key, [&](AotEntry&& e) { published += LoadEntry(module, std::move(e)); });
    // Entries of the other modules that waited for the code of this one
    std::vector<DeferredEntry> deferred;
    deferred.swap(m_deferred);
    for (DeferredEntry& d : deferred) published += LoadEntry(d.module, std::move(d.entry));
    m_loaded_from_disk.fetch_add(published, std::memory_order_relaxed);
    m_recipe_modules.push_back(module);
    if (!more) {
        for (const RegisteredModule& m : m_recipe_modules) QueueRecipe(m.base_addr, m.size, m.key);
        for (const RegisteredModule& m : m_recipe_modules) QueueProfiled(m.base_addr, m.size, m.key);
        m_recipe_modules.clear();
    }
    return published;
}

// Publishes an entry of the disk cache if the guest code it was made from is the same
bool AotBackgroundTier::LoadEntry(const RegisteredModule& module, AotEntry&& e) {
    const uint64_t base = module.base_addr, size = module.size;
    if (e.module_offset >= size || (m_opts.read_code_block && e.guest_ranges.empty())) return false;
    if (std::any_of(e.resume_sites.begin(), e.resume_sites.end(), [&](const AotResumeSite& site) {
            return site.guest_pc_offset >= size || (site.guest_pc_offset & 3) ||
                   site.block_offset >= e.code.size() || site.prologue_offset >= e.code.size();
        })) return false;
    std::vector<uint8_t> text;
    for (const AotCodeRange& r : e.guest_ranges) {
        if (!r.size || r.size > 65536 * 4) return false;
        if (r.module_offset >= size) {  // a function copied from another module
            const std::optional<HotFunctionJob> other = m_profiler.ResolveAddress(base + r.module_offset);
            if (!other) {
                m_deferred.push_back({module, std::move(e)});
                return false;
            }
            if (r.size > other->module_size - other->module_offset) return false;
        } else if (r.size > size - r.module_offset) {
            return false;
        }
        if (!m_opts.read_code_block) continue;
        text.resize(r.size);
        if (!m_opts.read_code_block(base + r.module_offset, text.data(), r.size) ||
            HashBytes64(text.data(), text.size()) != r.content_hash) return false;
    }
    const uint64_t guest_pc = base + e.module_offset;
    if (m_dispatch.Lookup(guest_pc)) return false;  // compiled while it waited
    // A callee can be in another module: PublishEntry and the slots check what is published there, now or later
    for (auto& [dep_pc, _] : e.summary_deps) dep_pc += base;
    std::shared_ptr<AotEntry> shared = std::make_shared<AotEntry>(std::move(e));
    if (!PublishEntry(guest_pc, base, shared)) return false;
    m_store.PutShared(module.key, std::move(shared));
    return true;
}

void AotBackgroundTier::RecordHotOffset(const AotModuleKey& key, uint64_t offset) {
    if (offset & 3) return;
    std::lock_guard lock(m_hot_mutex);
    std::vector<uint64_t>& vec = m_hot_offsets[key];
    if (vec.size() >= kMaxHotOffsetsPerModule) return;
    const std::vector<uint64_t>::iterator it = std::lower_bound(vec.begin(), vec.end(), offset);
    if (it == vec.end() || *it != offset) vec.insert(it, offset);
}

bool AotBackgroundTier::IsHotOffset(const AotModuleKey& key, uint64_t offset) const {
    std::lock_guard lock(m_hot_mutex);
    const std::unordered_map<AotModuleKey, std::vector<uint64_t>, DirtyModuleKeyHash>::const_iterator it = m_hot_offsets.find(key);
    if (it == m_hot_offsets.end()) return false;
    return std::binary_search(it->second.begin(), it->second.end(), offset);
}

void AotBackgroundTier::MarkHot(uint64_t guest_pc) {
    if (const std::optional<HotFunctionJob> at = m_profiler.ResolveAddress(guest_pc)) {
        RecordHotOffset(at->module_key, at->module_offset);
    }
}

void AotBackgroundTier::QueueRecipe(uint64_t base_addr, uint64_t size, const AotModuleKey& key) {
    if (!m_opts.use_recipes) return;
    AotRecipe recipe;
    const bool found = ReadRecipeFile(m_store.RecipePath(key), recipe) && recipe.key == key;
    LoadProfile(base_addr, size, found ? recipe.targets : std::vector<AotRecipeTarget>{});
    if (!found) return;
    if (!recipe.hot_offsets.empty()) {
        std::lock_guard hlock(m_hot_mutex);
        std::vector<uint64_t>& vec = m_hot_offsets[key];
        for (uint64_t off : recipe.hot_offsets) {
            if (off < size && !(off & 3) && vec.size() < kMaxHotOffsetsPerModule) {
                const std::vector<uint64_t>::iterator it = std::lower_bound(vec.begin(), vec.end(), off);
                if (it == vec.end() || *it != off) vec.insert(it, off);
            }
        }
    }
    // Checks name accesses of one code generator's translation
    const bool same_codegen = recipe.codegen_id == m_opts.cache_config.codegen_id &&
                              recipe.codegen_version == m_opts.cache_config.codegen_version;
    std::lock_guard lock(m_queue_mutex);
    if (m_stop) return;
    for (AotRecipeEntry& e : recipe.entries) {
        if (e.module_offset >= size || m_dispatch.Lookup(base_addr + e.module_offset)) continue;
        RecipeWork work{base_addr + e.module_offset, key, {}, false, false, IsHotOffset(key, e.module_offset), false};
        if (same_codegen) work.checked_sites = std::move(e.checked_sites);
        m_recipe_queue.push_back(std::move(work));
    }
    m_queue_cv.notify_all();
}

void AotBackgroundTier::LoadProfile(uint64_t base_addr, uint64_t size, const std::vector<AotRecipeTarget>& targets) {
    m_slot_table.ForgetTargets(base_addr, size);
    std::lock_guard writer(m_profile_mutex);
    if (m_profile->empty() && targets.empty()) return;
    const std::shared_ptr<CallProfile> profile = std::make_shared<CallProfile>(*m_profile);
    std::erase_if(*profile, [&](const auto& call) { return call.first - base_addr < size; });
    for (const AotRecipeTarget& t : targets) {
        const uint64_t primary = t.target_offset == kSeveralTargets ? kSeveralTargets : base_addr + t.target_offset;
        const uint64_t secondary = (primary != kSeveralTargets && t.secondary_offset != 0) ? (base_addr + t.secondary_offset) : 0;
        if (t.site_offset < size && (primary == kSeveralTargets || !(primary & 3)) && !(secondary & 3)) {
            (*profile)[base_addr + t.site_offset] = {primary, secondary};
        }
    }
    std::lock_guard lock(m_queue_mutex);
    m_profile = profile;
}

void AotBackgroundTier::SampleTargets() {
    CallProfile settled;
    std::vector<uint64_t> several;
    m_slot_table.SampleTargets(settled, several);
    if (settled.empty()) return;
    std::lock_guard writer(m_profile_mutex);
    const std::shared_ptr<CallProfile> profile = std::make_shared<CallProfile>(*m_profile);
    profile->merge(settled);
    std::sort(several.begin(), several.end());
    several.erase(std::unique(several.begin(), several.end()), several.end());
    std::lock_guard lock(m_queue_mutex);
    m_profile = profile;
    if (m_stop) return;
    for (const uint64_t pc : several) {
        if (const std::optional<HotFunctionJob> at = m_profiler.ResolveAddress(pc)) m_recipe_queue.push_back({pc, at->module_key, {}, true});
    }
    m_queue_cv.notify_all();
}

void AotBackgroundTier::QueueProfiled(uint64_t base_addr, uint64_t size, const AotModuleKey& key) {
    std::lock_guard lock(m_queue_mutex);
    if (m_stop) return;
    bool queued = false;
    for (const auto& [pc, placed] : m_live) {
        if (pc - base_addr >= size) continue;
        const std::vector<AotSlot>& slots = placed->entry->slots;
        const bool known = !m_profile->empty() && std::any_of(slots.begin(), slots.end(), [&](const AotSlot& s) {
            return s.kind == SlotKind::TargetCell && m_profile->contains((s.reserved ? base_addr : 0) + s.target_module_offset);
        });
        const bool hot = IsHotOffset(key, pc - base_addr);
        const bool upgrade_hot = hot && !placed->hot_pgo;
        if (known || upgrade_hot) {
            m_recipe_queue.push_back({pc, key, {}, known, false, hot, !known && upgrade_hot});
            queued = true;
        }
    }
    if (queued) m_queue_cv.notify_all();
}

void AotBackgroundTier::CollectTargets() {
    const CallProfile targets = m_slot_table.TakeTargets();
    std::lock_guard lock(m_learned_mutex);
    for (const auto& [site, target] : targets) {
        const std::optional<HotFunctionJob> at = m_profiler.ResolveAddress(site);
        if (!at) continue;
        const int64_t offset = target.IsMegamorphic() ? static_cast<int64_t>(kSeveralTargets) : static_cast<int64_t>(target.primary - at->module_base);
        const int64_t sec_offset = target.IsBimorphic() ? static_cast<int64_t>(target.secondary - at->module_base) : 0;
        m_learned[at->module_key].push_back({at->module_offset, offset, sec_offset});
    }
}

bool AotBackgroundTier::PopJobLocked(HotFunctionJob& job) {
    if (!m_queue.empty()) {
        job = std::move(m_queue.front());
        job.profile = m_profile;
        job.summary_of = [this](uint64_t pc) { return LookupSummary(pc); };
        m_queue.pop_front();
        return true;
    }
    while (!m_recipe_queue.empty()) {
        RecipeWork work = std::move(m_recipe_queue.front());
        m_recipe_queue.pop_front();
        // Already compiled because it became hot, or its module left
        if (!work.from_profile && !work.from_summary && !work.from_hot_pgo && m_dispatch.Lookup(work.guest_pc)) continue;
        std::optional<HotFunctionJob> resolved = m_profiler.ResolveAddress(work.guest_pc);
        if (!resolved || resolved->module_key != work.key) continue;
        job = std::move(*resolved);
        job.from_recipe = !work.from_profile && !work.from_summary && !work.from_hot_pgo;
        job.from_profile = work.from_profile;
        job.from_summary = work.from_summary;
        if (!work.no_summaries) job.summary_of = [this](uint64_t pc) { return LookupSummary(pc); };
        job.hot_pgo = work.hot_pgo || IsHotOffset(work.key, job.module_offset);
        job.from_hot_pgo = work.from_hot_pgo;
        job.fpcr_zero_only = job.hot_pgo && !m_seen_fpcr_fz.load(std::memory_order_relaxed);
        job.profile = m_profile;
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
    {
        std::lock_guard lock(m_learned_mutex);
        if (const std::unordered_map<AotModuleKey, std::vector<AotRecipeTarget>, DirtyModuleKeyHash>::iterator learned = m_learned.find(key); learned != m_learned.end()) recipe.targets = learned->second;
    }
    std::sort(recipe.targets.begin(), recipe.targets.end(),
              [](const AotRecipeTarget& a, const AotRecipeTarget& b) { return a.site_offset < b.site_offset; });
    recipe.targets.erase(std::unique(recipe.targets.begin(), recipe.targets.end(),
                                     [](const AotRecipeTarget& a, const AotRecipeTarget& b) { return a.site_offset == b.site_offset; }),
                         recipe.targets.end());
    {
        std::lock_guard lock(m_hot_mutex);
        if (const std::unordered_map<AotModuleKey, std::vector<uint64_t>, DirtyModuleKeyHash>::iterator hot = m_hot_offsets.find(key); hot != m_hot_offsets.end()) recipe.hot_offsets = hot->second;
    }
    std::sort(recipe.hot_offsets.begin(), recipe.hot_offsets.end());
    recipe.hot_offsets.erase(std::unique(recipe.hot_offsets.begin(), recipe.hot_offsets.end()), recipe.hot_offsets.end());
    const std::filesystem::path path = m_store.RecipePath(key);
    // Functions evicted from RAM, or compiled by an older build, stay in the recipe
    AotRecipe on_disk;
    if (ReadRecipeFile(path, on_disk) && on_disk.key == key) {
        MergeRecipe(recipe, on_disk);
        if (recipe.entries == on_disk.entries && recipe.targets == on_disk.targets &&
            recipe.hot_offsets == on_disk.hot_offsets && recipe.codegen_id == on_disk.codegen_id &&
            recipe.codegen_version == on_disk.codegen_version) {
            return true;
        }
    }
    return (!recipe.entries.empty() || !recipe.targets.empty() || !recipe.hot_offsets.empty()) && WriteRecipeFile(path, recipe);
}

void AotBackgroundTier::UnregisterModule(uint64_t base_addr, uint64_t size) {
    std::lock_guard lock(m_placed_mutex);
    CollectTargets();
    LoadProfile(base_addr, size, {});
    // Leave the profiler first: the invalidation then finds no module to erase from the cache.
    m_profiler.UnregisterModule(base_addr);
    (void)InvalidateLocked(base_addr, size);
    std::erase_if(m_deferred, [&](const DeferredEntry& d) { return d.module.base_addr == base_addr; });
    std::lock_guard qlock(m_queue_mutex);
    std::erase_if(m_recipe_queue, [&](const RecipeWork& w) { return w.guest_pc - base_addr < size; });
    if (m_queue.empty() && m_recipe_queue.empty() && !m_active_workers) m_idle_cv.notify_all();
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
        if (!from_compiled && m_opts.hot_threshold >= 64) {
            RecordHotOffset(job->module_key, job->module_offset);
        }
        job->hot_pgo = IsHotOffset(job->module_key, job->module_offset);
        job->fpcr_zero_only = job->hot_pgo && !m_seen_fpcr_fz.load(std::memory_order_relaxed);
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
    const Change change{guest_addr, size};
    size_t revoked = 0;
    const auto revoke_pc = [&](uint64_t pc, const PlacedCode& placed) {
        DropResumes(placed);
        UnindexLivePages(pc, placed);
        m_dispatch.Revoke(pc);
        m_slot_table.UnbindTarget(pc);
        m_profiler.Forget(pc);
        {
            std::lock_guard slock(m_summary_mutex);
            m_summaries.erase(pc);
        }
        m_summary_recompiles.erase(pc);
        m_summary_waiters.erase(pc);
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
    m_resume_filter.Clear();
    m_summary_dependents.clear();
    m_summary_waiters.clear();
    m_summary_recompiles.clear();
    {
        std::lock_guard slock(m_summary_mutex);
        m_summaries.clear();
    }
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
    if (!m_trampoline || !guest_state || !host_entry) return 0;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    if (m_sampler) m_sampler->RegisterThread();
#endif
    AotBackgroundTier* prev = g_active_tier;
    g_active_tier = this;
    const uint64_t next_pc = m_trampoline(guest_state, membase, host_entry);
    g_active_tier = prev;
    return next_pc;
}

void AotBackgroundTier::NoteFpcrFz(uint64_t fallback_pc) {
    // Called at each entry by every core: the line stays shared once the flag is set
    if (!m_seen_fpcr_fz.load(std::memory_order_relaxed)) m_seen_fpcr_fz.store(true, std::memory_order_relaxed);
    if (fallback_pc != 0) RequestFzFallback(fallback_pc);
}

void AotBackgroundTier::RequestFzFallback(uint64_t guest_pc) {
    const std::optional<HotFunctionJob> at = m_profiler.ResolveAddress(guest_pc);
    if (!at) return;
    std::lock_guard lock(m_queue_mutex);
    if (m_stop || m_recipe_queue.size() >= m_opts.max_pending_jobs) return;
    for (const RecipeWork& w : m_recipe_queue) {
        if (w.guest_pc == guest_pc && w.from_hot_pgo) return;
    }
    m_recipe_queue.push_back({guest_pc, at->module_key, {}, false, false, true, true});
    m_queue_cv.notify_one();
}

const AotBackgroundTier::PlacedCode* AotBackgroundTier::FindTrappedCode(uintptr_t rip, uintptr_t& code_base) const {
    const uintptr_t relative = rip - reinterpret_cast<uintptr_t>(m_arena.Base());
    if (!m_arena.Base() || relative >= m_arena.CapacityBytes()) return nullptr;
    const PlacedCode* blob = m_trap_heads[relative / kTrapBucketBytes].load(std::memory_order_acquire);
    while (blob) {
        code_base = reinterpret_cast<uintptr_t>(blob->target.host) - blob->entry->entry_offset;
        if (code_base <= rip) break;
        blob = blob->previous_trapped;
    }
    return blob;
}

bool AotBackgroundTier::FindTrapSite(uintptr_t faulting_rip, uintptr_t& code_base, Fault::Site& site,
                                     uint64_t* owner_pc) const {
    const PlacedCode* const blob = FindTrappedCode(faulting_rip, code_base);
    if (!blob) return false;
    const uintptr_t offset = faulting_rip - code_base;
    const std::vector<AotTrapSite>& sites = blob->entry->trap_sites;
    const std::vector<AotTrapSite>::const_iterator ts = std::lower_bound(sites.begin(), sites.end(), offset,
                                     [](const AotTrapSite& t, uintptr_t off) { return t.host_offset < off; });
    if (ts == sites.end() || ts->host_offset != offset || ts->kind == Fault::Float) return false;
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

// An operation at `rip` was invalid: found by the code that holds it
void AotBackgroundTier::NoteFloatTrap(uintptr_t rip) {
    uintptr_t code_base = 0;
    const PlacedCode* const blob = FindTrappedCode(rip, code_base);
    if (!blob) return;
    const std::vector<AotTrapSite>& sites = blob->entry->trap_sites;
    std::vector<AotTrapSite>::const_iterator ts = std::upper_bound(sites.begin(), sites.end(), rip - code_base,
                                     [](uintptr_t off, const AotTrapSite& t) { return off < t.host_offset; });
    // These ranges hold no other site
    if (ts == sites.begin() || (--ts)->kind != Fault::Float || rip - code_base >= ts->resume_offset) return;
    NoteFault(rip, blob->target.pc, {.id = ts->id});
}

// Runs on the faulting guest thread. Compiled code holds no lock of this tier.
void AotBackgroundTier::RequestCheck(uint64_t owner_pc, uint32_t id) {
    std::optional<HotFunctionJob> job = m_profiler.ResolveAddress(owner_pc);
    if (!job) return;
    RecordHotOffset(job->module_key, job->module_offset);
    job->hot_pgo = true;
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
    ++m_waiting;
    if (!m_stop) RaiseWorkersLocked();
    m_idle_cv.wait(lock, [&] { return m_queue.empty() && m_recipe_queue.empty() && m_active_workers == 0; });
    --m_waiting;
}

void AotBackgroundTier::RaiseWorkersLocked() {
#ifdef _WIN32
    for (std::thread& t : m_workers) SetThreadPriority(t.native_handle(), THREAD_PRIORITY_NORMAL);
#endif
}

void AotBackgroundTier::LowerWorker() {
#ifdef _WIN32
    std::lock_guard lock(m_queue_mutex);
    if (!m_waiting && !m_stop) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

size_t AotBackgroundTier::FlushToDisk() {
    CollectTargets();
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
    std::vector<AotModuleKey> learned;
    {
        std::lock_guard lock(m_learned_mutex);
        for (const auto& [key, targets] : m_learned) {
            if (std::find(to_save.begin(), to_save.end(), key) == to_save.end()) learned.push_back(key);
        }
    }
    {
        std::lock_guard lock(m_hot_mutex);
        for (const auto& [key, offsets] : m_hot_offsets) {
            if (!offsets.empty() && std::find(to_save.begin(), to_save.end(), key) == to_save.end() &&
                std::find(learned.begin(), learned.end(), key) == learned.end()) {
                learned.push_back(key);
            }
        }
    }
    for (const AotModuleKey& key : learned) (void)SaveRecipe(key);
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
        RaiseWorkersLocked();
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
    while (true) {
        HotFunctionJob job;
        uint64_t generation;
        {
            std::unique_lock lock(m_queue_mutex);
            const auto ready = [&] { return m_stop || !m_queue.empty() || !m_recipe_queue.empty(); };
            while (!m_queue_cv.wait_for(lock, kSamplePeriod, ready)) {
                const int64_t now = std::chrono::steady_clock::now().time_since_epoch() / kSamplePeriod;
                if (m_last_sample.exchange(now, std::memory_order_relaxed) == now) continue;
                lock.unlock();
                SampleTargets();
                lock.lock();
            }
            if (m_stop) return;
            generation = m_generation.load();
            if (!PopJobLocked(job)) {
                if (m_active_workers == 0) m_idle_cv.notify_all();
                continue;
            }
            ++m_active_workers;
        }

        AotEntry entry;
        if (m_opts.cache_config.ir_options & IrOptShareRegions) job.linked = &m_dispatch;
        if (m_opts.cache_config.ir_options & IrOptGroupImports) job.modules = m_profiler.Modules();
        entry.module_offset = job.module_offset;
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        const bool recheck = !job.from_recipe && !job.checked_sites.empty();
        const bool replace = recheck || job.from_profile || job.from_summary || job.from_hot_pgo;
        const bool wanted = !replace || MergeChecks(job) || job.from_profile || job.from_summary || job.from_hot_pgo;
        // Asked twice, or a resume adapter was bound there while it waited
        const bool present = !replace && m_dispatch.Lookup(job.guest_pc);
        bool resumed = false;
        if (!replace && !present && (m_opts.cache_config.ir_options & IrOptResumeEntries)) {
            std::lock_guard lock(m_placed_mutex);
            resumed = m_generation.load() == generation && BindResume(job.guest_pc);
        }
        // Only the compilation runs below the guest threads. They wait for the locks taken before
        // and after it: a starved worker holding one would stop the game.
        LowerWorker();
        const bool ok = wanted && !present && !resumed && m_compile_fn && m_compile_fn(job, entry) && !entry.code.empty();
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
#endif
        m_compile_us.fetch_add(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count(), std::memory_order_relaxed);
        std::lock_guard publish(m_placed_mutex);
        const uint64_t current = m_generation.load();
        bool stale = current - generation > m_changes.size();
        for (; !stale && generation != current; ++generation) {
            // A failed job has no reliable list of guest ranges.
            stale = !ok || m_changes[generation % m_changes.size()].Affects(job.guest_pc, job.module_base, entry);
        }
        // A callee was republished in the meantime
        const bool outdated = ok && !stale && !SummariesHoldLocked(entry);
        std::shared_ptr<AotEntry> shared = ok && !stale && !outdated ? std::make_shared<AotEntry>(std::move(entry)) : nullptr;
        if (replace) {
            const std::unordered_map<uint64_t, const PlacedCode*>::iterator live = m_live.find(job.guest_pc);
            // Keep the published copy if anything went wrong: it is correct, only slower
            if (outdated && live != m_live.end()) QueueForSummaryLocked(job.guest_pc);
            if (shared && live != m_live.end()) {
                if (PublishEntry(job.guest_pc, job.module_base, shared)) {
                    m_store.PutShared(job.module_key, std::move(shared));
                    {
                        std::lock_guard dlock(m_dirty_mutex);
                        m_dirty_modules[job.module_key] = true;
                    }
                    if (!job.from_hot_pgo) {
                        (recheck ? m_checked_functions : m_compiled_from_profile).fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        } else if (resumed) {
            // Already published under the placement lock. Any intervening
            // invalidation revoked it together with its owner.
        } else if (present && m_dispatch.Lookup(job.guest_pc)) {
            m_profiler.MarkCompiled(job.guest_pc);
        } else if (stale || outdated || present) {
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
        m_compiled_from_profile.load(std::memory_order_relaxed),
    };
}

}  // namespace NxCpu::Aot
