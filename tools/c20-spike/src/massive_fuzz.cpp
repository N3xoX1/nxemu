// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include "massive_fuzz.h"
#include "production_tier.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <intrin.h>
#include <windows.h>
#else
#include <csignal>
#include <sys/mman.h>
#include <ucontext.h>
#include <xmmintrin.h>
#endif

#include "xbyak/xbyak.h"
#include "aot/aot_fault_site.h"
#include "aot/aot_float_trap.h"
#include "aot/aot_fp_helpers.h"
#include "aot/aot_recipe.h"
#include "aot/aot_runtime.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/interface/optimization_flags.h"
#include "dynarmic/ir/basic_block.h"

namespace C20 {
namespace {

constexpr u64 kMDriver    = 0x7F000000ull;
constexpr u64 kMCodeBase  = 0x7F000100ull;
constexpr u64 kMTls       = 0x30000000ull;
constexpr u64 kMDataBase  = 0x10000000ull;
constexpr u64 kMDataSize  = 0x40000ull;       // 256 KiB (64 pages — > 68 KiB TOTK region!)
constexpr u64 kMStackSize = 0x40000ull;       // 256 KiB stack
constexpr u64 kMStackBase = 0x20000000ull - kMStackSize;
constexpr u64 kMHolePage  = 14;               // 14th page inside kMDataBase (mimics 0x150592000..0x1505A3000 hole at page 14)
constexpr u64 kMHoleAddr  = kMDataBase + kMHolePage * 4096ull;
constexpr u64 kMMainBase  = 0x80000000ull;
constexpr u64 kMMainSize  = 0x83AE6000ull - 0x80000000ull;
constexpr u64 kMSdkBase   = 0x84152000ull;
constexpr u64 kMSdkSize   = 0xB86000ull + (8u << 20);
constexpr u64 kMaxDynSteps = 8000;            // hard cap on steps / calls to prevent infinite loops

// ---- Thread-local execution & fault recovery state ---------------------------------------------

struct ThreadFaultCtx {
    CodeArena* arena = nullptr;
    u8* membase = nullptr;
    u64 saved_rsp = 0;
    bool active = false;
    bool fault_pages = false;
    bool has_hole = false;
    bool allow_unmapped = false;
    bool faulted = false;
    u64 fault_rip = 0;
    u64 fault_addr = 0;
    u64 fault_r14 = 0;
    u64 recoveries = 0;
    u64 float_traps = 0;
    u64 checked = 0;
    u32 active_fpcr = 0;
    u32 halt_in = 0;  // stop the core at this callback (0: never)
    u32 halt_rng = 1;
};

thread_local ThreadFaultCtx t_fctx;

// Another thread asks a core to stop at any time. From a callback the stop comes at the same place
// in every run of the seed.
void MaybeHalt(GuestState* st) {
    if (!t_fctx.halt_in || --t_fctx.halt_in) return;
    std::atomic_ref<u32>(st->halt).store(NxCpu::Aot::kAotHalt, std::memory_order_relaxed);
    t_fctx.halt_rng = t_fctx.halt_rng * 1664525u + 1013904223u;
    t_fctx.halt_in = 1 + (t_fctx.halt_rng >> 27);
}

void ProtectRange(u8* ptr, size_t size, bool rw) {
#ifdef _WIN32
    DWORD old = 0;
    VirtualProtect(ptr, size, rw ? PAGE_READWRITE : PAGE_NOACCESS, &old);
#else
    mprotect(ptr, size, rw ? (PROT_READ | PROT_WRITE) : PROT_NONE);
#endif
}

bool InValidDataOrStack(u64 va, u64 bytes, bool has_hole) {
    if (bytes == 0 || va + bytes < va) return false;
    const u64 end = va + bytes;
    const bool in_data = va >= kMDataBase && end <= kMDataBase + kMDataSize;
    if (in_data) {
        if (has_hole && !(end <= kMHoleAddr || va >= kMHoleAddr + 4096ull)) {
            return false;  // touches the unmapped hole page 14!
        }
        return true;
    }
    return va >= kMStackBase && end <= kMStackBase + kMStackSize;
}

// The rest of a native memcpy / memset, as AotCompiler::MemFallback does it
u32 MassiveHleBlock(u64 dst, u64 info, u64 src, u64 size) {
    const bool copy = (info & NxCpu::Aot::Fault::kInfoCopy) != 0;
    if (!InValidDataOrStack(dst, size, t_fctx.has_hole) ||
        (copy && (dst - src < size || src - dst < size || !InValidDataOrStack(src, size, t_fctx.has_hole)))) {
        return 1;
    }
    const auto open = [&](u64 va, bool rw) {
        const u64 first = va & ~u64{0xFFF};
        if (t_fctx.fault_pages) ProtectRange(t_fctx.membase + first, ((va + size + 0xFFF) & ~u64{0xFFF}) - first, rw);
    };
    open(dst, true);
    if (copy) {
        open(src, true);
        std::memcpy(t_fctx.membase + dst, t_fctx.membase + src, size);
        open(src, false);
    } else {
        std::memset(t_fctx.membase + dst, static_cast<int>(src & 0xFF), size);
    }
    open(dst, false);
    return 0;
}

u32 MassiveMemFallback(GuestState* st, u64 vaddr, u64 info, u64* buf) {
    MaybeHalt(st);
    if ((info & (NxCpu::Aot::Fault::kInfoCopy | NxCpu::Aot::Fault::kInfoFill)) != 0) {
        return t_fctx.membase ? MassiveHleBlock(vaddr, info, buf[0], buf[1]) : 1;
    }
    const int bytes = static_cast<int>(info & 0xFF);
    if (bytes <= 0 || bytes > 16 || !t_fctx.membase) return 1;
    const bool is_write = (info & 0x100) != 0;
    const bool is_excl  = (info & 0x200) != 0;

    if (!InValidDataOrStack(vaddr, static_cast<u64>(bytes), t_fctx.has_hole)) {
        if (t_fctx.allow_unmapped) {
            // Mirrors production AotCompiler::MemFallback: unmapped reads return 0, unmapped writes are ignored.
            if (is_excl) {
                buf[1] = 0;
            } else if (!is_write) {
                buf[0] = 0;
                buf[1] = 0;
            }
            return 0;
        }
        return 1;
    }
    // Only emulate protected pages when fault_pages or hole-boundary RetryCopy is active
    u8* host = t_fctx.membase + vaddr;
    u8* const page = reinterpret_cast<u8*>(reinterpret_cast<uintptr_t>(host) & ~uintptr_t{0xFFF});
    const size_t span = static_cast<size_t>(((host + bytes - 1) - page) / 4096 + 1) * 4096;
#ifdef _WIN32
    DWORD old = 0;
    if (t_fctx.fault_pages) VirtualProtect(page, span, PAGE_READWRITE, &old);
#else
    if (t_fctx.fault_pages) mprotect(page, span, PROT_READ | PROT_WRITE);
#endif
    if (is_excl) {
        // 16 bytes: buf = value low, expected low, value high, expected high
        u64 cur[2] = {};
        std::memcpy(cur, host, bytes);
        const bool stored = cur[0] == buf[1] && (bytes != 16 || cur[1] == buf[3]);
        if (stored) {
            const u64 value[2] = {buf[0], buf[2]};
            std::memcpy(host, value, bytes);
        }
        buf[1] = stored ? 1 : 0;
    } else if (is_write) {
        std::memcpy(host, buf, bytes);
    } else {
        buf[0] = 0;
        buf[1] = 0;
        std::memcpy(buf, host, bytes);
    }
#ifdef _WIN32
    if (t_fctx.fault_pages) VirtualProtect(page, span, old, &old);
#else
    if (t_fctx.fault_pages) mprotect(page, span, PROT_NONE);
#endif
    return 0;
}

u64 NXEMU_AOT_CALLBACK MassiveFastSvc(GuestState* st, u32 svc) noexcept {
    MaybeHalt(st);
    if (svc == 0x1Eu) return 0x12345678ull;  // matches MassiveDynEnv::GetCNTPCT()
    return 0;
}

void NXEMU_AOT_CALLBACK MassiveMarkPage(GuestState* st, u64 page) {
    u8* map = reinterpret_cast<u8*>(st->write_track_map);
    if (!map || page >= kPages) return;
    map[page] = 1;
    map[kWriteTrackL2 + (page >> 9)] = 1;
    map[kWriteTrackL1 + (page >> 18)] = 1;
}

constexpr u64 kMNanVec = 1u << 16;
constexpr u64 kMNanThree = 1u << 17;

u64 NXEMU_AOT_CALLBACK MassiveNanFixup(u64 a, u64 b, u64 c, u64 r, u64 info) {
    if (NxCpu::Aot::FpHelper::OpOf(info) != 0) {
        NxCpu::Aot::FpHelper::Run(reinterpret_cast<u8*>(a), info, t_fctx.active_fpcr);
        return 0;
    }
    const unsigned bits = static_cast<unsigned>(info & 0xFF);
    const bool three = (info & kMNanThree) != 0;
    if ((info & kMNanVec) == 0) {
        (void)r;
        return NxCpu::Aot::FpHelper::ProcessNaNsBits(a, b, c, bits, three, t_fctx.active_fpcr);
    }
    u8* p = reinterpret_cast<u8*>(a);
    const size_t lanes = 16 / (bits / 8);
    for (size_t i = 0; i < lanes; ++i) {
        u64 v[4] = {};
        for (int k = 0; k < 4; ++k) std::memcpy(&v[k], p + 16 * k + i * (bits / 8), bits / 8);
        const u64 exp = bits == 32 ? 0x7F800000ull : 0x7FF0000000000000ull;
        const u64 frac = bits == 32 ? 0x007FFFFFull : 0x000FFFFFFFFFFFFFull;
        if ((v[3] & exp) == exp && (v[3] & frac) != 0) {
            const u64 fixed = NxCpu::Aot::FpHelper::ProcessNaNsBits(v[0], v[1], v[2], bits, three, t_fctx.active_fpcr);
            std::memcpy(p + 48 + i * (bits / 8), &fixed, bits / 8);
        }
    }
    return 0;
}

void MassiveCheckedAccess(NxCpu::Aot::Fault::PortableContext* ctx) {
    uintptr_t base = 0;
    NxCpu::Aot::Fault::Site site;
    if (FindFaultSite(static_cast<uintptr_t>(ctx->Rip), base, site) && NxCpu::Aot::Fault::Emulate(*ctx, site, base)) {
        ++t_fctx.checked;
    }
}

// ---- Global cross-platform fault handler + Xbyak trampoline (thread-safe, no longjmp!) ---------

struct GuardTrampoline : Xbyak::CodeGenerator {
    using Fn = void (*)(GuestState*, u8*, const u8*, u64*);
    Fn entry = nullptr;
    const u8* resume = nullptr;

    GuardTrampoline() : CodeGenerator(4096, Xbyak::AutoGrow) {
        using namespace Xbyak::util;
        for (const Xbyak::Reg64& r : {rbx, rbp, rsi, rdi, r12, r13, r14, r15}) push(r);
        sub(rsp, 200);
        for (int k = 0; k < 10; ++k) movups(ptr[rsp + 32 + 16 * k], Xbyak::Xmm(6 + k));
#ifdef _WIN32
        // Win64: rcx=st, rdx=membase, r8=target, r9=&saved_rsp
        mov(ptr[r9], rsp);
        call(r8);
#else
        // SysV: rdi=st, rsi=membase, rdx=target, rcx=&saved_rsp
        mov(ptr[rcx], rsp);
        call(rdx);
#endif
        Xbyak::Label out;
        L(out);
        for (int k = 0; k < 10; ++k) movups(Xbyak::Xmm(6 + k), ptr[rsp + 32 + 16 * k]);
        add(rsp, 200);
        for (const Xbyak::Reg64& r : {r15, r14, r13, r12, rdi, rsi, rbp, rbx}) pop(r);
        ret();
        ready(Xbyak::CodeGenerator::PROTECT_RWE);
        entry = getCode<Fn>();
        resume = out.getAddress();
    }
};

class GlobalFaultHandler {
public:
    GlobalFaultHandler() {
        tramp_ = std::make_unique<GuardTrampoline>();
        resume_addr_ = reinterpret_cast<uintptr_t>(tramp_->resume);
#ifdef _WIN32
        handle_ = AddVectoredExceptionHandler(1, &VehHandler);
#elif (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
        struct sigaction sa{};
        sa.sa_sigaction = &PosixHandler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, &prev_segv_);
        sigaction(SIGFPE, &sa, &prev_fpe_);
#ifdef __APPLE__
        sigaction(SIGBUS, &sa, &prev_bus_);
#endif
#endif
    }
    ~GlobalFaultHandler() {
#ifdef _WIN32
        if (handle_) RemoveVectoredExceptionHandler(handle_);
#elif (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
        sigaction(SIGSEGV, &prev_segv_, nullptr);
        sigaction(SIGFPE, &prev_fpe_, nullptr);
#ifdef __APPLE__
        sigaction(SIGBUS, &prev_bus_, nullptr);
#endif
#endif
    }

    // Behind the handler of a tier made since: that one gets the faults it knows first
    void MoveLast() {
#ifdef _WIN32
        std::lock_guard lock(order_mutex_);
        void* const last = AddVectoredExceptionHandler(0, &VehHandler);
        RemoveVectoredExceptionHandler(handle_);
        handle_ = last;
#endif
    }

    bool RunProtected(const u8* target, GuestState* st, u8* membase) const {
        t_fctx.faulted = false;
        t_fctx.fault_rip = 0;
        t_fctx.fault_addr = 0;
        t_fctx.fault_r14 = 0;
        t_fctx.active = true;
        tramp_->entry(st, membase, target, &t_fctx.saved_rsp);
        t_fctx.active = false;
        return !t_fctx.faulted;
    }

private:
    static inline uintptr_t resume_addr_ = 0;
    std::unique_ptr<GuardTrampoline> tramp_;
#ifdef _WIN32
    static LONG CALLBACK VehHandler(EXCEPTION_POINTERS* ep) {
        if (!t_fctx.active || !t_fctx.arena) return EXCEPTION_CONTINUE_SEARCH;
        const DWORD code = ep->ExceptionRecord->ExceptionCode;
        const uintptr_t rip = static_cast<uintptr_t>(ep->ContextRecord->Rip);
        if (code == EXCEPTION_FLT_INVALID_OPERATION || code == 0xC00002B4 || code == 0xC00002B5) {
            uint32_t mxcsr = ep->ContextRecord->MxCsr;
            if (t_fctx.arena->Contains(reinterpret_cast<const void*>(rip))) {
                if (!NxCpu::Aot::Fault::EmulateFloat(*ep->ContextRecord, mxcsr)) std::abort();
                ++t_fctx.float_traps;
            } else {
                mxcsr |= NxCpu::Aot::Fault::kMxcsrInvalidMask;
            }
            ep->ContextRecord->MxCsr = ep->ContextRecord->FltSave.MxCsr = mxcsr;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        if (code == EXCEPTION_ACCESS_VIOLATION && t_fctx.arena->Contains(reinterpret_cast<const void*>(rip))) {
            uintptr_t base = 0;
            NxCpu::Aot::Fault::Site site;
            if (FindFaultSite(rip, base, site) && NxCpu::Aot::Fault::Emulate(*ep->ContextRecord, site, base)) {
                ++t_fctx.recoveries;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
        t_fctx.faulted = true;
        t_fctx.fault_rip = rip;
        t_fctx.fault_addr = ep->ExceptionRecord->NumberParameters >= 2 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
        t_fctx.fault_r14 = ep->ContextRecord->R14;
        ep->ContextRecord->Rsp = t_fctx.saved_rsp;
        ep->ContextRecord->Rip = resume_addr_;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    void* handle_ = nullptr;
    std::mutex order_mutex_;
#elif (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
    static inline struct sigaction prev_segv_{};
    static inline struct sigaction prev_fpe_{};
#ifdef __APPLE__
    static inline struct sigaction prev_bus_{};
#endif
    static void PosixHandler(int sig, siginfo_t* info, void* raw_ctx) {
        if (t_fctx.active && t_fctx.arena && raw_ctx) {
            ucontext_t* uc = static_cast<ucontext_t*>(raw_ctx);
#if defined(__APPLE__)
            const uintptr_t rip = static_cast<uintptr_t>(uc->uc_mcontext->__ss.__rip);
            const u64 r14 = uc->uc_mcontext->__ss.__r14;
#else
            const uintptr_t rip = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
            const u64 r14 = static_cast<u64>(uc->uc_mcontext.gregs[REG_R14]);
#endif
            if (sig == SIGFPE) {
                if (uint32_t* const mxcsr = NxCpu::Aot::Fault::PosixMxcsr(*uc)) {
                    if (t_fctx.arena->Contains(reinterpret_cast<const void*>(rip))) {
                        NxCpu::Aot::Fault::PortableContext ctx{};
                        NxCpu::Aot::Fault::ReadPosix(*uc, ctx);
                        if (!NxCpu::Aot::Fault::EmulateFloat(ctx, *mxcsr)) std::abort();
                        NxCpu::Aot::Fault::WritePosix(*uc, ctx);
                        ++t_fctx.float_traps;
                    } else {
                        *mxcsr |= NxCpu::Aot::Fault::kMxcsrInvalidMask;
                    }
                    return;
                }
            }
            if (t_fctx.arena->Contains(reinterpret_cast<const void*>(rip))) {
                uintptr_t base = 0;
                NxCpu::Aot::Fault::Site site;
                if (FindFaultSite(rip, base, site) && NxCpu::Aot::Fault::EmulatePosix(*uc, site, base)) {
                    ++t_fctx.recoveries;
                    return;
                }
            }
            t_fctx.faulted = true;
            t_fctx.fault_rip = rip;
            t_fctx.fault_addr = info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
            t_fctx.fault_r14 = r14;
#if defined(__APPLE__)
            uc->uc_mcontext->__ss.__rsp = t_fctx.saved_rsp;
            uc->uc_mcontext->__ss.__rip = resume_addr_;
#else
            uc->uc_mcontext.gregs[REG_RSP] = static_cast<greg_t>(t_fctx.saved_rsp);
            uc->uc_mcontext.gregs[REG_RIP] = static_cast<greg_t>(resume_addr_);
#endif
            return;
        }
#ifdef __APPLE__
        const struct sigaction& prev = sig == SIGFPE ? prev_fpe_ : (sig == SIGBUS) ? prev_bus_ : prev_segv_;
#else
        const struct sigaction& prev = sig == SIGFPE ? prev_fpe_ : prev_segv_;
#endif
        if ((prev.sa_flags & SA_SIGINFO) && prev.sa_sigaction) {
            prev.sa_sigaction(sig, info, raw_ctx);
            return;
        }
        if (prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN) {
            prev.sa_handler(sig);
            return;
        }
        std::signal(sig, SIG_DFL);
        std::raise(sig);
    }
#endif
};

// ---- ARM64 instruction encoders ----------------------------------------------------------------

inline u32 EncBl(u64 pc, u64 target) {
    return 0x94000000u | (static_cast<u32>((target - pc) >> 2) & 0x03FFFFFFu);
}
inline u32 EncB(u64 pc, u64 target) {
    return 0x14000000u | (static_cast<u32>((target - pc) >> 2) & 0x03FFFFFFu);
}
inline u32 EncBCond(u64 pc, u64 target, u32 cond) {
    return 0x54000000u | ((static_cast<u32>((target - pc) >> 2) & 0x7FFFFu) << 5) | (cond & 15u);
}
inline u32 EncCbz64(u64 pc, u64 target, u32 reg) {
    return 0xB4000000u | ((static_cast<u32>((target - pc) >> 2) & 0x7FFFFu) << 5) | (reg & 31u);
}
inline u32 EncCbnz64(u64 pc, u64 target, u32 reg) {
    return 0xB5000000u | ((static_cast<u32>((target - pc) >> 2) & 0x7FFFFu) << 5) | (reg & 31u);
}
inline u32 EncBlr(u32 reg) { return 0xD63F0000u | ((reg & 31u) << 5); }
inline u32 EncMovz32(u32 rd, u32 imm16) { return 0x52800000u | ((imm16 & 0xFFFFu) << 5) | (rd & 31u); }
inline u32 EncMovz64(u32 rd, u32 imm16, u32 hw = 0) {
    return 0xD2800000u | ((hw & 3u) << 21) | ((imm16 & 0xFFFFu) << 5) | (rd & 31u);
}
inline u32 EncMovk64(u32 rd, u32 imm16, u32 hw) {
    return 0xF2800000u | ((hw & 3u) << 21) | ((imm16 & 0xFFFFu) << 5) | (rd & 31u);
}
inline u32 EncSubs32Imm(u32 rd, u32 rn, u32 imm12) {
    return 0x71000000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}
inline u32 EncSubs64Imm(u32 rd, u32 rn, u32 imm12) {
    return 0xF1000000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}
inline u32 EncAdd64Imm(u32 rd, u32 rn, u32 imm12) {
    return 0x91000000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}
inline u32 EncSub64Imm(u32 rd, u32 rn, u32 imm12) {
    return 0xD1000000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}
inline u32 EncAdd64Reg(u32 rd, u32 rn, u32 rm) {
    return 0x8B000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}
inline u32 EncEor64Reg(u32 rd, u32 rn, u32 rm) {
    return 0xCA000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}
inline u32 EncAdrp(u64 pc, u64 target_page, u32 rd) {
    const s64 dp = static_cast<s64>(target_page >> 12) - static_cast<s64>(pc >> 12);
    const u32 immlo = static_cast<u32>(dp) & 3u;
    const u32 immhi = static_cast<u32>(dp >> 2) & 0x7FFFFu;
    return 0x90000000u | (immlo << 29) | (immhi << 5) | (rd & 31u);
}
inline u32 EncAdr(u64 pc, u64 target, u32 rd) {
    const s64 d = static_cast<s64>(target) - static_cast<s64>(pc);
    const u32 immlo = static_cast<u32>(d) & 3u;
    const u32 immhi = static_cast<u32>(d >> 2) & 0x7FFFFu;
    return 0x10000000u | (immlo << 29) | (immhi << 5) | (rd & 31u);
}
inline u32 EncSvc(u32 imm16) { return 0xD4000001u | ((imm16 & 0xFFFFu) << 5); }
inline u32 EncBr(u32 rn) { return 0xD61F0000u | ((rn & 31u) << 5); }
inline void EmitMovImm64(std::vector<u32>& out, u32 rd, u64 val) {
    out.push_back(EncMovz64(rd, static_cast<u32>(val & 0xFFFFu), 0));
    if ((val >> 16) & 0xFFFFu) out.push_back(EncMovk64(rd, static_cast<u32>((val >> 16) & 0xFFFFu), 1));
    if ((val >> 32) & 0xFFFFu) out.push_back(EncMovk64(rd, static_cast<u32>((val >> 32) & 0xFFFFu), 2));
    if ((val >> 48) & 0xFFFFu) out.push_back(EncMovk64(rd, static_cast<u32>((val >> 48) & 0xFFFFu), 3));
}
constexpr u32 kNop = 0xD503201Fu;
constexpr u32 kRet = 0xD65F03C0u;
constexpr u32 kSvc = 0xD4000001u;
constexpr u32 kStpFpLrPre  = 0xA9BF7BFDu;  // stp x29, x30, [sp, #-16]!
constexpr u32 kLdpFpLrPost = 0xA8C17BFDu;  // ldp x29, x30, [sp], #16

// Canonical ARM64 GPR memcpy(dst=x0, src=x1, len=x2) -> x0 (8x 64-bit loads + 8x 64-bit stores per 64B loop,
// triggers HleMemcpyEligible + BehavesAsMemcpy!)
static const std::vector<u32> kHleMemcpyFn = {
    0xAA0003E3u,  // mov x3, x0
    0xAA0103E4u,  // mov x4, x1
    0xAA0203E5u,  // mov x5, x2
    0xF10100BFu,  // cmp x5, #64
    0x54000183u,  // b.lo +48 (tail)
    0xA8C11C86u,  // ldp x6, x7, [x4], #16
    0xA8C12488u,  // ldp x8, x9, [x4], #16
    0xA8C12C8Au,  // ldp x10, x11, [x4], #16
    0xA8C1348Cu,  // ldp x12, x13, [x4], #16
    0xA8811C66u,  // stp x6, x7, [x3], #16
    0xA8812468u,  // stp x8, x9, [x3], #16
    0xA8812C6Au,  // stp x10, x11, [x3], #16
    0xA881346Cu,  // stp x12, x13, [x3], #16
    0xF10100A5u,  // subs x5, x5, #64
    0xF10100BFu,  // cmp x5, #64
    0x54FFFEC2u,  // b.hs -40 (loop64)
    0xB40000A5u,  // cbz x5, done
    0x38401486u,  // ldrb w6, [x4], #1
    0x38001466u,  // strb w6, [x3], #1
    0xF10004A5u,  // subs x5, x5, #1
    0x54FFFFA1u,  // b.ne -12
    0xD65F03C0u,  // ret
};

// Canonical ARM64 NEON memset(dst=x0, byte=w1, len=x2) -> x0 (triggers HleMemsetEligible + BehavesAsMemset)
static const std::vector<u32> kHleMemsetFn = {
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

// ---- Instruction decoder patterns for safe body filtering --------------------------------------

struct PatInfo {
    std::string fn;
    u32 mask = 0;
    u32 expected = 0;
};

const std::vector<PatInfo>& SafePatterns() {
    static const std::vector<PatInfo> pats = [] {
        struct Raw { const char* fn; const char* bits; };
        static const Raw raw[] = {
#define INST(fn, name, bitstring) {#fn, bitstring},
#include "dynarmic/frontend/A64/decoder/a64.inc"
#undef INST
        };
        static const std::set<std::string> excluded{
            "SVC", "BRK", "HLT", "MSR_imm", "MSR_reg", "MRS", "SYS", "SYSL", "HINT", "WFE", "WFI",
            "YIELD", "SEV", "SEVL", "CLREX", "DSB", "DMB", "ISB", "BLR", "BR", "ERET", "RET", "BL",
            "BLRA", "BRA", "ERETA", "RETA", "STXP", "STLXP", "LDXP", "LDAXP",
            "DC_IVAC", "DC_ISW", "DC_CSW", "DC_CISW", "DC_ZVA", "DC_CVAC", "DC_CVAU", "DC_CVAP",
            "DC_CIVAC", "IC_IALLU", "IC_IALLUIS", "IC_IVAU",
            "B_cond", "CBZ", "CBNZ", "TBZ", "TBNZ", "B_uncond"};
        std::vector<PatInfo> out;
        for (const Raw& r : raw) {
            if (excluded.count(r.fn) || std::strncmp(r.fn, "UnallocatedEncoding", 19) == 0) continue;
            u32 mask = 0, expected = 0;
            for (int i = 0; i < 32; ++i) {
                const u32 bit = 1u << (31 - i);
                if (r.bits[i] == '0') mask |= bit;
                else if (r.bits[i] == '1') { mask |= bit; expected |= bit; }
            }
            out.push_back({r.fn, mask, expected});
        }
        return out;
    }();
    return pats;
}

// Instructions for the programs when there is no game to take them from: of each kind, encodings
// the translator accepts (a random one is often reserved, and ends the program).
std::vector<u32> RandomPool(u64 seed) {
    std::mt19937_64 rng(seed);
    std::vector<u32> out;
    const Dynarmic::A64::LocationDescriptor at{kMCodeBase, Dynarmic::FP::FPCR{}};
    Dynarmic::A64::TranslationOptions options{};
    options.arch_features = Dynarmic::A64::all_arch_features;
    for (const PatInfo& p : SafePatterns()) {
        for (int tries = 0, found = 0; tries < 400 && found < 48; ++tries) {
            const u32 inst = (static_cast<u32>(rng()) & ~p.mask) | p.expected;
            Dynarmic::IR::Block block{at};
            if (!Dynarmic::A64::TranslateSingleInstruction(block, at, inst, options)) continue;
            out.push_back(inst);
            ++found;
        }
    }
    return out;
}

bool IsSafeNonBranchInst(u32 inst) {
    for (const PatInfo& p : SafePatterns()) {
        if ((inst & p.mask) == p.expected) return true;
    }
    return false;
}

// ---- Dynarmic callbacks-only reference with step budget, hole support & unmapped mirroring -----

struct MassiveDynEnv final : Dynarmic::A64::UserCallbacks {
    GuestMemory* mem = nullptr;
    Dynarmic::A64::Jit* jit = nullptr;
    bool has_hole = false;
    bool allow_unmapped = false;
    bool real_images = false;
    u32 core_index = 0;
    u64 dirty_data = 0;
    u64 dirty_stack = 0;
    std::string error;
    bool svc = false;
    u64 ticks_left = kMaxDynSteps;
    u64 refused = 0, refused_at = 0;

    void MarkDirty(u64 a, size_t n) {
        if (n == 0 || a + n < a) return;
        const u64 p0 = a >> 12;
        const u64 p1 = (a + n - 1) >> 12;
        for (u64 p = p0; p <= p1; ++p) {
            if (p >= (kMDataBase >> 12) && p < ((kMDataBase + kMDataSize) >> 12)) {
                dirty_data |= u64{1} << (p - (kMDataBase >> 12));
            } else if (p >= (kMStackBase >> 12) && p < ((kMStackBase + kMStackSize) >> 12)) {
                dirty_stack |= u64{1} << (p - (kMStackBase >> 12));
            }
        }
    }

    bool IsCodeRange(u64 a, size_t n) const {
        if (a + n < a) return false;
        if (a >= kMDriver && a + n <= kMDriver + 0x10000ull) return true;
        if (real_images) {
            if (a >= kMMainBase && a + n <= kMMainBase + kMMainSize) return true;
            if (a >= kMSdkBase && a + n <= kMSdkBase + kMSdkSize) return true;
        }
        return false;
    }

    bool CanAccess(u64 a, size_t n, bool write) const {
        if (InValidDataOrStack(a, n, has_hole)) return true;
        if (!write && a >= kMTls && a + n <= kMTls + 0x10000ull && a + n >= a) return true;
        if (!write && IsCodeRange(a, n)) return true;
        return false;
    }

    template <typename T>
    T Rd(u64 a) {
        if (!CanAccess(a, sizeof(T), false)) {
            if (allow_unmapped) return T{};
            error = "unmapped read";
            jit->HaltExecution(CpuHaltReason::BreakLoop);
            return T{};
        }
        T v{};
        std::memcpy(&v, mem->base + a, sizeof(T));
        return v;
    }

    template <typename T>
    void Wr(u64 a, T v) {
        if (!CanAccess(a, sizeof(T), true)) {
            if (allow_unmapped) return;
            error = "unmapped write";
            jit->HaltExecution(CpuHaltReason::BreakLoop);
            return;
        }
        std::memcpy(mem->base + a, &v, sizeof(T));
        MarkDirty(a, sizeof(T));
    }

    std::optional<u32> MemoryReadCode(u64 a) override {
        if (!IsCodeRange(a, 4)) {
            error = "unmapped code";
            jit->HaltExecution(CpuHaltReason::BreakLoop);
            return std::nullopt;
        }
        u32 v = 0;
        std::memcpy(&v, mem->base + a, 4);
        return v;
    }
    u8 MemoryRead8(u64 a) override { return Rd<u8>(a); }
    u16 MemoryRead16(u64 a) override { return Rd<u16>(a); }
    u32 MemoryRead32(u64 a) override { return Rd<u32>(a); }
    u64 MemoryRead64(u64 a) override { return Rd<u64>(a); }
    Dynarmic::A64::Vector MemoryRead128(u64 a) override {
        if (!CanAccess(a, 16, false)) {
            if (allow_unmapped) return {0, 0};
            error = "unmapped read128";
            jit->HaltExecution(CpuHaltReason::BreakLoop);
            return {0, 0};
        }
        u64 lo = 0, hi = 0;
        std::memcpy(&lo, mem->base + a, 8);
        std::memcpy(&hi, mem->base + a + 8, 8);
        return {lo, hi};
    }
    void MemoryWrite8(u64 a, u8 v) override { Wr(a, v); }
    void MemoryWrite16(u64 a, u16 v) override { Wr(a, v); }
    void MemoryWrite32(u64 a, u32 v) override { Wr(a, v); }
    void MemoryWrite64(u64 a, u64 v) override { Wr(a, v); }
    void MemoryWrite128(u64 a, Dynarmic::A64::Vector v) override {
        if (!CanAccess(a, 16, true)) {
            if (allow_unmapped) return;
            error = "unmapped write128";
            jit->HaltExecution(CpuHaltReason::BreakLoop);
            return;
        }
        std::memcpy(mem->base + a, &v[0], 8);
        std::memcpy(mem->base + a + 8, &v[1], 8);
        MarkDirty(a, 16);
    }

    // An atomic instruction repeats a refused write until the memory aborts: such a program is not compared
    bool Refused(u64 a) {
        refused = a == refused_at ? refused + 1 : 1;
        refused_at = a;
        if (refused > 1000) {
            error = "refused atomic";
            jit->HaltExecution(CpuHaltReason::DataAbort);
        }
        return false;
    }

    template <typename T>
    bool WrExcl(u64 a, T val, T exp) {
        if (!CanAccess(a, sizeof(T), true)) {
            if (allow_unmapped) return Refused(a);
            error = "unmapped excl";
            jit->HaltExecution(CpuHaltReason::DataAbort);
            jit->HaltExecution(CpuHaltReason::BreakLoop);
            return false;
        }
        T cur{};
        std::memcpy(&cur, mem->base + a, sizeof(T));
        if (cur != exp) return false;
        std::memcpy(mem->base + a, &val, sizeof(T));
        MarkDirty(a, sizeof(T));
        return true;
    }
    bool MemoryWriteExclusive8(u64 a, u8 v, u8 e) override { return WrExcl(a, v, e); }
    bool MemoryWriteExclusive16(u64 a, u16 v, u16 e) override { return WrExcl(a, v, e); }
    bool MemoryWriteExclusive32(u64 a, u32 v, u32 e) override { return WrExcl(a, v, e); }
    bool MemoryWriteExclusive64(u64 a, u64 v, u64 e) override { return WrExcl(a, v, e); }
    bool MemoryWriteExclusive128(u64 a, Dynarmic::A64::Vector v, Dynarmic::A64::Vector e) override { return WrExcl(a, v, e); }

    void InterpreterFallback(u64, size_t) override { error = "interpreter"; jit->HaltExecution(CpuHaltReason::BreakLoop); }
    void CallSVC(u32 swi) override {
        if (swi == 0x10u) {
            jit->SetRegister(0, core_index);
            return;
        }
        if (swi == 0x1Eu) {
            jit->SetRegister(0, 0x12345678ull);
            return;
        }
        svc = true;
        jit->HaltExecution(CpuHaltReason::BreakLoop);
    }
    void ExceptionRaised(u64, Dynarmic::A64::Exception ex) override {
        error = "exception:" + std::to_string(static_cast<int>(ex));
        jit->HaltExecution(CpuHaltReason::BreakLoop);
    }
    void AddTicks(u64 t) override {
        if (t >= ticks_left) {
            ticks_left = 0;
            error = "step limit";
            jit->HaltExecution(CpuHaltReason::BreakLoop);
        } else {
            ticks_left -= t;
        }
    }
    u64 GetTicksRemaining() override { return ticks_left; }
    u64 GetCNTPCT() override { return 0x12345678ull; }
};

std::string DiffStates(const GuestState& ref, const GuestState& got, bool aapcs_only) {
    char buf[192];
    for (int i = 0; i < 31; ++i) {
        if (aapcs_only && !(i == 0 || i >= 19)) continue;
        if (ref.x[i] != got.x[i]) {
            std::snprintf(buf, sizeof(buf), "x%d ref=%016llx got=%016llx", i,
                          static_cast<unsigned long long>(ref.x[i]),
                          static_cast<unsigned long long>(got.x[i]));
            return buf;
        }
    }
    if (ref.sp != got.sp) {
        std::snprintf(buf, sizeof(buf), "sp ref=%016llx got=%016llx",
                      static_cast<unsigned long long>(ref.sp),
                      static_cast<unsigned long long>(got.sp));
        return buf;
    }
    if (!aapcs_only && ref.nzcv != got.nzcv) {
        std::snprintf(buf, sizeof(buf), "nzcv ref=%08x got=%08x", ref.nzcv, got.nzcv);
        return buf;
    }
    for (int i = 0; i < 32; ++i) {
        if (aapcs_only && !(i >= 8 && i < 16)) continue;
        if (ref.v[i][0] != got.v[i][0] || (!aapcs_only && ref.v[i][1] != got.v[i][1])) {
            std::snprintf(buf, sizeof(buf), "v%d ref=%016llx:%016llx got=%016llx:%016llx", i,
                          static_cast<unsigned long long>(ref.v[i][1]),
                          static_cast<unsigned long long>(ref.v[i][0]),
                          static_cast<unsigned long long>(got.v[i][1]),
                          static_cast<unsigned long long>(got.v[i][0]));
            return buf;
        }
    }
    return {};
}

// ---- Per-worker harness ------------------------------------------------------------------------

// The compiler puts native code in place of this whole function (strcmp, memcpy...), which leaves the
// registers a call may change as they were
bool IsReplaced(const GuestMemory& mem, u64 pc) {
    namespace Internal = NxCpu::Aot::Internal;
    const auto read = [&mem](u64 at) { return std::optional<u32>(mem.Read32(at)); };
    Internal::SlotTable slots;
    Internal::FunctionIR ir = Internal::BuildFunction(pc, 0, read, slots, [](u64) { return false; });
    Internal::CompiledBlob blob;
    return Internal::CompileFunctionX64(std::move(ir), NxCpu::Aot::AotCompilerOptions::Production(true), blob).empty() && blob.hle_kind != 0;
}

// Runs the program as the core loop does (ArmDynarmic64::RunThread): in and out of native code at
// each transfer the tier does not link, at each stop, at each function it has no code for.
struct TierRun {
    enum Outcome { Done, HandOver, Wrong };
    ProductionTier* tier = nullptr;
    std::mt19937_64 rng;
    bool may_hand_over = false;  // to Dynarmic, at a random exit
    Outcome outcome = Wrong;
    u32 transfers = 0;
};
thread_local TierRun t_tier;

void RunInTier(GuestState* st, u8*) {
    using namespace NxCpu::Aot;
    TierRun& run = t_tier;
    run.outcome = TierRun::Wrong;
    for (run.transfers = 0; run.transfers < 200000; ++run.transfers) {
        if (run.transfers && run.may_hand_over && run.rng() % 8 == 0) {
            run.outcome = TierRun::HandOver;
            return;
        }
        const u8* const entry = (st->fpcr & ~0x01000000u) == 0 ? run.tier->Entry(st->pc) : nullptr;
        if (!entry) {
            run.outcome = TierRun::HandOver;
            return;
        }
        const u64 next = run.tier->Execute(*st, entry, 1 + static_cast<u32>(run.rng() % 64));
        switch (st->exit) {
        case AotExitSvc:
            // A stop request sends the calls the native code answers itself to the kernel
            if (st->svc_number == 0x10) st->x[0] = st->core_index;
            else if (st->svc_number == 0x1E) st->x[0] = MassiveFastSvc(st, 0x1E);
            else {
                run.outcome = TierRun::Done;
                return;
            }
            std::atomic_ref<u32>(st->halt).store(0, std::memory_order_relaxed);
            break;
        case AotExitNone:
            if (!next) return;
            st->pc = next;
            break;
        case AotExitIndirect:
        case AotExitReturnMismatch:
            break;
        case AotExitPreempt:
            std::atomic_ref<u32>(st->halt).store(0, std::memory_order_relaxed);
            break;
        case AotExitUnsupported:
            if (!run.tier->Tier().Lookup(st->pc)) break;  // a callee with no code yet
            [[fallthrough]];
        case AotExitFpcr:
            run.outcome = TierRun::HandOver;
            return;
        default:
            return;
        }
    }
}

struct FuzzRuntime {
    std::vector<u64> slots;
    std::map<u64, const u8*> entries;
    std::deque<NxCpu::Aot::AotDispatchTable::Target> targets;
    NxCpu::Aot::AotDispatchTable dispatch;
    void Register(u64 pc, const u8* host) {
        entries[pc] = host;
        NxCpu::Aot::AotDispatchTable::Target& t = targets.emplace_back();
        t.pc = pc;
        t.host = t.fast_host = host;
        dispatch.Publish(t);
    }
};

struct WorkerStats {
    std::atomic<u64> programs{0};
    std::atomic<u64> compiled{0};
    std::atomic<u64> executions{0};
    std::atomic<u64> failures{0};
    std::atomic<u64> recoveries{0};
    std::atomic<u64> float_traps{0};
    std::atomic<u64> checked{0};
    std::atomic<u64> hle_verified{0};
    std::atomic<u64> fpsr_verified{0};
    std::mutex mu;
    std::map<std::string, u64> mode_execs;
    std::map<std::string, u64> skips;
    std::set<std::string> unique_fails;
};

struct ProgramSpec {
    std::string mode;
    u64 entry_pc = kMCodeBase;
    std::vector<u64> extra_pcs;
    std::vector<std::pair<u64, std::vector<u32>>> code_chunks;  // (va, words)
    std::vector<std::pair<u64, std::vector<u8>>> byte_chunks;   // (va, bytes) e.g. jump tables
    bool has_hole = false;
    bool allow_unmapped = false;
    bool aapcs_only = false;
    bool require_hle = false;
    bool is_hle_memcpy = false;
    bool is_hle_memset = false;
    bool is_real = false;
    bool is_fpedge = false;
};

void SaveRepro(const std::string& dir, const ProgramSpec& spec, u64 seed, u64 iter, int state_idx,
               const GuestState& init, const std::string& diff) {
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char fname[256];
    std::snprintf(fname, sizeof(fname), "%s/fail_%s_s%llu_i%llu_k%d.txt",
                  dir.c_str(), spec.mode.c_str(),
                  static_cast<unsigned long long>(seed),
                  static_cast<unsigned long long>(iter), state_idx);
    std::ofstream f(fname);
    if (!f) return;
    f << "mode=" << spec.mode << " seed=" << seed << " iter=" << iter << " state=" << state_idx << "\n";
    f << "entry=0x" << std::hex << spec.entry_pc << " fpcr=0x" << init.fpcr
      << " sp=0x" << init.sp << " nzcv=0x" << init.nzcv << "\n";
    f << "has_hole=" << spec.has_hole << " allow_unmapped=" << spec.allow_unmapped << "\n";
    f << "diff=" << diff << "\n";
    for (int i = 0; i < 31; ++i) {
        f << "x" << std::dec << i << "=0x" << std::hex << init.x[i] << ((i % 4 == 3) ? "\n" : " ");
    }
    f << "\n";
    for (const auto& [addr, words] : spec.code_chunks) {
        f << "chunk 0x" << std::hex << addr << " (" << std::dec << words.size() << " insts):";
        for (size_t i = 0; i < words.size(); ++i) {
            f << (i ? "," : " ") << std::hex << words[i];
        }
        f << "\n";
    }
}

void FillRandomBytes(std::vector<u8>& dst, std::mt19937_64& rng, bool pointer_friendly = false) {
    for (size_t i = 0; i + 8 <= dst.size(); i += 8) {
        u64 v = rng();
        if (pointer_friendly && (rng() & 1)) {
            // Valid aligned pointer inside kMDataBase so real game functions can chase struct pointers!
            v = kMDataBase + 0x2000 + 16ull * (rng() % 14000);
        }
        std::memcpy(dst.data() + i, &v, 8);
    }
}

void MakeRandomState(GuestState& st, std::mt19937_64& rng, const GuestMemory& mem,
                     const ProgramSpec& spec, bool test_unmapped_writes) {
    std::memset(&st, 0, sizeof(st));
    st.pc = kMDriver;
    st.sp = kMStackBase + kMStackSize / 2 + 16ull * (rng() % 256);
    static const u64 edge_vals[] = {
        0ull, 1ull, 2ull, 3ull, 4ull, 7ull, 8ull, 15ull, 16ull, 31ull, 32ull, 63ull, 64ull,
        127ull, 128ull, 255ull, 4095ull, 4096ull, 0x7FFFFFFFull, 0x80000000ull,
        0xFFFFFFFFull, 0x7FFFFFFFFFFFFFFFull, 0x8000000000000000ull, ~0ull
    };
    static const u64 page_edges[] = {0, 1, 7, 8, 15, 16, 0xFF0, 0xFF4, 0xFF8, 0xFF9, 0xFFC, 0xFFE, 0xFFF};

    for (int i = 0; i < 31; ++i) {
        const u64 r = rng() % 10;
        if (r < 4) {
            // Valid pointer inside 256 KiB data window (avoiding hole unless memory mode)
            u64 pg = rng() % (kMDataSize / 4096);
            if (!spec.has_hole && pg == kMHolePage) pg = (pg + 1) % (kMDataSize / 4096);
            if (pg == 0) pg = 1;
            if (pg >= kMDataSize / 4096 - 1) pg = kMDataSize / 4096 - 2;
            const u64 off = (rng() & 1) ? page_edges[rng() % std::size(page_edges)] : (rng() % 4096);
            st.x[i] = kMDataBase + pg * 4096ull + off;
        } else if (r < 6) {
            st.x[i] = kMStackBase + 0x4000 + (rng() % (kMStackSize - 0x8000));
        } else if (r == 6) {
            st.x[i] = edge_vals[rng() % std::size(edge_vals)];
        } else if (r == 7) {
            st.x[i] = rng() % 64;
        } else {
            st.x[i] = rng();
        }
    }
    if (spec.is_real) {
        // Real game functions expect valid stack frame & heap pointers in argument registers X0..X7, X29
        st.x[29] = st.sp;
        for (int i = 0; i < 8; ++i) {
            if ((rng() % 4) != 0) {
                st.x[i] = kMDataBase + 0x4000 + 16ull * (rng() % 4096);
            } else {
                st.x[i] = rng() % 32;
            }
        }
    }
    if (spec.mode == "memory") {
        // Bias X0..X7 directly around page boundaries & around hole page 14
        st.x[0] = kMDataBase + (kMHolePage - 1) * 4096ull + page_edges[rng() % std::size(page_edges)];
        st.x[1] = kMHoleAddr - 16ull + (rng() % 32);
        st.x[2] = kMHoleAddr + 4096ull - 8ull + (rng() % 32);
        st.x[3] = kMDataBase + 0x2000 + page_edges[rng() % std::size(page_edges)];
        if (test_unmapped_writes && (rng() % 3 == 0)) {
            static const u64 bad_addrs[] = {
                0x000000015059F000ull,
                0xFFFFFFFFFFFFFFF8ull,
                0x0000008000000000ull,
                kMHoleAddr + 16ull,
            };
            st.x[4] = bad_addrs[rng() % std::size(bad_addrs)];
        }
    }
    if (spec.mode == "pairs") {
        st.x[0] = kMDataBase + 0x2000 + 8 * (rng() % 32);
        st.x[1] = kMDataBase + 0x2000 + 8 * (rng() % 32);  // may overlap
        for (int i = 3; i < 8; ++i) st.x[i] = edge_vals[rng() % std::size(edge_vals)];
    }
    if (spec.is_hle_memcpy || spec.is_hle_memset) {
        static const u64 hle_lens[] = {
            0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 48, 63, 64, 65,
            96, 127, 128, 129, 192, 255, 256, 257, 511, 512, 1024, 4095, 4096, 4097,
            8192, 16384, 65535, 65536, 65537, 69632
        };
        const u64 len = (rng() % 3 != 0) ? hle_lens[rng() % std::size(hle_lens)] : (rng() % 9000);
        const u64 align_dst = rng() % 64;
        const u64 align_src = rng() % 64;
        const u64 max_off = kMDataSize - len - 256;
        const u64 dst_off = 0x1000 + (max_off > 0x2000 ? (rng() % (max_off - 0x2000)) : 0);
        st.x[0] = kMDataBase + (dst_off & ~63ull) + align_dst;
        if (spec.is_hle_memset) {
            st.x[1] = rng() & 0xFFFFFFFFull;  // full 32-bit W1 (only low byte must be used!)
            st.x[2] = len;
        } else {
            const u64 mode = rng() % 5;
            if (mode == 0 && dst_off >= 0x20000) {
                // Non-overlapping far
                st.x[1] = kMDataBase + 0x1000 + align_src;
            } else if (mode == 1 && st.x[0] + len + 128 < kMDataBase + kMDataSize) {
                // Overlapping dst < src (safe forward copy)
                st.x[1] = st.x[0] + 1 + (rng() % 64);
            } else if (mode == 2 && st.x[0] > kMDataBase + 128) {
                // Overlapping dst > src (must fall back to guest!)
                st.x[1] = st.x[0] - (1 + (rng() % 64));
            } else if (mode == 3) {
                // dst == src
                st.x[1] = st.x[0];
            } else {
                // Cross-page arbitrary non-overlapping
                const u64 src_off = (dst_off + len + 4096) < (kMDataSize - len - 256)
                                        ? (dst_off + len + 4096)
                                        : 0x1000;
                st.x[1] = kMDataBase + (src_off & ~63ull) + align_src;
            }
            st.x[2] = len;
        }
    }

    if (spec.mode == "stress") {
        // Keep X21/X22 as valid aligned data pointers inside kMDataBase for LDP/STP/LDXR/STXR
        st.x[21] = kMDataBase + 0x4000 + 16ull * (rng() % 512);
        st.x[22] = kMDataBase + 0x8000 + 16ull * (rng() % 512);
    } else if (spec.mode == "cfg") {
        // Switch index X0: 0..9 (0..7 hit jump-table cases, 8..9 hit default!)
        st.x[0] = rng() % 10;
    }

    static const u64 fp64[] = {
        0ull, 0x8000000000000000ull, 0x3FF0000000000000ull, 0xBFF0000000000000ull,
        0x3FE0000000000000ull, 0x3FF8000000000000ull, 0x4008000000000000ull,
        0x7FF0000000000000ull, 0xFFF0000000000000ull, 0x7FF8000000000001ull,
        0x7FF4000000000002ull, 0xFFF8000000000003ull, 0x0000000000000001ull,
        0x8000000000000001ull, 0x0010000000000000ull, 0x7FEFFFFFFFFFFFFFull,
        0x43E0000000000000ull, 0xC3E0000000000000ull, 0x43F0000000000000ull,
        0x41E0000000000000ull, 0xC1E0000000000000ull, 0xC00921FB54442D18ull
    };
    static const u32 fp32[] = {
        0u, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x3F000000u, 0xBF000000u,
        0x3FC00000u, 0x40400000u, 0x7F800000u, 0xFF800000u, 0x7FC00001u,
        0x7FA00002u, 0xFFC00003u, 0x00000001u, 0x80000001u, 0x00800000u,
        0x7F7FFFFFu, 0xFF7FFFFFu, 0x7F000000u, 0xFF000000u, 0x7F400000u,
        0x4F000000u, 0xCF000000u, 0x4F800000u, 0x5F000000u, 0xDF000000u,
        0xC0490FDBu
    };
    for (int i = 0; i < 32; ++i) {
        for (int h = 0; h < 2; ++h) {
            const u64 pick = spec.is_fpedge ? (rng() % 5) : (rng() % 4);
            if (pick == 0 || (spec.is_fpedge && pick == 2)) {
                st.v[i][h] = fp64[rng() % std::size(fp64)];
            } else if (pick == 1 || (spec.is_fpedge && pick == 3)) {
                st.v[i][h] = (u64{fp32[rng() % std::size(fp32)]} << 32) | fp32[rng() % std::size(fp32)];
            } else {
                st.v[i][h] = rng();
            }
        }
    }
    st.nzcv = static_cast<u32>(rng() % 16) << 28;
    st.fpcr = (rng() & 1) ? 0x01000000u : 0u;  // Test BOTH FPCR=0 and FPCR=FZ (TOTK)!
    st.core_index = static_cast<u32>(rng() % 4);
    st.tpidrro = kMTls;
    st.excl_addr = ~u64{0};
    st.write_track_map = reinterpret_cast<u64>(mem.write_track.data());
    st.wt_l2_offset = kWriteTrackL2;
    st.wt_l1_offset = kWriteTrackL1;
    st.wt_pages = kPages;
    st.mark_page = &MassiveMarkPage;
    st.fast_svc = &MassiveFastSvc;
    st.nan_fixup = &MassiveNanFixup;
    st.mem_fallback = reinterpret_cast<u64>(&MassiveMemFallback);
    st.crc32_ieee_table = NxCpu::Aot::AotCrc32IeeeTable();
    st.hle_math_table = NxCpu::Aot::AotHleMathTable();
    NxCpu::Aot::UsePrivateReservations(st);
}

// ---- Program generators for the 5 modes --------------------------------------------------------

bool TouchesReservedReg(u32 inst) {
    // Avoid clobbering SP (31), X30 (LR), X29 (FP), X19/X20 (loop counters) in random bodies
    const u32 rd = inst & 0x1Fu;
    const u32 rn = (inst >> 5) & 0x1Fu;
    const u32 rt2 = (inst >> 10) & 0x1Fu;
    // Any load/store using SP (rn == 31) with writeback or stack pops that clobber X30
    if (rd == 30 || rd == 29 || rd == 19 || rd == 20 || rd == 31) return true;
    if (rn == 31) return true;
    if (rt2 == 30 || rt2 == 29) return true;
    return false;
}

u32 PickSafeInst(std::mt19937_64& rng, const std::vector<u32>& alu_fp_pool, const std::vector<u32>& mem_pool) {
    const std::vector<u32>& pool = (!alu_fp_pool.empty() && ((rng() % 12) != 0 || mem_pool.empty())) ? alu_fp_pool : mem_pool;
    if (!pool.empty()) {
        for (int tries = 0; tries < 8; ++tries) {
            const u32 inst = pool[rng() % pool.size()];
            if (!TouchesReservedReg(inst)) return inst;
        }
    }
    const std::vector<PatInfo>& pats = SafePatterns();
    const PatInfo& p = pats[rng() % pats.size()];
    u32 inst = (static_cast<u32>(rng()) & ~p.mask) | p.expected;
    if ((inst & 0x1Fu) >= 19) inst = (inst & ~0x1Fu) | (static_cast<u32>(rng() % 16));
    return inst;
}

ProgramSpec GenStructured(std::mt19937_64& rng, const std::vector<u32>& alu_fp_pool, const std::vector<u32>& mem_pool) {
    ProgramSpec spec;
    spec.mode = "structured";
    spec.entry_pc = kMCodeBase;
    std::vector<u32> w;
    // Prologue: save FP/LR, set bounded loop counter in W19 = 1..8
    w.push_back(kStpFpLrPre);
    const u32 trips = 1 + static_cast<u32>(rng() % 8);
    w.push_back(EncMovz32(19, trips));
    // Pre-loop setup (2..6 insts)
    const int pre = 2 + static_cast<int>(rng() % 5);
    for (int i = 0; i < pre; ++i) w.push_back(PickSafeInst(rng, alu_fp_pool, mem_pool));
    // Loop header (real back-edge!)
    const size_t loop_hdr = w.size();
    const int body = 6 + static_cast<int>(rng() % 14);
    const int br_at = (body >= 8 && (rng() & 1)) ? (2 + static_cast<int>(rng() % (body - 5))) : -1;
    const int br_skip = 2 + static_cast<int>(rng() % 3);
    for (int i = 0; i < body; ++i) {
        if (i == br_at) {
            const u64 here = kMCodeBase + 4 * w.size();
            const u64 dst = here + 4 * br_skip;
            const u32 kind = static_cast<u32>(rng() % 3);
            if (kind == 0) w.push_back(EncBCond(here, dst, static_cast<u32>(rng() % 14)));
            else if (kind == 1) w.push_back(EncCbz64(here, dst, static_cast<u32>(rng() % 16)));
            else w.push_back(EncCbnz64(here, dst, static_cast<u32>(rng() % 16)));
            continue;
        }
        w.push_back(PickSafeInst(rng, alu_fp_pool, mem_pool));
    }
    // Loop latch: subs w19, w19, #1; b.ne loop_hdr
    w.push_back(EncSubs32Imm(19, 19, 1));
    const u64 b_pc = kMCodeBase + 4 * w.size();
    w.push_back(EncBCond(b_pc, kMCodeBase + 4 * loop_hdr, 1 /*NE*/));
    // Post-loop tail (2..6 insts) + epilogue
    const int post = 2 + static_cast<int>(rng() % 5);
    for (int i = 0; i < post; ++i) w.push_back(PickSafeInst(rng, alu_fp_pool, mem_pool));
    w.push_back(kLdpFpLrPost);
    w.push_back(kRet);
    spec.code_chunks.push_back({kMCodeBase, std::move(w)});
    return spec;
}

ProgramSpec GenCalls(std::mt19937_64& rng, const std::vector<u32>& alu_fp_pool, const std::vector<u32>& mem_pool) {
    ProgramSpec spec;
    spec.mode = "calls";
    const u64 fn0 = kMCodeBase;
    const u64 fn1 = kMCodeBase + 0x400;
    const u64 fn2 = kMCodeBase + 0x800;
    const u64 fn3 = kMCodeBase + 0xC00;
    spec.entry_pc = fn0;
    spec.extra_pcs = {fn1, fn2, fn3};

    // Half of the direct calls go through an import stub that loads the address of the function
    const u64 stubs = kMCodeBase + 0x1000;
    const u64 pointers = kMDriver + 0x2000;
    std::vector<u8> table;
    const auto call = [&](std::vector<u32>& code, u64 fn, u64 target) {
        const u64 pc = fn + 4 * code.size();
        if (rng() & 1) {
            code.push_back(EncBl(pc, target));
            return;
        }
        const u32 off = static_cast<u32>(table.size());
        const u64 stub = stubs + 2 * off;
        table.resize(off + 8);
        std::memcpy(table.data() + off, &target, 8);
        spec.code_chunks.push_back({stub, {EncAdrp(stub, pointers, 16), 0xF9400211u | (off / 8) << 10,   // ldr x17, [x16, #off]
                                           0x91000210u | off << 10, 0xD61F0220u}});                      // add x16, x16, #off; br x17
        spec.extra_pcs.push_back(stub);
        code.push_back(EncBl(pc, stub));
    };

    // Callee 1: leaf modifying X0, X8, X9, X10, NZCV, returning via RET
    std::vector<u32> c1;
    const int n1 = 6 + static_cast<int>(rng() % 14);
    for (int i = 0; i < n1; ++i) {
        u32 inst = PickSafeInst(rng, alu_fp_pool, mem_pool);
        const u32 rd = inst & 0x1Fu;
        if (rd == 30 || rd == 31 || (rd >= 19 && rd <= 29)) inst = (inst & ~0x1Fu) | (static_cast<u32>(rng() % 16));
        c1.push_back(inst);
    }
    c1.push_back(EncAdd64Reg(0, 0, 8));
    c1.push_back(EncEor64Reg(8, 8, 9));
    static constexpr u32 returns[] = {kRet, 0xD65F0BFFu, 0xD65F0FFFu};  // RET, RETAA, RETAB
    if (rng() & 1) c1.insert(c1.begin(), 0xD503237Fu);                  // pacibsp
    c1.push_back(returns[rng() % 3]);

    // Callee 2: calls Callee 1 via BL, or tail-calls Callee 1 via B!
    std::vector<u32> c2;
    const bool tail = (rng() & 1) != 0;
    if (tail) {
        c2.push_back(EncAdd64Imm(8, 8, 7));
        c2.push_back(EncAdd64Imm(0, 0, 3));
        c2.push_back(EncB(fn2 + 4 * c2.size(), fn1));
    } else {
        c2.push_back(kStpFpLrPre);
        c2.push_back(EncAdd64Imm(8, 8, 13));
        call(c2, fn2, fn1);
        c2.push_back(EncAdd64Reg(0, 0, 8));
        c2.push_back(kLdpFpLrPost);
        c2.push_back(returns[rng() % 3]);
    }

    // Callee 3: bounded self-recursion (depth in X19 = 1..4) — exercises use_self_entry + call_liveness!
    std::vector<u32> c3;
    c3.push_back(EncCbz64(fn3, fn3 + 4 * 8, 19));  // cbz x19, base_case
    c3.push_back(kStpFpLrPre);
    c3.push_back(EncSubs64Imm(19, 19, 1));
    c3.push_back(EncAdd64Imm(8, 8, 1));
    call(c3, fn3, fn3);
    c3.push_back(EncAdd64Reg(0, 0, 8));
    c3.push_back(kLdpFpLrPost);
    c3.push_back(kRet);
    // base_case (offset +32):
    c3.push_back(EncAdd64Imm(0, 0, 11));
    c3.push_back(kRet);

    // Caller (fn0): exercises local pins (X8, X9, X10) across loop + BL + BLR + self-recursive callee
    std::vector<u32> c0;
    c0.push_back(kStpFpLrPre);
    c0.push_back(EncMovz32(20, 1 + static_cast<u32>(rng() % 4)));  // loop count
    const size_t loop_hdr = c0.size();
    c0.push_back(EncAdd64Imm(8, 8, 5));
    c0.push_back(EncAdd64Imm(9, 9, 3));
    call(c0, fn0, fn1);
    // Indirect call BLR X16 -> fn2
    EmitMovImm64(c0, 16, fn2);
    c0.push_back(EncBlr(16));
    // Call self-recursive fn3 with bounded depth
    c0.push_back(EncMovz32(19, 1 + static_cast<u32>(rng() % 4)));
    call(c0, fn0, fn3);
    // Mix X8, X9, X0
    c0.push_back(EncAdd64Reg(0, 0, 8));
    c0.push_back(EncEor64Reg(0, 0, 9));
    c0.push_back(EncSubs32Imm(20, 20, 1));
    c0.push_back(EncBCond(fn0 + 4 * c0.size(), fn0 + 4 * loop_hdr, 1 /*NE*/));
    c0.push_back(kLdpFpLrPost);
    c0.push_back(kRet);

    spec.code_chunks.push_back({fn0, std::move(c0)});
    spec.code_chunks.push_back({fn1, std::move(c1)});
    spec.code_chunks.push_back({fn2, std::move(c2)});
    spec.code_chunks.push_back({fn3, std::move(c3)});
    if (!table.empty()) spec.byte_chunks.push_back({pointers, std::move(table)});
    return spec;
}

// An ARMv8.1 atomic or LDAPR at [rn], with data in X6...X15. Pairs need an aligned address.
u32 RandomAtomic(std::mt19937_64& rng, u32 rn, bool aligned) {
    const u32 size = rng() % 4, order = rng() % 4, rs = 6 + rng() % 10, rt = rng() % 8 ? 6 + rng() % 10 : 31;
    const u32 cas = (order & 1) << 22 | (order >> 1) << 15 | rn << 5;
    const u32 kind = rng() % (aligned ? 12 : 11);
    if (kind < 9) return 0x38200000u | size << 30 | order << 22 | rs << 16 | kind << 12 | rn << 5 | rt;
    if (kind == 9) return 0x08A07C00u | size << 30 | cas | rs << 16 | rt;
    if (kind == 10) return 0x38BFC000u | size << 30 | rn << 5 | rt;
    return 0x08207C00u | (size & 1) << 30 | cas | (rs & ~1u) << 16 | (6 + 2 * (rng() % 5));
}

ProgramSpec GenMemory(std::mt19937_64& rng, bool test_unmapped_writes) {
    ProgramSpec spec;
    spec.mode = "memory";
    spec.entry_pc = kMCodeBase;
    spec.has_hole = true;
    spec.allow_unmapped = test_unmapped_writes;

    // Targeted cross-page, pair, vector, exclusive, and hole/unmapped loads & stores
    static const u32 mem_ops[] = {
        0xF9400008u, // ldr x8, [x0]
        0xF9000009u, // str x9, [x0]
        0xB940002Au, // ldr w10, [x1]
        0xB900002Bu, // str w11, [x1]
        0x3940004Cu, // ldrb w12, [x2]
        0x3900004Du, // strb w13, [x2]
        0x7940006Eu, // ldrh w14, [x3]
        0x7900006Fu, // strh w15, [x3]
        0xA9402868u, // ldp x8, x10, [x3]
        0xA9002C69u, // stp x9, x11, [x3]
        0x3DC00000u, // ldr q0, [x0]
        0x3D800001u, // str q1, [x0]
        0x3DC00062u, // ldr q2, [x3]
        0x3D800063u, // str q3, [x3]
        0xAD400864u, // ldp q4, q2, [x3]
        0xAD000C65u, // stp q5, q3, [x3]
        0xF8008469u, // str x9, [x3], #8
        0xF8408408u, // ldr x8, [x0], #8
        0xF81F8C6Au, // str x10, [x3, #-8]!
    };
    std::vector<u32> w;
    // Set NZCV via SUBS before stores to ensure WriteTrack never clobbers live flags!
    w.push_back(EncSubs64Imm(10, 8, 1));
    const int n = 8 + static_cast<int>(rng() % 20);
    const bool excl64 = (rng() & 1) != 0;
    for (int i = 0; i < n; ++i) {
        u32 op = mem_ops[rng() % std::size(mem_ops)];
        if (i == 2 && (rng() % 3 == 0)) {
            // Matched-size LDXR + STXR pair (including occasional LDXR x15, [x15] aliasing test!)
            if (rng() % 4 == 0) {
                w.push_back(0xAA0303EFu); // mov x15, x3
                w.push_back(0xC85F7DEFu); // ldxr x15, [x15]  (tests va==d register aliasing!)
                w.push_back(0xC80C7C69u); // stxr w12, x9, [x3]
            } else if (excl64) {
                w.push_back(0xC85F7C68u); // ldxr x8, [x3]
                w.push_back(0xC80C7C69u); // stxr w12, x9, [x3]
            } else {
                w.push_back(0x885F7C68u); // ldxr w8, [x3]
                w.push_back(0x880C7C69u); // stxr w12, w9, [x3]
            }
            continue;
        }
        if (rng() % 8 == 0) {
            w.push_back(RandomAtomic(rng, 3, false));
            continue;
        }
        if (test_unmapped_writes && (i == 3) && (rng() % 2 == 0)) {
            // Explicit write/read via X4 (which MakeRandomState populates with unmapped/high addresses!)
            op = (rng() & 1) ? 0xF9000089u /*str x9, [x4]*/ : 0xF9400089u /*ldr x9, [x4]*/;
        }
        w.push_back(op);
    }
    // Check live flags after stores with conditional branch
    const u64 bpc = kMCodeBase + 4 * w.size();
    w.push_back(EncBCond(bpc, bpc + 8, 0 /*EQ*/));
    w.push_back(EncAdd64Imm(0, 0, 1));
    w.push_back(kRet);
    spec.code_chunks.push_back({kMCodeBase, std::move(w)});
    return spec;
}

// Integers copied in pairs share a vector register: selects, tests and stores of one half
ProgramSpec GenPairs(std::mt19937_64& rng) {
    ProgramSpec spec;
    spec.mode = "pairs";
    spec.entry_pc = kMCodeBase;
    std::vector<u32> w;
    const u32 pairs = 1 + rng() % 4;
    const bool descending = (rng() & 1) != 0;
    const auto pair = [&](u32 k) {
        const u32 low = 8 + 2 * k;
        return descending ? std::pair<u32, u32>{low + 1, low} : std::pair<u32, u32>{low, low + 1};
    };
    const auto copy = [&](u32 k) {
        const auto [a, b] = pair(k);
        const u32 at = (rng() % 8) << 16 | b << 10 | a;  // 16 bytes apart
        w.push_back(0xA9400000u | at | 0u << 5);  // ldp a, b, [x0, #]
        w.push_back(0xA9000000u | at | 1u << 5);  // stp a, b, [x1, #]
    };
    const auto reg = [&]() -> u32 { return rng() % 3 ? 8 + rng() % (2 * pairs) : 3 + rng() % 5; };
    w.push_back(EncMovz32(2, 1 + rng() % 3));
    const size_t loop = w.size();
    for (u32 k = 0; k < pairs; ++k) copy(k);
    w.push_back(EncSub64Imm(2, 2, 1));
    w.push_back(EncCbnz64(kMCodeBase + 4 * w.size(), kMCodeBase + 4 * loop, 2));
    const int n = 4 + static_cast<int>(rng() % 20);
    for (int i = 0; i < n; ++i) {
        const u32 wide = static_cast<u32>(rng() & 1) << 31, size = wide ? 3u : 2u;
        const u32 d = reg(), a = reg(), b = reg(), cond = rng() % 14, slot = rng() % 16;
        switch (rng() % 12) {
        case 0: case 1:
            w.push_back((wide ? 0xEB00001Fu : 0x6B00001Fu) | b << 16 | a << 5);  // cmp a, b
            w.push_back(0x1A800000u | wide | b << 16 | cond << 12 | a << 5 | d);
            break;
        case 2: case 3: w.push_back(0x1A800000u | wide | b << 16 | cond << 12 | a << 5 | d); break;
        case 4: w.push_back(0x7100001Fu | wide | (rng() % 16) << 10 | a << 5); break;  // cmp a, #
        case 5: w.push_back(EncMovz32(d, static_cast<u32>(rng() % 16))); break;
        case 6: case 7: w.push_back(0x39400000u | size << 30 | slot << 10 | 0u << 5 | d); break;  // ldr d, [x0, #]
        case 8: case 9: w.push_back(0x39000000u | size << 30 | slot << 10 | 1u << 5 | a); break;  // str a, [x1, #]
        case 10: w.push_back(0x0B000000u | wide | b << 16 | a << 5 | d); break;  // add
        default: copy(rng() % pairs); break;
        }
        if (rng() % 8 == 0) {  // another block
            const u64 pc = kMCodeBase + 4 * w.size();
            w.push_back(EncBCond(pc, pc + 8, cond));
            w.push_back(EncMovz32(reg(), static_cast<u32>(rng() % 16)));
        }
    }
    w.push_back(kRet);
    spec.code_chunks.push_back({kMCodeBase, std::move(w)});
    return spec;
}

ProgramSpec GenHle(std::mt19937_64& rng) {
    ProgramSpec spec;
    spec.mode = "hle";
    spec.entry_pc = kMCodeBase;
    spec.aapcs_only = true;
    spec.require_hle = true;
    if (rng() & 1) {
        spec.is_hle_memcpy = true;
        spec.code_chunks.push_back({kMCodeBase, kHleMemcpyFn});
    } else {
        spec.is_hle_memset = true;
        spec.code_chunks.push_back({kMCodeBase, kHleMemsetFn});
    }
    return spec;
}

ProgramSpec GenReal(std::mt19937_64& rng, const std::vector<u64>& real_func_pcs) {
    ProgramSpec spec;
    spec.mode = "real";
    spec.is_real = true;
    spec.entry_pc = real_func_pcs[rng() % real_func_pcs.size()];
    return spec;
}

// Mode 6: High register pressure + ADRP page_base_reg + EvictGpr (UDIV/SDIV/UMULH/LSLV/STXR/CNTPCT/SVC)
//         + adjacent LDP/STP pairs + FpCold + Spill interactions inside a counted loop!
ProgramSpec GenStress(std::mt19937_64& rng) {
    ProgramSpec spec;
    spec.mode = "stress";
    spec.entry_pc = kMCodeBase;
    std::vector<u32> w;
    w.push_back(kStpFpLrPre);
    w.push_back(EncMovz32(19, 1 + static_cast<u32>(rng() % 5)));  // loop trips

    const u64 data_pg = kMDataBase + 0x2000ull + 0x1000ull * (rng() % 8);
    const size_t loop_hdr = w.size();
    // ADRP x9, data_pg -> activates page_base_val optimization across multiple [x9 + off] ops!
    w.push_back(EncAdrp(kMCodeBase + 4 * w.size(), data_pg, 9));
    // Adjacent LDP/STP pairs from [x9] and [x21] -> triggers ldp_pair, stp_pair, mem64_to_xmm_gpr, direct_pin_q
    w.push_back(0xA9400D22u);  // ldp x2, x3, [x9, #0]
    w.push_back(0xA9411524u);  // ldp x4, x5, [x9, #16]
    w.push_back(0xAD411526u);  // ldp q6, q5, [x9, #32]
    w.push_back(0xA94022A7u);  // ldp x7, x8, [x21, #0]
    w.push_back(0xA9412EAau);  // ldp x10, x11, [x21, #16]

    // Random sequence of EvictGpr / Spill / FpCold / fast-SVC triggers while 10+ regs + page_base_reg are live!
    static const u32 stress_ops[] = {
        0x9AC3084Cu,  // udiv x12, x2, x3         (EvictGpr 0 & 2)
        0x9AC50C8Du,  // sdiv x13, x4, x5         (EvictGpr 0 & 2)
        0x9BC77CCEu,  // umulh x14, x6, x7        (EvictGpr 0 & 2)
        0x9B487D6Fu,  // smulh x15, x11, x8       (EvictGpr 0 & 2)
        0x9AC3204Cu,  // lslv x12, x2, x3         (EvictGpr 1)
        0x9AC5248Du,  // lsrv x13, x4, x5         (EvictGpr 1)
        0x9AC728AEu,  // asrv x14, x5, x7         (EvictGpr 1)
        0x9AC82CEFu,  // rorv x15, x7, x8         (EvictGpr 1)
        0xD53BE02Cu,  // mrs x12, cntpct_el0      (EvictGpr 0 + LiveVolatile)
        0xD4000201u,  // svc #0x10                (GetCurrentProcessorNumber inline)
        0xD40003C1u,  // svc #0x1E                (GetSystemTick inline + LiveVolatile)
        0x4EA5FC64u,  // frsqrts v4.4s, v3.4s, v5.4s (FpCold)
        0x4E25F4C4u,  // fmax v4.4s, v6.4s, v5.4s    (FpCold)
        0x4EA5F4C4u,  // fmin v4.4s, v6.4s, v5.4s    (FpCold)
        0x1E3800A0u,  // fcvtzs w0, s5               (FpCold)
        0x9E6000A1u,  // fcvtns x1, d5               (FpCold)
        0x8B02006Eu,  // add x14, x3, x2
        0xCB0400AFu,  // sub x15, x5, x4
        0x9B07210Cu,  // madd x12, x8, x7, x8
        0x1E212800u,  // fadd s0, s0, s1
        0x1E224020u,  // fcvt d0, s1? no: 0x1E22C020 = fcvt d0, s1
        0x1E26000Au,  // fmov w10, s0
        0x9E66000Bu,  // fmov x11, d0
    };
    const int nops = 6 + static_cast<int>(rng() % 7);
    for (int k = 0; k < nops; ++k) {
        if ((rng() % 6) == 0) {
            // Matched LDXR/STXR on [x21] (EvictGpr 0 + exclusive fallback)
            if (rng() & 1) {
                w.push_back(RandomAtomic(rng, 21, true));
            } else if (rng() & 1) {
                w.push_back(0xC85F7EA6u);  // ldxr x6, [x21]
                w.push_back(0xC80C7EA7u);  // stxr w12, x7, [x21]
            } else {
                w.push_back(0x885F7EA6u);  // ldxr w6, [x21]
                w.push_back(0x880C7EA7u);  // stxr w12, w7, [x21]
            }
            continue;
        }
        u32 op = stress_ops[rng() % std::size(stress_ops)];
        if (op == 0x1E224020u) op = 0x1E22C020u;  // fcvt d0, s1
        w.push_back(op);
    }

    // Re-use the SAME ADRP page base [x9] AFTER EvictGpr/Spill/SVC/FpCold (catches page_base_reg corruption!)
    w.push_back(0xAD421124u);  // ldp q4, q4? no: rt1=4, rt2=4 -> use rt1=7, rt2=4: 0xAD421127
    w.back() = 0xAD421127u;    // ldp q7, q4, [x9, #64]
    w.push_back(0xA9033AAEu);  // stp x14, x14 -> rt1=14, rt2=15: 0xA9033EAeu = stp x14, x15, [x21, #48]
    w.back() = 0xA9033EAEu;    // stp x14, x15, [x21, #48]
    w.push_back(0xA904312Cu);  // stp x12, x12 -> rt1=12, rt2=13: 0xA904352Cu = stp x12, x13, [x9, #64]
    w.back() = 0xA904352Cu;    // stp x12, x13, [x9, #64] (writes to ADRP page -> write_track check!)
    w.push_back(0x8B0C0000u);  // add x0, x0, x12
    w.push_back(0xCA0D0000u);  // eor x0, x0, x13
    w.push_back(0x8B0E0021u);  // add x1, x1, x14
    w.push_back(0xCA0F0021u);  // eor x1, x1, x15

    w.push_back(EncSubs32Imm(19, 19, 1));
    w.push_back(EncBCond(kMCodeBase + 4 * w.size(), kMCodeBase + 4 * loop_hdr, 1 /*NE*/));
    w.push_back(kLdpFpLrPost);
    w.push_back(kRet);
    spec.code_chunks.push_back({kMCodeBase, std::move(w)});
    return spec;
}

// Mode 7: Curated adversarial FP / Fixed-point / Rare SIMD / Crypto edge-case arsenal!
ProgramSpec GenFpEdge(std::mt19937_64& rng) {
    ProgramSpec spec;
    spec.mode = "fpedge";
    spec.is_fpedge = true;
    spec.entry_pc = kMCodeBase;

    static const u32 fp_edge_pool[] = {
        // Recip / RSqrt estimates & fused steps (scalar + vector 32/64)
        0x5EA1D820u,  // frecpe s0, s1
        0x5EE1D842u,  // frsqrte s2, s2
        0x7EE1D863u,  // frsqrte d3, d3
        0x0EA1D820u,  // frecpe v0.2s, v1.2s
        0x4EA1D820u,  // frecpe v0.4s, v1.4s
        0x2EA1D842u,  // frsqrte v2.2s, v2.2s
        0x6EA1D842u,  // frsqrte v2.4s, v2.4s
        0x5E22FC20u,  // frecps s0, s1, s2
        0x5E62FC20u,  // frecps d0, d1, d2
        0x5EA2FC20u,  // frsqrts s0, s1, s2
        0x0E22FC20u,  // frecps v0.2s, v1.2s, v2.2s
        0x4E22FC20u,  // frecps v0.4s, v1.4s, v2.4s
        0x4E62FC20u,  // frecps v0.2d, v1.2d, v2.2d
        0x0EA2FC20u,  // frsqrts v0.2s, v1.2s, v2.2s
        0x4EA2FC20u,  // frsqrts v0.4s, v1.4s, v2.4s
        // FMIN / FMAX / FMINNM / FMAXNM (scalar + vector 32/64)
        0x1E224820u,  // fmax s0, s1, s2
        0x1E225820u,  // fmin s0, s1, s2
        0x1E226820u,  // fmaxnm s0, s1, s2
        0x1E227820u,  // fminnm s0, s1, s2
        0x1E624820u,  // fmax d0, d1, d2
        0x1E625820u,  // fmin d0, d1, d2
        0x1E626820u,  // fmaxnm d0, d1, d2
        0x1E627820u,  // fminnm d0, d1, d2
        0x4E22F420u,  // fmax v0.4s, v1.4s, v2.4s
        0x4EA2F420u,  // fmin v0.4s, v1.4s, v2.4s
        0x4E22C420u,  // fmaxnm v0.4s, v1.4s, v2.4s
        0x4EA2C420u,  // fminnm v0.4s, v1.4s, v2.4s
        0x4E62F420u,  // fmax v0.2d, v1.2d, v2.2d
        0x4EE2F420u,  // fmin v0.2d, v1.2d, v2.2d
        0x4E62C420u,  // fmaxnm v0.2d, v1.2d, v2.2d
        0x4EE2C420u,  // fminnm v0.2d, v1.2d, v2.2d
        // FRINT* (N, P, M, Z, A, X) scalar + vector
        0x1E244020u,  // frintn s0, s1
        0x1E24C020u,  // frintp s0, s1
        0x1E254020u,  // frintm s0, s1
        0x1E25C020u,  // frintz s0, s1
        0x1E264020u,  // frinta s0, s1
        0x1E274020u,  // frintx s0, s1
        0x1E644020u,  // frintn d0, d1
        0x1E654020u,  // frintm d0, d1
        0x1E664020u,  // frinta d0, d1
        0x4E218820u,  // frintn v0.4s, v1.4s
        0x4E219820u,  // frintm v0.4s, v1.4s
        0x4EA18820u,  // frintp v0.4s, v1.4s
        0x4EA19820u,  // frintz v0.4s, v1.4s
        0x6E218820u,  // frinta v0.4s, v1.4s
        0x4E618820u,  // frintn v0.2d, v1.2d
        // FP -> Int / Fixed conversions (all rounding modes, signed/unsigned, 32/64, fbits)
        0x1E380020u,  // fcvtzs w0, s1
        0x1E390021u,  // fcvtzu w1, s1
        0x9E380022u,  // fcvtzs x2, s1
        0x9E390023u,  // fcvtzu x3, s1
        0x1E780024u,  // fcvtzs w4, d1
        0x1E790025u,  // fcvtzu w5, d1
        0x9E780026u,  // fcvtzs x6, d1
        0x9E790027u,  // fcvtzu x7, d1
        0x1E200020u,  // fcvtns w0, s1
        0x1E210021u,  // fcvtnu w1, s1
        0x1E280022u,  // fcvtps w2, s1
        0x1E290023u,  // fcvtpu w3, s1
        0x1E300024u,  // fcvtms w4, s1
        0x1E310025u,  // fcvtmu w5, s1
        0x1E240026u,  // fcvtas w6, s1
        0x1E250027u,  // fcvtau w7, s1
        0x9E600028u,  // fcvtns x8, d1
        0x9E640029u,  // fcvtas x9, d1
        0x1E18E020u,  // fcvtzs w0, s1, #8 (fixed-point fbits=8!)
        0x1E19C021u,  // fcvtzu w1, s1, #16
        0x9E58E022u,  // fcvtzs x2, d1, #8
        0x9E59A023u,  // fcvtzu x3, d1, #24
        0x4EA1B820u,  // fcvtzs v0.4s, v1.4s
        0x6EA1B823u,  // fcvtzu v3.4s, v1.4s
        0x4E21A824u,  // fcvtns v4.4s, v1.4s
        0x4EA1A825u,  // fcvtps v5.4s, v1.4s
        0x4E21B826u,  // fcvtms v6.4s, v1.4s
        0x6E21A827u,  // fcvtas v7.4s, v1.4s
        // Int/Fixed -> FP + FCVT S<->D + FMOV GPR<->FPR (tests vmovd/vmovq zero-extension!)
        0x1E220000u,  // scvtf s0, w0
        0x1E230021u,  // ucvtf s1, w1
        0x9E220042u,  // scvtf s2, x2
        0x9E230063u,  // ucvtf s3, x3
        0x1E620084u,  // scvtf d4, w4
        0x1E6300A5u,  // ucvtf d5, w5
        0x9E6200C6u,  // scvtf d6, x6
        0x9E6300E7u,  // ucvtf d7, x7
        0x1E02E000u,  // scvtf s0, w0, #8
        0x9E43C021u,  // ucvtf d1, x1, #16
        0x4E21D820u,  // scvtf v0.4s, v1.4s
        0x6E21D842u,  // ucvtf v2.4s, v2.4s
        0x1E624020u,  // fcvt s0, d1  (FPDoubleToSingle)
        0x1E22C021u,  // fcvt d1, s1  (FPSingleToDouble)
        0x1E260000u,  // fmov w0, s0
        0x9E660021u,  // fmov x1, d1
        // Core FP arith + FMA + sqrt + compare + fcsel
        0x1E222820u,  // fadd s0, s1, s2
        0x1E223820u,  // fsub s0, s1, s2
        0x1E220820u,  // fmul s0, s1, s2
        0x1E221820u,  // fdiv s0, s1, s2
        0x1E21C020u,  // fsqrt s0, s1
        0x1E622820u,  // fadd d0, d1, d2
        0x1E621820u,  // fdiv d0, d1, d2
        0x1E61C020u,  // fsqrt d0, d1
        0x1F020C20u,  // fmadd s0, s1, s2, s3
        0x1F028C20u,  // fmsub s0, s1, s2, s3
        0x1F220C20u,  // fnmadd s0, s1, s2, s3
        0x1F228C20u,  // fnmsub s0, s1, s2, s3
        0x1F420C20u,  // fmadd d0, d1, d2, d3
        0x1F428C20u,  // fmsub d0, d1, d2, d3
        0x4E22D420u,  // fadd v0.4s, v1.4s, v2.4s
        0x4E22DC20u,  // fmul v0.4s, v1.4s, v2.4s
        0x4E22CC20u,  // fmla v0.4s, v1.4s, v2.4s
        0x4EA2CC20u,  // fmls v0.4s, v1.4s, v2.4s
        0x1E222020u,  // fcmp s1, s2
        0x1E622020u,  // fcmp d1, d2
        0x1E220C20u,  // fcsel s0, s1, s2, eq
        // Rare SIMD: TBL/TBX, RBIT, CNT, CLZ, USHL, SSHL, SQXTN/SQXTUN/SQADD, TRN/ZIP/UZP, REV16/REV
        0x4E040020u,  // tbl v0.16b, {v1.16b}, v4.16b
        0x4E042020u,  // tbl v0.16b, {v1.16b, v2.16b}, v4.16b
        0x4E054020u,  // tbl v0.16b, {v1.16b, v2.16b, v3.16b}, v5.16b
        0x4E056020u,  // tbl v0.16b, {v1.16b..v4.16b}, v5.16b
        0x4E041020u,  // tbx v0.16b, {v1.16b}, v4.16b
        0x4E043020u,  // tbx v0.16b, {v1.16b, v2.16b}, v4.16b
        0x6E605820u,  // rbit v0.16b, v1.16b
        0x4E205820u,  // cnt v0.16b, v1.16b
        0x6EA04820u,  // clz v0.4s, v1.4s
        0x6EA24420u,  // ushl v0.4s, v1.4s, v2.4s
        0x4EA24420u,  // sshl v0.4s, v1.4s, v2.4s
        0x0E214820u,  // sqxtn v0.8b, v1.8h
        0x0E614820u,  // sqxtn v0.4h, v1.4s
        0x0E212820u,  // xtn v0.8b, v1.8h
        0x0E612820u,  // xtn v0.4h, v1.4s
        0x0EA12820u,  // xtn v0.2s, v1.2d
        0x4EA12820u,  // xtn2 v0.4s, v1.2d
        0x2E212820u,  // sqxtun v0.8b, v1.8h
        0x2E612820u,  // sqxtun v0.4h, v1.4s
        0x4E620C20u,  // sqadd v0.8h, v1.8h, v2.8h
        0x4E822820u,  // trn1 v0.4s, v1.4s, v2.4s
        0x4E826820u,  // trn2 v0.4s, v1.4s, v2.4s
        0x4E823820u,  // zip1 v0.4s, v1.4s, v2.4s
        0x4E821820u,  // uzp1 v0.4s, v1.4s, v2.4s
        0x4EB1B820u,  // addv s0, v1.4s
        0x0E22BC20u,  // addp v0.8b, v1.8b, v2.8b
        0x0E62BC20u,  // addp v0.4h, v1.4h, v2.4h
        0x0EA2BC20u,  // addp v0.2s, v1.2s, v2.2s
        0x5AC00400u,  // rev16 w0, w0
        0x5AC00821u,  // rev w1, w1
        0xDAC00C42u,  // rev x2, x2
        // AES (executed when CPU supports AES-NI)
        0x4E284820u,  // aese v0.16b, v1.16b
        0x4E285820u,  // aesd v0.16b, v1.16b
        0x4E286820u,  // aesmc v0.16b, v1.16b
        0x4E287820u,  // aesimc v0.16b, v1.16b
    };

    std::vector<u32> w;
    const int n = 8 + static_cast<int>(rng() % 14);
    for (int k = 0; k < n; ++k) {
        u32 op = fp_edge_pool[rng() % std::size(fp_edge_pool)];
        // Randomize destination register v0..v7 / x0..x7 on pure SIMD/FP ops occasionally to test aliasing!
        if ((rng() % 3) == 0 && (op & 0x1E000000u) == 0x0E000000u && (op & 0x00C00000u) != 0x00000000u) {
            op = (op & ~0x1Fu) | static_cast<u32>(rng() % 8);
        }
        w.push_back(op);
        // Occasionally force GPR view immediately after FP op (tests vmovd/vmovq + zero-extension!)
        if ((rng() % 6) == 0) {
            w.push_back((rng() & 1) ? 0x1E260000u /*fmov w0, s0*/ : 0x9E660000u /*fmov x0, d0*/);
        }
    }
    w.push_back(kRet);
    spec.code_chunks.push_back({kMCodeBase, std::move(w)});
    return spec;
}

// Mode 8: Dense ARM64 switch jump tables (local_branch + O(1) RIP-rel jump table) + polymorphic BLR + live NZCV!
ProgramSpec GenCfg(std::mt19937_64& rng) {
    ProgramSpec spec;
    spec.mode = "cfg";
    spec.entry_pc = kMCodeBase;

    const bool use_switch = (rng() % 3) != 0;
    if (use_switch) {
        // Dense 8-case switch at kMCodeBase, byte offset table at kMCodeBase + 0x200 (same 4KB page as kMDriver!)
        const u64 tbl_va = kMCodeBase + 0x200ull;  // 0x7F000300
        const u64 cases_va = kMCodeBase + 0x40ull; // 0x7F000140 (8 cases x 12 bytes = 96 bytes -> 0x140..0x1A0)
        const u64 def_va = cases_va + 8 * 12;      // 0x7F0001A0
        const u64 merge_va = def_va + 12;          // 0x7F0001AC

        std::vector<u8> tbl(8);
        for (int i = 0; i < 8; ++i) tbl[i] = static_cast<u8>(i * 3);  // 3 insts (12 bytes) per case, shifted by lsl #2
        spec.byte_chunks.push_back({tbl_va, std::move(tbl)});

        std::vector<u32> w;
        w.push_back(0xF1001C1Fu);  // cmp x0, #7
        w.push_back(EncBCond(kMCodeBase + 4 * w.size(), def_va, 8 /*HI*/));
        w.push_back(EncAdrp(kMCodeBase + 4 * w.size(), tbl_va & ~0xFFFull, 1));
        w.push_back(EncAdd64Imm(1, 1, static_cast<u32>(tbl_va & 0xFFFu)));
        w.push_back(0x38606822u);  // ldrb w2, [x1, x0]
        w.push_back(EncAdr(kMCodeBase + 4 * w.size(), cases_va, 3));
        w.push_back(0x8B020863u);  // add x3, x3, x2, lsl #2
        w.push_back(EncBr(3));     // br x3  (resolved by ResolveLocalJumpTable!)
        while (kMCodeBase + 4 * w.size() < cases_va) w.push_back(kNop);

        for (int c = 0; c < 8; ++c) {
            const u32 imm = 10 + static_cast<u32>(rng() % 500);
            if (c & 1) {
                w.push_back(EncSubs64Imm(8, 8, imm));
                w.push_back(EncAdd64Imm(0, 0, imm + c));
            } else {
                w.push_back(EncAdd64Imm(8, 8, imm));
                w.push_back(0xEB08001Fu);  // cmp x0, x8 (sets NZCV live across merge!)
            }
            w.push_back(EncB(kMCodeBase + 4 * w.size(), merge_va));
        }
        // Default case at def_va:
        w.push_back(EncMovz64(0, 999));
        w.push_back(0xEB01001Fu);  // cmp x0, x1
        w.push_back(EncB(kMCodeBase + 4 * w.size(), merge_va));
        // Merge block: consumes NZCV from whichever switch arm ran!
        w.push_back(0x9A88B000u);  // csel x0, x0, x8, lt
        w.push_back(EncAdd64Reg(0, 0, 8));
        w.push_back(kRet);
        spec.code_chunks.push_back({kMCodeBase, std::move(w)});
        return spec;
    }

    // Polymorphic BLR loop alternating across 4 distinct callees (stresses BLR inline cache + dispatch table!)
    const u64 fn0 = kMCodeBase;
    const u64 fn1 = kMCodeBase + 0x400;
    const u64 fn2 = kMCodeBase + 0x500;
    const u64 fn3 = kMCodeBase + 0x600;
    const u64 fn4 = kMCodeBase + 0x700;
    spec.extra_pcs = {fn1, fn2, fn3, fn4};

    const u64 fns_va[4] = {fn1, fn2, fn3, fn4};
    for (int f = 0; f < 4; ++f) {
        std::vector<u32> c;
        c.push_back(EncAdd64Imm(0, 0, 17 * (f + 1)));
        c.push_back(EncAdd64Imm(8, 8, 31 * (f + 1)));
        c.push_back(0xEB08001Fu);  // cmp x0, x8
        c.push_back(kRet);
        spec.code_chunks.push_back({fns_va[f], std::move(c)});
    }
    std::vector<u32> c0;
    c0.push_back(kStpFpLrPre);
    c0.push_back(EncMovz32(19, 4 + static_cast<u32>(rng() % 5)));
    const size_t hdr = c0.size();
    // Pick callee dynamically: fn1 + ((x19 & 3) << 8)
    EmitMovImm64(c0, 16, fn1);
    c0.push_back(0x92400671u);  // and x17, x19, #3
    c0.push_back(0x8B112210u);  // add x16, x16, x17, lsl #8
    c0.push_back(EncBlr(16));   // polymorphic BLR (changes target every iteration!)
    c0.push_back(0x9A881000u);  // csel x0, x0, x8, ne  (uses callee's live NZCV!)
    c0.push_back(EncSubs32Imm(19, 19, 1));
    c0.push_back(EncBCond(fn0 + 4 * c0.size(), fn0 + 4 * hdr, 1 /*NE*/));
    c0.push_back(kLdpFpLrPost);
    c0.push_back(kRet);
    spec.code_chunks.push_back({fn0, std::move(c0)});
    return spec;
}

}  // namespace

int RunMassiveFuzz(const MassiveFuzzConfig& cfg,
                   const GuestMemory& image_mem,
                   const std::vector<u64>& real_func_pcs,
                   const std::vector<u32>& hot_inst_pool) {
    // Filter hot_inst_pool once into ALU/FP/SIMD vs load/store safe pools for high-yield structured/calls bodies
    std::vector<u32> alu_fp_pool;
    std::vector<u32> mem_pool;
    alu_fp_pool.reserve(hot_inst_pool.size());
    mem_pool.reserve(hot_inst_pool.size() / 2);
    for (u32 inst : hot_inst_pool.empty() ? RandomPool(cfg.seed) : hot_inst_pool) {
        if (!IsSafeNonBranchInst(inst)) continue;
        if (((inst >> 25) & 5u) == 4u) {
            // Skip unpaired LDXR/STXR from random synthetic pools to avoid ARMv8
            // CONSTRAINED UNPREDICTABLE mixed-size LDXR/STXR pairs (tested explicitly in memory/real modes).
            if ((inst & 0x3F000000u) == 0x08000000u) continue;
            mem_pool.push_back(inst);
        } else {
            alu_fp_pool.push_back(inst);
        }
    }

    int nthreads = cfg.threads;
    if (nthreads <= 0) {
        nthreads = static_cast<int>(std::thread::hardware_concurrency());
        if (nthreads <= 0) nthreads = 4;
        if (nthreads > 16) nthreads = 16;
    }

    const bool use_real = !real_func_pcs.empty() && (cfg.mode == "all" || cfg.mode == "real");
    std::vector<std::string> active_modes;
    if (cfg.mode == "all") {
        active_modes = {"structured", "calls", "memory", "hle", "stress", "fpedge", "cfg", "pairs"};
        if (use_real) active_modes.push_back("real");
    } else {
        active_modes.push_back(cfg.mode);
    }

#ifndef _WIN32
    // Prime Dynarmic's singleton POSIX SIGSEGV handler before installing GlobalFaultHandler so
    // AOT's handler sits on top of Dynarmic (matching production CpuInterface::CreateCpuCore).
    {
        MassiveDynEnv prime_env;
        Dynarmic::ExclusiveMonitor prime_mon{1};
        Dynarmic::A64::UserConfig pcfg;
        pcfg.callbacks = &prime_env;
        pcfg.global_monitor = &prime_mon;
        pcfg.code_cache_size = 32u * 1024 * 1024;
        Dynarmic::A64::Jit prime_jit{pcfg};
    }
#endif

    GlobalFaultHandler global_handler;
    u64 start_iter = 0;
    if (const char* s = std::getenv("C20_FUZZ_START_ITER"); s && *s) {
        start_iter = std::strtoull(s, nullptr, 0);
    }
    // C20_FUZZ_TRACE: save each program before it runs, to find the one that does not end
    const bool trace = std::getenv("C20_FUZZ_TRACE") != nullptr;
    WorkerStats stats;
    std::atomic<u64> next_prog{start_iter};
    std::atomic<bool> stop_flag{false};
    std::atomic<u64> transfers{0}, hand_overs{0};
    const std::chrono::steady_clock::time_point t_start = std::chrono::steady_clock::now();

    std::printf("massive fuzz: %s seed=%llu threads=%d states/prog=%d mode=%s fault_pages=%d unmapped_writes=%d count=%llu sec=%.0f alu_pool=%zu mem_pool=%zu real_funcs=%zu\n",
                cfg.tier ? cfg.hot ? "tier (hot)" : cfg.recomp ? "tier (recomp)" : "tier" : "backend", static_cast<unsigned long long>(cfg.seed),
                nthreads, cfg.states_per_prog, cfg.mode.c_str(), cfg.fault_pages ? 1 : 0,
                cfg.test_unmapped_writes ? 1 : 0, static_cast<unsigned long long>(cfg.count),
                cfg.seconds, alu_fp_pool.size(), mem_pool.size(), real_func_pcs.size());
    std::fflush(stdout);

    auto worker_fn = [&](int tid) {
        GuestMemory mem;
        if (!mem.Init() ||
            !mem.Commit(kMDataBase, kMDataSize) ||
            !mem.Commit(kMStackBase, kMStackSize) ||
            !mem.Commit(kMTls, 0x10000) ||
            !mem.Commit(kMDriver, 0x10000)) {
            std::fprintf(stderr, "worker %d: GuestMemory init failed\n", tid);
            return;
        }
        if (use_real) {
            if (!mem.Commit(kMMainBase, kMMainSize) || !mem.Commit(kMSdkBase, kMSdkSize)) {
                std::fprintf(stderr, "worker %d: real image commit failed\n", tid);
                return;
            }
            std::memcpy(mem.base + kMMainBase, image_mem.base + kMMainBase, kMMainSize);
            std::memcpy(mem.base + kMSdkBase, image_mem.base + kMSdkBase, kMSdkSize);
        }

        CodeArena arena;
        std::unique_ptr<Backend> be = MakeOwnBackend(arena, cfg.backend_opts);
        std::vector<u8> thunk;
        if (!NxCpu::Aot::Internal::EmitCheckedAccessThunk(thunk, &MassiveCheckedAccess)) {
            std::fprintf(stderr, "worker %d: no checked access thunk\n", tid);
            return;
        }
        const u8* const checked_access = arena.Place(thunk.data(), thunk.size());
        std::vector<u64> held_pages(kPages / 64), held_writes(kPages / 64);
        const size_t arena_mark = arena.Mark();
        std::unique_ptr<ProductionTier> tier;
        u64 tier_programs = 0;
        const auto new_tier = [&] {
            tier.reset();
            tier = std::make_unique<ProductionTier>(mem, ProductionTier::Options{.recomp = cfg.recomp, .hot = cfg.hot});
            if (use_real) {
                for (const Region& r : cfg.real_modules) tier->AddModule(r.base, r.size);
            }
            global_handler.MoveLast();
            tier_programs = 0;
            return tier->Ready();
        };
        const CodeReader read = [&](u64 pc) -> std::optional<u32> { return mem.Read32(pc); };

        MassiveDynEnv env;
        env.mem = &mem;
        env.real_images = use_real;
        Dynarmic::ExclusiveMonitor monitor{1};
        u64 tpidrro = kMTls, tpidr = 0;
        Dynarmic::A64::UserConfig dcfg;
        dcfg.callbacks = &env;
        dcfg.processor_id = 0;
        dcfg.global_monitor = &monitor;
        dcfg.tpidrro_el0 = &tpidrro;
        dcfg.tpidr_el0 = &tpidr;
        dcfg.dczid_el0 = 4;
        dcfg.ctr_el0 = 0x8444c004;
        dcfg.cntfrq_el0 = 19200000;
        dcfg.define_unpredictable_behaviour = true;
        dcfg.wall_clock_cntpct = true;
        dcfg.enable_cycle_counting = true;
        dcfg.code_cache_size = 32u * 1024 * 1024;
        dcfg.unsafe_optimizations = false;
        dcfg.optimizations &= ~Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
        dcfg.optimizations &= ~Dynarmic::OptimizationFlag::GetSetElimination;
        // Their jumps test neither the cycles nor a halt: a RET to itself would never end
        dcfg.optimizations &= ~(Dynarmic::OptimizationFlag::ReturnStackBuffer | Dynarmic::OptimizationFlag::FastDispatch);
        Dynarmic::A64::Jit jit{dcfg};
        env.jit = &jit;

        t_fctx.arena = &arena;
        t_fctx.membase = mem.base;

        std::vector<u8> data_init(kMDataSize), stack_init(kMStackSize);
        std::vector<u8> ref_data(kMDataSize), ref_stack(kMStackSize);
        std::fill(mem.write_track.begin(), mem.write_track.end(), u8{0});

        const NxCpu::Aot::CodeBlockReader read_table = [&](u64 va, void* dst, size_t n) -> bool {
            if (!env.IsCodeRange(va, n)) return false;
            std::memcpy(dst, mem.base + va, n);
            return true;
        };

        auto clear_wt_windows = [&]() {
            constexpr u64 d0 = kMDataBase >> 12;
            constexpr u64 s0 = kMStackBase >> 12;
            std::memset(mem.write_track.data() + d0, 0, kMDataSize / 4096);
            std::memset(mem.write_track.data() + s0, 0, kMStackSize / 4096);
            mem.write_track[kWriteTrackL2 + (d0 >> 9)] = 0;
            mem.write_track[kWriteTrackL2 + ((d0 + 63) >> 9)] = 0;
            mem.write_track[kWriteTrackL2 + (s0 >> 9)] = 0;
            mem.write_track[kWriteTrackL2 + ((s0 + 63) >> 9)] = 0;
            mem.write_track[kWriteTrackL1 + (d0 >> 18)] = 0;
            mem.write_track[kWriteTrackL1 + (s0 >> 18)] = 0;
        };

        std::map<std::string, u64> local_mode_execs;
        std::map<std::string, u64> local_skips;
        u64 local_execs = 0;
        u64 local_progs = 0;
        u64 local_comp = 0;
        u64 local_recs = 0;
        u64 local_checked = 0;

        while (!stop_flag.load(std::memory_order_relaxed)) {
            if (cfg.seconds > 0.0) {
                const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
                if (el >= cfg.seconds) {
                    stop_flag.store(true, std::memory_order_relaxed);
                    break;
                }
            }
            const u64 iter = next_prog.fetch_add(1, std::memory_order_relaxed);
            if (cfg.count > 0 && iter >= start_iter + cfg.count) break;

            std::mt19937_64 rng(cfg.seed * 0x9E3779B97F4A7C15ull ^ (iter + 1) * 0xBF58476D1CE4E5B9ull);
            const std::string& chosen = active_modes[iter % active_modes.size()];

            ProgramSpec spec;
            if (chosen == "structured") spec = GenStructured(rng, alu_fp_pool, mem_pool);
            else if (chosen == "calls") spec = GenCalls(rng, alu_fp_pool, mem_pool);
            else if (chosen == "memory") spec = GenMemory(rng, cfg.test_unmapped_writes);
            else if (chosen == "hle") spec = GenHle(rng);
            else if (chosen == "stress") spec = GenStress(rng);
            else if (chosen == "pairs") spec = GenPairs(rng);
            else if (chosen == "fpedge") spec = GenFpEdge(rng);
            else if (chosen == "cfg") spec = GenCfg(rng);
            else if (chosen == "real") spec = GenReal(rng, real_func_pcs);
            else continue;

            ++local_progs;

            // Install code chunks, data tables, & driver: bl entry; svc
            for (const auto& [addr, words] : spec.code_chunks) {
                for (size_t i = 0; i < words.size(); ++i) mem.Write32(addr + 4 * i, words[i]);
            }
            for (const auto& [addr, bytes] : spec.byte_chunks) {
                if (!bytes.empty()) std::memcpy(mem.base + addr, bytes.data(), bytes.size());
            }
            mem.Write32(kMDriver, EncBl(kMDriver, spec.entry_pc));
            mem.Write32(kMDriver + 4, kSvc);

            // Compile driver + function closure once, then execute across states_per_prog states!
            arena.Rewind(arena_mark);
            if (!cfg.tier) ClearFaultSites();
            SlotTable slots;
            std::set<u64> starts{kMDriver, spec.entry_pc};
            for (u64 ep : spec.extra_pcs) starts.insert(ep);
            const auto is_start = [&](u64 pc) { return starts.count(pc) != 0; };

            std::vector<FunctionIR> fns;
            std::set<u64> seen;
            std::vector<u64> work{kMDriver, spec.entry_pc};
            for (u64 ep : spec.extra_pcs) work.push_back(ep);

            std::string comp_err;
            if (cfg.tier) {
                work.clear();
                if ((!tier || ++tier_programs > 2000 || tier->Tier().GetStats().arena_used_bytes > (40u << 20)) && !new_tier()) {
                    std::fprintf(stderr, "worker %d: no tier\n", tid);
                    std::_Exit(2);
                }
                if (cfg.hot) tier->SetFpcrZeroOnly(iter & 1);
                NxCpu::Aot::AotModuleKey key;
                std::memcpy(key.build_id.data(), &iter, sizeof(iter));
                key.nso_hash = cfg.seed;
                tier->AddModule(kMDriver, 0x10000, key);
                // What a profile could say of the indirect calls: nothing, one function, right or wrong, or several
                std::vector<NxCpu::Aot::AotRecipeTarget> targets;
                const std::vector<u64> functions(starts.begin(), starts.end());
                for (const auto& [addr, words] : spec.code_chunks) {
                    for (size_t i = 0; i < words.size(); ++i) {
                        const u64 site = addr + 4 * i;
                        if ((words[i] & 0xFFDFFC1F) != 0xD61F0000 || site < kMDriver || rng() % 4 == 0) continue;
                        const u64 roll = rng() % 5;
                        if (roll == 0) {
                            targets.push_back({site - kMDriver, static_cast<s64>(NxCpu::Aot::kSeveralTargets), 0});
                        } else if (roll == 1 && functions.size() >= 2) {
                            const s64 t1 = static_cast<s64>(functions[rng() % functions.size()] - kMDriver);
                            const s64 t2 = static_cast<s64>(functions[rng() % functions.size()] - kMDriver);
                            targets.push_back({site - kMDriver, t1, t2 != t1 ? t2 : 0});
                        } else {
                            const s64 to = static_cast<s64>(functions[rng() % functions.size()] - kMDriver);
                            targets.push_back({site - kMDriver, to, 0});
                        }
                    }
                }
                tier->Tier().LoadProfile(kMDriver, 0x10000, targets);
                // The compiler may refuse the function: the program would only test Dynarmic
                if (!tier->Entry(kMDriver) || !tier->Entry(spec.entry_pc)) comp_err = "no native code";
            }
            while (!work.empty() && fns.size() < 10) {
                const u64 e = work.back();
                work.pop_back();
                if (!seen.insert(e).second) continue;
                FunctionIR fn = BuildFunction(e, 0, read, slots, is_start,
                                              false, {}, 0, nullptr, false, false, false, false,
                                              true, cfg.backend_opts.local_branch, read_table);
                if (!fn.error.empty()) {
                    if (e == spec.entry_pc || e == kMDriver) { comp_err = "front:" + fn.error; break; }
                    continue;
                }
                if (spec.is_real && e != kMDriver && fn.guest_insts > 2000) {
                    comp_err = "real_too_large";
                    break;
                }
                for (const BlockRec& b : fn.blocks) {
                    if ((b.kind == static_cast<u32>(BlockKind::Call) || b.kind == static_cast<u32>(BlockKind::TailCall)) &&
                        b.call_target != 0 && seen.size() + work.size() < 6) {
                        work.push_back(b.call_target);
                    }
                }
                fns.push_back(std::move(fn));
            }
            if (!comp_err.empty()) {
                local_skips[spec.mode + ":" + comp_err]++;
                continue;
            }

            // MRS FPSR reads the cumulative flags. Dynarmic compiles a block (C++) under the guest
            // MXCSR, which can raise a host inexact flag the guest never raised: such programs get
            // a warm-up reference run so the compared run finds every block already compiled.
            bool prog_reads_fpsr = false;
            for (const FunctionIR& fn : fns) {
                for (const BlockRec& b : fn.blocks) {
                    for (u64 pc = b.pc; pc < b.end_pc && !prog_reads_fpsr; pc += 4) {
                        prog_reads_fpsr = (mem.Read32(pc) & 0xFFFFFFE0u) == 0xD53B4420u;
                    }
                }
            }

            if (cfg.tier) {
                for (const auto& [addr, words] : spec.code_chunks) {
                    prog_reads_fpsr |= std::any_of(words.begin(), words.end(), [](u32 w) { return (w & 0xFFFFFFE0u) == 0xD53B4420u; });
                }
                prog_reads_fpsr |= spec.is_real;  // not known: the callees count too
            }

            FuzzRuntime rt;
            const u64 missing_fn = be->MissingStub() ? reinterpret_cast<u64>(be->MissingStub()) : 0ull;
            rt.slots.assign(slots.pcs.size(), missing_fn);
            bool saw_hle = false;
            CompiledCode entry_code;
            for (const FunctionIR& fn : fns) {
                CompiledCode cc;
                if (std::string e = be->Compile(fn, cc); !e.empty()) {
                    // Valid reasons to leave a function out: an opcode without a lowering, and the 3 and 4 register
                    // table lookups that fpedge packs next to each other
                    if (!e.starts_with("unsupported opcode") && !(spec.is_fpedge && e == "out of registers")) {
                        std::lock_guard lk(stats.mu);
                        stats.failures.fetch_add(1, std::memory_order_relaxed);
                        std::printf("FAIL [%s] iter=%llu pc=%llx: %s\n", spec.mode.c_str(),
                                    static_cast<unsigned long long>(iter), static_cast<unsigned long long>(fn.entry), e.c_str());
                        SaveRepro(cfg.out_repro, spec, cfg.seed, iter, -1, GuestState{}, e);
                    }
                    if (!spec.is_real || fn.entry == spec.entry_pc || fn.entry == kMDriver) {
                        comp_err = "be:" + e;
                        break;
                    }
                    continue;  // real mode: leave unsupported callee uncompiled (handled via aot_exit skip)
                }
                if (fn.entry == spec.entry_pc && cc.hle_memcpy) saw_hle = true;
                rt.Register(fn.entry, cc.code);
                if (fn.entry == spec.entry_pc) entry_code = cc;
            }
            if (!comp_err.empty()) {
                local_skips[spec.mode + ":" + comp_err]++;
                continue;
            }
            if (spec.require_hle && !cfg.tier) {
                if (!saw_hle) {
                    std::lock_guard lk(stats.mu);
                    stats.failures.fetch_add(1, std::memory_order_relaxed);
                    std::printf("FAIL [hle] iter=%llu: HLE fast path NOT recognized for %s!\n",
                                static_cast<unsigned long long>(iter),
                                spec.is_hle_memcpy ? "memcpy" : "memset");
                    continue;
                }
                stats.hle_verified.fetch_add(1, std::memory_order_relaxed);
            }
            for (size_t i = 0; i < slots.pcs.size(); ++i) {
                if (const std::map<u64, const u8*>::iterator it = rt.entries.find(slots.pcs[i]); it != rt.entries.end()) {
                    rt.slots[i] = reinterpret_cast<u64>(it->second);
                }
            }
            arena.SyncSlots(rt.slots);
            ++local_comp;

            // Invalidate Dynarmic's cached driver/code blocks so it executes the new program!
            if (spec.is_real) {
                jit.InvalidateCacheRange(kMDriver, 16);
            } else {
                jit.ClearCache();
            }

            // Initialize 512 KiB guest RAM once per program; per-state loops restore ONLY dirty pages!
            FillRandomBytes(data_init, rng, spec.is_real);
            FillRandomBytes(stack_init, rng, spec.is_real);
            std::memcpy(mem.base + kMDataBase, data_init.data(), kMDataSize);
            std::memcpy(mem.base + kMStackBase, stack_init.data(), kMStackSize);

            const int nstates = std::max(1, cfg.states_per_prog);
            for (int si = 0; si < nstates; ++si) {
                GuestState init;
                MakeRandomState(init, rng, mem, spec, cfg.test_unmapped_writes);
                if (trace) {
                    SaveRepro(cfg.out_repro.empty() ? "." : cfg.out_repro, spec, cfg.seed, iter, si, init, "trace");
                    std::printf("iter=%llu state=%d: Dynarmic\n", static_cast<unsigned long long>(iter), si);
                    std::fflush(stdout);
                }

                // ---- Reference run (Dynarmic callbacks-only) ----
                for (int pass = prog_reads_fpsr ? 0 : 1; pass < 2; ++pass) {
                if (pass == 1 && prog_reads_fpsr) {
                    for (u64 m = env.dirty_data; m; m &= m - 1) {
                        const u64 p = static_cast<u64>(std::countr_zero(m));
                        std::memcpy(mem.base + kMDataBase + p * 4096, data_init.data() + p * 4096, 4096);
                    }
                    for (u64 m = env.dirty_stack; m; m &= m - 1) {
                        const u64 p = static_cast<u64>(std::countr_zero(m));
                        std::memcpy(mem.base + kMStackBase + p * 4096, stack_init.data() + p * 4096, 4096);
                    }
                }
                env.has_hole = spec.has_hole;
                env.allow_unmapped = spec.allow_unmapped;
                env.core_index = init.core_index;
                env.dirty_data = 0;
                env.dirty_stack = 0;
                env.error.clear();
                env.svc = false;
                env.refused = 0;
                env.ticks_left = (spec.is_hle_memcpy || spec.is_hle_memset) ? 500000 : kMaxDynSteps;
                for (size_t i = 0; i < 31; ++i) jit.SetRegister(i, init.x[i]);
                jit.SetSP(init.sp);
                jit.SetPC(init.pc);
                jit.SetPstate(init.nzcv);
                for (size_t i = 0; i < 32; ++i) jit.SetVector(i, {init.v[i][0], init.v[i][1]});
                jit.SetFpcr(init.fpcr);
                jit.SetFpsr(0);
                jit.ClearExclusiveState();
                jit.Run();
                }
                if (!env.error.empty() || !env.svc) {
                    // Restore any pages Dynarmic dirtied before halting
                    for (u64 m = env.dirty_data; m; m &= m - 1) {
                        const u64 p = static_cast<u64>(std::countr_zero(m));
                        std::memcpy(mem.base + kMDataBase + p * 4096, data_init.data() + p * 4096, 4096);
                    }
                    for (u64 m = env.dirty_stack; m; m &= m - 1) {
                        const u64 p = static_cast<u64>(std::countr_zero(m));
                        std::memcpy(mem.base + kMStackBase + p * 4096, stack_init.data() + p * 4096, 4096);
                    }
                    local_skips[spec.mode + ":" + (env.error.empty() ? "no_svc" : env.error)]++;
                    continue;
                }

                GuestState ref = init;
                for (size_t i = 0; i < 31; ++i) ref.x[i] = jit.GetRegister(i);
                ref.sp = jit.GetSP();
                ref.nzcv = jit.GetPstate() & 0xF0000000u;
                for (size_t i = 0; i < 32; ++i) {
                    const Dynarmic::A64::Vector v = jit.GetVector(i);
                    ref.v[i][0] = v[0];
                    ref.v[i][1] = v[1];
                }
                // Snapshot ONLY dirty pages from Dynarmic and restore them to data_init/stack_init for AOT
                for (u64 m = env.dirty_data; m; m &= m - 1) {
                    const u64 p = static_cast<u64>(std::countr_zero(m));
                    std::memcpy(ref_data.data() + p * 4096, mem.base + kMDataBase + p * 4096, 4096);
                    std::memcpy(mem.base + kMDataBase + p * 4096, data_init.data() + p * 4096, 4096);
                }
                for (u64 m = env.dirty_stack; m; m &= m - 1) {
                    const u64 p = static_cast<u64>(std::countr_zero(m));
                    std::memcpy(ref_stack.data() + p * 4096, mem.base + kMStackBase + p * 4096, 4096);
                    std::memcpy(mem.base + kMStackBase + p * 4096, stack_init.data() + p * 4096, 4096);
                }

                if (trace) {
                    std::printf("iter=%llu state=%d: AOT\n", static_cast<unsigned long long>(iter), si);
                    std::fflush(stdout);
                }
                // ---- Candidate run (Production AOT backend) ----
                clear_wt_windows();
                GuestState st = init;
                st.fast_table = rt.dispatch.FastTable();
                st.chain_left = ~0u;
                st.checked_access = checked_access;
                st.held_page_bits = held_pages.data();
                st.held_write_bits = held_writes.data();
                st.held_page_count = kPages;
                if (cfg.backend_opts.checked_access) {
                    // All, none or a random part of the pages: the map is only a hint
                    for (const u64 first : {kMDataBase >> 12, kMStackBase >> 12}) {
                        held_pages[first / 64] = si % 3 == 0 ? ~u64{0} : si % 3 == 1 ? rng() : u64{0};
                        held_writes[first / 64] = held_pages[first / 64] | (si % 3 == 2 ? rng() : u64{0});
                    }
                }

                t_fctx.active_fpcr = init.fpcr;
                t_fctx.has_hole = spec.has_hole;
                t_fctx.allow_unmapped = spec.allow_unmapped;
                t_fctx.fault_pages = cfg.fault_pages;
                if (cfg.fault_pages) {
                    ProtectRange(mem.base + kMDataBase, kMDataSize, false);
                    ProtectRange(mem.base + kMStackBase, kMStackSize, false);
                } else if (spec.has_hole) {
                    ProtectRange(mem.base + kMHoleAddr, 4096, false);
                }

                const u64 rec_before = t_fctx.recoveries;
                const unsigned int prev_mxcsr = _mm_getcsr();
                _mm_setcsr(((init.fpcr & 0x01000000u) ? 0x9FC0u : 0x1F80u) &
                           ~(cfg.backend_opts.float_traps ? NxCpu::Aot::Fault::kMxcsrInvalidMask : 0u));
                if (cfg.tier) {
                    t_tier.tier = tier.get();
                    t_tier.rng.seed(rng());
                    t_tier.may_hand_over = !prog_reads_fpsr && si % 2 == 1;
                    t_fctx.halt_rng = static_cast<u32>(rng());
                    t_fctx.halt_in = si % 4 < 2 ? 0 : 1 + (t_fctx.halt_rng >> 27);
                    st.halt = si % 4 == 3 ? NxCpu::Aot::kAotHalt : 0;
                    // The tier's entry trampoline sets the guest MXCSR itself
                    _mm_setcsr(prev_mxcsr);
                }
                const bool ran_ok = global_handler.RunProtected(cfg.tier ? reinterpret_cast<const u8*>(&RunInTier) : rt.entries.at(kMDriver), &st, mem.base);
                st.nzcv = NxCpu::Aot::ArmFlags(st.nzcv);
                t_fctx.halt_in = 0;
                _mm_setcsr(prev_mxcsr);
                local_recs += (t_fctx.recoveries - rec_before);
                local_checked += std::exchange(t_fctx.checked, 0);

                if (cfg.fault_pages) {
                    ProtectRange(mem.base + kMDataBase, kMDataSize, true);
                    ProtectRange(mem.base + kMStackBase, kMStackSize, true);
                } else if (spec.has_hole) {
                    ProtectRange(mem.base + kMHoleAddr, 4096, true);
                }

                // Collect AOT-marked pages from write_track (64+64 bytes = 2 cache lines!)
                u64 aot_data = 0, aot_stack = 0;
                for (u64 p = 0; p < kMDataSize / 4096; ++p) {
                    if (mem.write_track[(kMDataBase >> 12) + p]) aot_data |= u64{1} << p;
                }
                for (u64 p = 0; p < kMStackSize / 4096; ++p) {
                    if (mem.write_track[(kMStackBase >> 12) + p]) aot_stack |= u64{1} << p;
                }
                std::string hand_over_error;
                if (cfg.tier && ran_ok && t_tier.outcome == TierRun::HandOver) {
                    // Dynarmic goes on from the state the exit left: a register the native code still
                    // held, or thought dead, shows here and nowhere else
                    const u64 ref_data_pages = std::exchange(env.dirty_data, 0), ref_stack_pages = std::exchange(env.dirty_stack, 0);
                    env.svc = false;
                    env.ticks_left = (spec.is_hle_memcpy || spec.is_hle_memset) ? 500000 : kMaxDynSteps;
                    NxCpu::Aot::AotCompiler::SyncToDynarmic(st, jit);
                    jit.ClearExclusiveState();
                    jit.Run();
                    if (!env.error.empty() || !env.svc) hand_over_error = "after hand over: " + (env.error.empty() ? "no svc" : env.error);
                    NxCpu::Aot::AotCompiler::SyncFromDynarmic(jit, st.tpidrro, st);
                    st.exit = ExitSvc;
                    aot_data |= env.dirty_data;
                    aot_stack |= env.dirty_stack;
                    for (u64 m = env.dirty_data; m; m &= m - 1) MassiveMarkPage(&st, (kMDataBase >> 12) + std::countr_zero(m));
                    for (u64 m = env.dirty_stack; m; m &= m - 1) MassiveMarkPage(&st, (kMStackBase >> 12) + std::countr_zero(m));
                    env.dirty_data = ref_data_pages;
                    env.dirty_stack = ref_stack_pages;
                    hand_overs.fetch_add(1, std::memory_order_relaxed);
                }
                if (cfg.tier) transfers.fetch_add(t_tier.transfers, std::memory_order_relaxed);
                const u64 check_data = env.dirty_data | aot_data;
                const u64 check_stack = env.dirty_stack | aot_stack;
                const bool full_scan = cfg.backend_opts.hw_write_track || (si == nstates - 1);

                // If real function hit an uncompiled callee/FPCR exit, or guest overwrote saved X30 on the stack
                // (e.g. corrupting byte 7 TBI tag or changing 0x7F000004 -> 0x7F000000), AOT safely hands st.pc
                // back to Dynarmic via AotExitReturnMismatch (arm_dynarmic_64.cpp:643) — restore & skip.
                const bool ret_mismatch_fallback = ran_ok && st.exit == NxCpu::Aot::AotExitReturnMismatch;
                if (!cfg.tier && (ret_mismatch_fallback ||
                    (ran_ok && spec.is_real &&
                     (st.exit == ExitUnsupported || st.exit == ExitIndirect || st.exit == NxCpu::Aot::AotExitFpcr)))) {
                    for (u64 m = aot_data; m; m &= m - 1) {
                        const u64 p = static_cast<u64>(std::countr_zero(m));
                        std::memcpy(mem.base + kMDataBase + p * 4096, data_init.data() + p * 4096, 4096);
                    }
                    for (u64 m = aot_stack; m; m &= m - 1) {
                        const u64 p = static_cast<u64>(std::countr_zero(m));
                        std::memcpy(mem.base + kMStackBase + p * 4096, stack_init.data() + p * 4096, 4096);
                    }
                    local_skips[spec.mode + (ret_mismatch_fallback ? ":ret_mismatch_fallback" : (":aot_exit_" + std::to_string(st.exit)))]++;
                    continue;
                }

                ++local_execs;
                local_mode_execs[spec.mode]++;
                if (prog_reads_fpsr) stats.fpsr_verified.fetch_add(1, std::memory_order_relaxed);

                std::string diff;
                if (!ran_ok) {
                    char fbuf[192];
                    std::snprintf(fbuf, sizeof(fbuf), "HARD FAULT (rip=%p off=%lld fault_addr=%p va_rel=%llx)",
                                  reinterpret_cast<void*>(t_fctx.fault_rip),
                                  static_cast<long long>(t_fctx.fault_rip - reinterpret_cast<u64>(cfg.tier ? tier->Tier().Lookup(spec.entry_pc) : rt.entries.at(spec.entry_pc))),
                                  reinterpret_cast<void*>(t_fctx.fault_addr),
                                  static_cast<unsigned long long>(t_fctx.fault_addr - t_fctx.fault_r14));
                    diff = fbuf;
                } else if (!hand_over_error.empty()) {
                    diff = hand_over_error;
                } else if (st.exit != ExitSvc) {
                    diff = "exit=" + std::to_string(st.exit) + " pc=" + std::to_string(st.pc);
                } else if (std::string d = DiffStates(ref, st, cfg.tier ? cfg.recomp && spec.aapcs_only : spec.aapcs_only || saw_hle || cfg.backend_opts.aapcs_abi); !d.empty()) {
                    diff = cfg.tier && cfg.recomp && spec.is_real && IsReplaced(mem, spec.entry_pc) ? DiffStates(ref, st, true) : d;
                } else {
                    for (int w = 0; w < 2 && diff.empty(); ++w) {
                        const u64 base = w ? kMStackBase : kMDataBase;
                        const std::vector<u8>& r  = w ? ref_stack : ref_data;
                        const std::vector<u8>& b0 = w ? stack_init : data_init;
                        const u64 dmask = w ? env.dirty_stack : env.dirty_data;
                        const u64 cmask = full_scan ? ~u64{0} : (w ? check_stack : check_data);
                        for (u64 m = cmask; m; m &= m - 1) {
                            const u64 pg_i = static_cast<u64>(std::countr_zero(m));
                            if (!w && spec.has_hole && pg_i == kMHolePage) continue;
                            const u8* exp_p = ((dmask >> pg_i) & 1) ? (r.data() + pg_i * 4096) : (b0.data() + pg_i * 4096);
                            const u8* got_p = mem.base + base + pg_i * 4096;
                            if (std::memcmp(got_p, exp_p, 4096) != 0) {
                                for (u64 off = 0; off < 4096; ++off) {
                                    if (got_p[off] != exp_p[off]) {
                                        char mbuf[96];
                                        std::snprintf(mbuf, sizeof(mbuf), "mem @0x%llx ref=%02x got=%02x",
                                                      static_cast<unsigned long long>(base + pg_i * 4096 + off),
                                                      exp_p[off], got_p[off]);
                                        diff = mbuf;
                                        break;
                                    }
                                }
                                break;
                            }
                            if (!cfg.backend_opts.hw_write_track && ((dmask >> pg_i) & 1) &&
                                std::memcmp(exp_p, b0.data() + pg_i * 4096, 4096) != 0) {
                                const u64 pg = (base >> 12) + pg_i;
                                const bool m0 = mem.write_track[pg] != 0;
                                const bool m2 = mem.write_track[kWriteTrackL2 + (pg >> 9)] != 0;
                                const bool m1 = mem.write_track[kWriteTrackL1 + (pg >> 18)] != 0;
                                if (!(m0 && m2 && m1)) {
                                    char wbuf[96];
                                    std::snprintf(wbuf, sizeof(wbuf), "write_track miss page=0x%llx (L0=%d L2=%d L1=%d)",
                                                  static_cast<unsigned long long>(pg), m0 ? 1 : 0, m2 ? 1 : 0, m1 ? 1 : 0);
                                    diff = wbuf;
                                    break;
                                }
                            }
                        }
                    }
                }

                // Restore any pages modified by AOT so next state starts clean
                for (u64 m = check_data; m; m &= m - 1) {
                    const u64 p = static_cast<u64>(std::countr_zero(m));
                    std::memcpy(mem.base + kMDataBase + p * 4096, data_init.data() + p * 4096, 4096);
                }
                for (u64 m = check_stack; m; m &= m - 1) {
                    const u64 p = static_cast<u64>(std::countr_zero(m));
                    std::memcpy(mem.base + kMStackBase + p * 4096, stack_init.data() + p * 4096, 4096);
                }

                if (!diff.empty()) {
                    stats.failures.fetch_add(1, std::memory_order_relaxed);
                    const std::string key = spec.mode + "|" + diff.substr(0, 32);
                    std::lock_guard lk(stats.mu);
                    if (stats.unique_fails.insert(key).second && stats.unique_fails.size() <= 50) {
                        std::printf("FAIL [%s] iter=%llu state=%d fpcr=%08x entry=%llx: %s\n",
                                    spec.mode.c_str(), static_cast<unsigned long long>(iter), si,
                                    init.fpcr, static_cast<unsigned long long>(spec.entry_pc), diff.c_str());
                        std::fflush(stdout);
                        SaveRepro(cfg.out_repro, spec, cfg.seed, iter, si, init, diff);
                        if (cfg.tier && !ran_ok) {  // the stack of the tier is gone: nothing can go on
                            std::printf("stopped at a crash (seed %llu)\n", static_cast<unsigned long long>(cfg.seed));
                            std::fflush(stdout);
                            std::_Exit(3);
                        }
                        if (cfg.tier && !cfg.out_repro.empty()) {
                            std::ofstream host(cfg.out_repro + "/host_i" + std::to_string(iter) + ".bin", std::ios::binary);
                            host.write(reinterpret_cast<const char*>(tier->Tier().Lookup(spec.entry_pc)) - 8192, 12288);  // the body comes before the entry
                        }
                        if (!cfg.tier && !cfg.out_repro.empty()) {  // the host code of the entry function, for a disassembler
                            std::ofstream host(cfg.out_repro + "/host_i" + std::to_string(iter) + ".bin", std::ios::binary);
                            host.write(reinterpret_cast<const char*>(entry_code.code - entry_code.entry_offset), static_cast<std::streamsize>(entry_code.size));
                        }
                    }
                    break;  // move on to next program after first failing state
                }
            }
        }
        stats.programs.fetch_add(local_progs, std::memory_order_relaxed);
        stats.compiled.fetch_add(local_comp, std::memory_order_relaxed);
        stats.executions.fetch_add(local_execs, std::memory_order_relaxed);
        stats.recoveries.fetch_add(local_recs, std::memory_order_relaxed);
        stats.float_traps.fetch_add(std::exchange(t_fctx.float_traps, 0), std::memory_order_relaxed);
        stats.checked.fetch_add(local_checked, std::memory_order_relaxed);
        {
            std::lock_guard lk(stats.mu);
            for (const auto& [m, c] : local_mode_execs) stats.mode_execs[m] += c;
            for (const auto& [k, c] : local_skips) stats.skips[k] += c;
        }
        t_fctx.arena = nullptr;
        t_fctx.membase = nullptr;
    };

    std::vector<std::thread> workers;
    workers.reserve(nthreads);
    for (int t = 0; t < nthreads; ++t) workers.emplace_back(worker_fn, t);
    for (std::thread& th : workers) th.join();

    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    const u64 progs = stats.programs.load();
    const u64 comp  = stats.compiled.load();
    const u64 execs = stats.executions.load();
    const u64 fails = stats.failures.load();
    const u64 recs  = stats.recoveries.load();
    const u64 hles  = stats.hle_verified.load();

    std::printf("\n=== MASSIVE FUZZ SUMMARY (%.2fs) ===\n", elapsed);
    std::printf("  programs=%llu compiled=%llu executions=%llu (%.0f exec/s) failures=%llu fault_recoveries=%llu checked_accesses=%llu hle_fast=%llu float_traps=%llu\n",
                static_cast<unsigned long long>(progs), static_cast<unsigned long long>(comp),
                static_cast<unsigned long long>(execs), elapsed > 0 ? execs / elapsed : 0.0,
                static_cast<unsigned long long>(fails), static_cast<unsigned long long>(recs), static_cast<unsigned long long>(stats.checked.load()),
                static_cast<unsigned long long>(hles), static_cast<unsigned long long>(stats.float_traps.load()));
    for (const auto& [m, c] : stats.mode_execs) {
        std::printf("  mode %-12s %llu verified executions\n", m.c_str(), static_cast<unsigned long long>(c));
    }
    if (cfg.tier) {
        std::printf("  entries into native code after the first: %llu, finished by Dynarmic: %llu\n", static_cast<unsigned long long>(transfers.load()),
                    static_cast<unsigned long long>(hand_overs.load()));
    }
    std::printf("  fpsr-reading programs verified: %llu\n", static_cast<unsigned long long>(stats.fpsr_verified.load()));
    std::vector<std::pair<u64, std::string>> sk;
    for (const auto& [k, v] : stats.skips) sk.emplace_back(v, k);
    std::sort(sk.rbegin(), sk.rend());
    for (size_t i = 0; i < sk.size() && i < 15; ++i) {
        std::printf("  skip %7llu  %s\n", static_cast<unsigned long long>(sk[i].first), sk[i].second.c_str());
    }
    return fails ? 3 : 0;
}

}  // namespace C20
