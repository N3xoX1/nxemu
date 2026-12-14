// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include "massive_fuzz.h"

#include <algorithm>
#include <atomic>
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
#include "aot/aot_fp_helpers.h"
#include "aot/aot_runtime.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/interface/optimization_flags.h"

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
    u32 active_fpcr = 0;
};

thread_local ThreadFaultCtx t_fctx;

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

u32 MassiveMemFallback(GuestState*, u64 vaddr, u64 info, u64* buf) {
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
        u64 cur = 0;
        std::memcpy(&cur, host, bytes);
        const bool stored = (cur == buf[1]);
        if (stored) std::memcpy(host, &buf[0], bytes);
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

u64 NXEMU_AOT_CALLBACK MassiveFastSvc(GuestState*, u32 svc) noexcept {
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

// ---- Global cross-platform fault handler + Xbyak trampoline (thread-safe, no longjmp!) ---------

struct GuardTrampoline : Xbyak::CodeGenerator {
    using Fn = void (*)(GuestState*, u8*, const u8*, u64*);
    Fn entry = nullptr;
    const u8* resume = nullptr;

    GuardTrampoline() : CodeGenerator(4096, Xbyak::AutoGrow) {
        using namespace Xbyak::util;
        for (const auto& r : {rbx, rbp, rsi, rdi, r12, r13, r14, r15}) push(r);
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
        for (const auto& r : {r15, r14, r13, r12, rdi, rsi, rbp, rbx}) pop(r);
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
#ifdef __APPLE__
        sigaction(SIGBUS, &prev_bus_, nullptr);
#endif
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
        if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        const uintptr_t rip = static_cast<uintptr_t>(ep->ContextRecord->Rip);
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
#elif (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
    static inline struct sigaction prev_segv_{};
#ifdef __APPLE__
    static inline struct sigaction prev_bus_{};
#endif
    static void PosixHandler(int sig, siginfo_t* info, void* raw_ctx) {
        if (t_fctx.active && t_fctx.arena && raw_ctx) {
            auto* uc = static_cast<ucontext_t*>(raw_ctx);
#if defined(__APPLE__)
            const uintptr_t rip = static_cast<uintptr_t>(uc->uc_mcontext->__ss.__rip);
            const u64 r14 = uc->uc_mcontext->__ss.__r14;
#else
            const uintptr_t rip = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
            const u64 r14 = static_cast<u64>(uc->uc_mcontext.gregs[REG_R14]);
#endif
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
        const auto& prev = (sig == SIGBUS) ? prev_bus_ : prev_segv_;
#else
        const auto& prev = prev_segv_;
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
    std::string error;
    bool svc = false;
    u64 ticks_left = kMaxDynSteps;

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
            jit->HaltExecution();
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
            jit->HaltExecution();
            return;
        }
        std::memcpy(mem->base + a, &v, sizeof(T));
    }

    std::optional<u32> MemoryReadCode(u64 a) override {
        if (!IsCodeRange(a, 4)) {
            error = "unmapped code";
            jit->HaltExecution();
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
            jit->HaltExecution();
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
            jit->HaltExecution();
            return;
        }
        std::memcpy(mem->base + a, &v[0], 8);
        std::memcpy(mem->base + a + 8, &v[1], 8);
    }

    template <typename T>
    bool WrExcl(u64 a, T val, T exp) {
        if (!CanAccess(a, sizeof(T), true)) {
            if (allow_unmapped) return false;
            error = "unmapped excl";
            jit->HaltExecution();
            return false;
        }
        T cur{};
        std::memcpy(&cur, mem->base + a, sizeof(T));
        if (cur != exp) return false;
        std::memcpy(mem->base + a, &val, sizeof(T));
        return true;
    }
    bool MemoryWriteExclusive8(u64 a, u8 v, u8 e) override { return WrExcl(a, v, e); }
    bool MemoryWriteExclusive16(u64 a, u16 v, u16 e) override { return WrExcl(a, v, e); }
    bool MemoryWriteExclusive32(u64 a, u32 v, u32 e) override { return WrExcl(a, v, e); }
    bool MemoryWriteExclusive64(u64 a, u64 v, u64 e) override { return WrExcl(a, v, e); }
    bool MemoryWriteExclusive128(u64, Dynarmic::A64::Vector, Dynarmic::A64::Vector) override {
        error = "excl128";
        jit->HaltExecution();
        return false;
    }

    void InterpreterFallback(u64, size_t) override { error = "interpreter"; jit->HaltExecution(); }
    void CallSVC(u32) override { svc = true; jit->HaltExecution(); }
    void ExceptionRaised(u64, Dynarmic::A64::Exception ex) override {
        error = "exception:" + std::to_string(static_cast<int>(ex));
        jit->HaltExecution();
    }
    void AddTicks(u64 t) override {
        if (t >= ticks_left) {
            ticks_left = 0;
            error = "step limit";
            jit->HaltExecution();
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

struct FuzzRuntime {
    std::vector<u64> slots;
    std::map<u64, const u8*> entries;
    std::deque<NxCpu::Aot::AotDispatchTable::Target> targets;
    NxCpu::Aot::AotDispatchTable dispatch;
    void Register(u64 pc, const u8* host) {
        entries[pc] = host;
        auto& t = targets.emplace_back();
        t.pc = pc;
        t.host = host;
        dispatch.Publish(t);
    }
};

struct WorkerStats {
    std::atomic<u64> programs{0};
    std::atomic<u64> compiled{0};
    std::atomic<u64> executions{0};
    std::atomic<u64> failures{0};
    std::atomic<u64> recoveries{0};
    std::atomic<u64> hle_verified{0};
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
    bool has_hole = false;
    bool allow_unmapped = false;
    bool aapcs_only = false;
    bool require_hle = false;
    bool is_hle_memcpy = false;
    bool is_hle_memset = false;
    bool is_real = false;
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

    static const u64 fp64[] = {
        0ull, 0x8000000000000000ull, 0x3FF0000000000000ull, 0x7FF0000000000000ull,
        0x7FF8000000000001ull, 0x7FF4000000000000ull, 0x0000000000000001ull, 0xC00921FB54442D18ull
    };
    static const u32 fp32[] = {
        0u, 0x80000000u, 0x3F800000u, 0x7F800000u, 0x7FC00001u, 0x7FA00000u, 0x00000001u, 0xC0490FDBu
    };
    for (int i = 0; i < 32; ++i) {
        for (int h = 0; h < 2; ++h) {
            switch (rng() % 4) {
            case 0: st.v[i][h] = fp64[rng() % std::size(fp64)]; break;
            case 1: st.v[i][h] = (u64{fp32[rng() % std::size(fp32)]} << 32) | fp32[rng() % std::size(fp32)]; break;
            default: st.v[i][h] = rng(); break;
            }
        }
    }
    st.nzcv = static_cast<u32>(rng() % 16) << 28;
    st.fpcr = (rng() & 1) ? 0x01000000u : 0u;  // Test BOTH FPCR=0 and FPCR=FZ (TOTK)!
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
    const auto& pool = (!alu_fp_pool.empty() && ((rng() % 12) != 0 || mem_pool.empty())) ? alu_fp_pool : mem_pool;
    if (!pool.empty()) {
        for (int tries = 0; tries < 8; ++tries) {
            const u32 inst = pool[rng() % pool.size()];
            if (!TouchesReservedReg(inst)) return inst;
        }
    }
    const auto& pats = SafePatterns();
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
    c1.push_back(kRet);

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
        c2.push_back(EncBl(fn2 + 4 * c2.size(), fn1));
        c2.push_back(EncAdd64Reg(0, 0, 8));
        c2.push_back(kLdpFpLrPost);
        c2.push_back(kRet);
    }

    // Callee 3: bounded self-recursion (depth in X19 = 1..4) — exercises use_self_entry + call_liveness!
    std::vector<u32> c3;
    c3.push_back(EncCbz64(fn3, fn3 + 4 * 8, 19));  // cbz x19, base_case
    c3.push_back(kStpFpLrPre);
    c3.push_back(EncSubs64Imm(19, 19, 1));
    c3.push_back(EncAdd64Imm(8, 8, 1));
    c3.push_back(EncBl(fn3 + 4 * c3.size(), fn3));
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
    c0.push_back(EncBl(fn0 + 4 * c0.size(), fn1));
    // Indirect call BLR X16 -> fn2
    EmitMovImm64(c0, 16, fn2);
    c0.push_back(EncBlr(16));
    // Call self-recursive fn3 with bounded depth
    c0.push_back(EncMovz32(19, 1 + static_cast<u32>(rng() % 4)));
    c0.push_back(EncBl(fn0 + 4 * c0.size(), fn3));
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
    return spec;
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
    for (u32 inst : hot_inst_pool) {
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
        active_modes = {"structured", "calls", "memory", "hle"};
        if (use_real) active_modes.push_back("real");
    } else {
        active_modes.push_back(cfg.mode);
    }

    GlobalFaultHandler global_handler;
    WorkerStats stats;
    std::atomic<u64> next_prog{0};
    std::atomic<bool> stop_flag{false};
    const auto t_start = std::chrono::steady_clock::now();

    std::printf("massive fuzz: threads=%d states/prog=%d mode=%s fault_pages=%d unmapped_writes=%d count=%llu sec=%.0f alu_pool=%zu mem_pool=%zu real_funcs=%zu\n",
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
        auto be = MakeOwnBackend(arena, cfg.backend_opts);
        const size_t arena_mark = arena.Mark();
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
        dcfg.unsafe_optimizations = true;
        dcfg.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
        dcfg.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        dcfg.optimizations &= ~Dynarmic::OptimizationFlag::GetSetElimination;
        Dynarmic::A64::Jit jit{dcfg};
        env.jit = &jit;

        t_fctx.arena = &arena;
        t_fctx.membase = mem.base;

        std::vector<u8> data_init(kMDataSize), stack_init(kMStackSize);
        std::vector<u8> ref_data(kMDataSize), ref_stack(kMStackSize);

        while (!stop_flag.load(std::memory_order_relaxed)) {
            if (cfg.seconds > 0.0) {
                const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
                if (el >= cfg.seconds) {
                    stop_flag.store(true, std::memory_order_relaxed);
                    break;
                }
            }
            const u64 iter = next_prog.fetch_add(1, std::memory_order_relaxed);
            if (cfg.count > 0 && iter >= cfg.count) break;

            std::mt19937_64 rng(cfg.seed * 0x9E3779B97F4A7C15ull ^ (iter + 1) * 0xBF58476D1CE4E5B9ull);
            const std::string& chosen = active_modes[iter % active_modes.size()];

            ProgramSpec spec;
            if (chosen == "structured") spec = GenStructured(rng, alu_fp_pool, mem_pool);
            else if (chosen == "calls") spec = GenCalls(rng, alu_fp_pool, mem_pool);
            else if (chosen == "memory") spec = GenMemory(rng, cfg.test_unmapped_writes);
            else if (chosen == "hle") spec = GenHle(rng);
            else if (chosen == "real") spec = GenReal(rng, real_func_pcs);
            else continue;

            stats.programs.fetch_add(1, std::memory_order_relaxed);

            // Install code chunks & driver: bl entry; svc
            for (const auto& [addr, words] : spec.code_chunks) {
                for (size_t i = 0; i < words.size(); ++i) mem.Write32(addr + 4 * i, words[i]);
            }
            mem.Write32(kMDriver, EncBl(kMDriver, spec.entry_pc));
            mem.Write32(kMDriver + 4, kSvc);

            // Compile driver + function closure once, then execute across states_per_prog states!
            arena.Rewind(arena_mark);
            ClearFaultSites();
            SlotTable slots;
            std::set<u64> starts{kMDriver, spec.entry_pc};
            for (u64 ep : spec.extra_pcs) starts.insert(ep);
            const auto is_start = [&](u64 pc) { return starts.count(pc) != 0; };

            std::vector<FunctionIR> fns;
            std::set<u64> seen;
            std::vector<u64> work{kMDriver, spec.entry_pc};
            for (u64 ep : spec.extra_pcs) work.push_back(ep);

            std::string comp_err;
            while (!work.empty() && fns.size() < 8) {
                const u64 e = work.back();
                work.pop_back();
                if (!seen.insert(e).second) continue;
                FunctionIR fn = BuildFunction(e, 0, read, slots, is_start);
                if (!fn.error.empty()) {
                    if (e == spec.entry_pc || e == kMDriver) { comp_err = "front:" + fn.error; break; }
                    continue;
                }
                if (spec.is_real && e != kMDriver && fn.guest_insts > 400) {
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
                std::lock_guard lk(stats.mu);
                stats.skips[spec.mode + ":" + comp_err]++;
                continue;
            }

            FuzzRuntime rt;
            const u64 missing_fn = be->MissingStub() ? reinterpret_cast<u64>(be->MissingStub()) : 0ull;
            rt.slots.assign(slots.pcs.size(), missing_fn);
            bool saw_hle = false;
            for (const FunctionIR& fn : fns) {
                CompiledCode cc;
                if (std::string e = be->Compile(fn, cc); !e.empty()) {
                    if (!spec.is_real || fn.entry == spec.entry_pc || fn.entry == kMDriver) {
                        comp_err = "be:" + e;
                        break;
                    }
                    continue;  // real mode: leave unsupported callee uncompiled (handled via aot_exit skip)
                }
                if (fn.entry == spec.entry_pc && cc.hle_memcpy) saw_hle = true;
                rt.Register(fn.entry, cc.code);
            }
            if (!comp_err.empty()) {
                std::lock_guard lk(stats.mu);
                stats.skips[spec.mode + ":" + comp_err]++;
                continue;
            }
            if (spec.require_hle) {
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
                if (const auto it = rt.entries.find(slots.pcs[i]); it != rt.entries.end()) {
                    rt.slots[i] = reinterpret_cast<u64>(it->second);
                }
            }
            arena.SyncSlots(rt.slots);
            stats.compiled.fetch_add(1, std::memory_order_relaxed);

            // Invalidate Dynarmic's cached driver/code blocks so it executes the new program!
            if (spec.is_real) {
                jit.InvalidateCacheRange(kMDriver, 16);
            } else {
                jit.ClearCache();
            }

            const int nstates = std::max(1, cfg.states_per_prog);
            for (int si = 0; si < nstates; ++si) {
                FillRandomBytes(data_init, rng, spec.is_real);
                FillRandomBytes(stack_init, rng, spec.is_real);
                GuestState init;
                MakeRandomState(init, rng, mem, spec, cfg.test_unmapped_writes);

                // ---- Reference run (Dynarmic callbacks-only) ----
                std::memcpy(mem.base + kMDataBase, data_init.data(), kMDataSize);
                std::memcpy(mem.base + kMStackBase, stack_init.data(), kMStackSize);
                env.has_hole = spec.has_hole;
                env.allow_unmapped = spec.allow_unmapped;
                env.error.clear();
                env.svc = false;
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
                if (!env.error.empty() || !env.svc) {
                    std::lock_guard lk(stats.mu);
                    stats.skips[spec.mode + ":" + (env.error.empty() ? "no_svc" : env.error)]++;
                    continue;
                }

                GuestState ref = init;
                for (size_t i = 0; i < 31; ++i) ref.x[i] = jit.GetRegister(i);
                ref.sp = jit.GetSP();
                ref.nzcv = jit.GetPstate() & 0xF0000000u;
                for (size_t i = 0; i < 32; ++i) {
                    const auto v = jit.GetVector(i);
                    ref.v[i][0] = v[0];
                    ref.v[i][1] = v[1];
                }
                std::memcpy(ref_data.data(), mem.base + kMDataBase, kMDataSize);
                std::memcpy(ref_stack.data(), mem.base + kMStackBase, kMStackSize);

                // ---- Candidate run (Production AOT backend) ----
                std::memcpy(mem.base + kMDataBase, data_init.data(), kMDataSize);
                std::memcpy(mem.base + kMStackBase, stack_init.data(), kMStackSize);
                std::fill(mem.write_track.begin(), mem.write_track.end(), u8{0});
                GuestState st = init;
                st.fast_table = rt.dispatch.FastTable();

                t_fctx.active_fpcr = init.fpcr;
                t_fctx.has_hole = spec.has_hole;
                t_fctx.allow_unmapped = spec.allow_unmapped;
                // Protect either all pages (fault_pages), or the unmapped hole page 14, or a random mid-page in HLE mode!
                const bool hle_mid_fault = (spec.mode == "hle") && cfg.fault_pages;
                t_fctx.fault_pages = cfg.fault_pages;
                if (cfg.fault_pages) {
                    ProtectRange(mem.base + kMDataBase, kMDataSize, false);
                    ProtectRange(mem.base + kMStackBase, kMStackSize, false);
                } else if (spec.has_hole) {
                    ProtectRange(mem.base + kMHoleAddr, 4096, false);
                }

                const u64 rec_before = t_fctx.recoveries;
                const unsigned int prev_mxcsr = _mm_getcsr();
                // Mirror production EmitHostEntryTrampoline: load guest MXCSR (0x9FC0 when FPCR.FZ set).
                _mm_setcsr((init.fpcr & 0x01000000u) ? 0x9FC0u : 0x1F80u);
                const bool ran_ok = global_handler.RunProtected(rt.entries.at(kMDriver), &st, mem.base);
                _mm_setcsr(prev_mxcsr);
                stats.recoveries.fetch_add(t_fctx.recoveries - rec_before, std::memory_order_relaxed);

                if (cfg.fault_pages) {
                    ProtectRange(mem.base + kMDataBase, kMDataSize, true);
                    ProtectRange(mem.base + kMStackBase, kMStackSize, true);
                } else if (spec.has_hole) {
                    ProtectRange(mem.base + kMHoleAddr, 4096, true);
                }
                (void)hle_mid_fault;

                // If real function hit an uncompiled callee or FPCR exit, treat as skip (not mismatch)
                if (ran_ok && spec.is_real &&
                    (st.exit == ExitUnsupported || st.exit == ExitIndirect || st.exit == NxCpu::Aot::AotExitFpcr)) {
                    std::lock_guard lk(stats.mu);
                    stats.skips[spec.mode + ":aot_exit_" + std::to_string(st.exit)]++;
                    continue;
                }

                stats.executions.fetch_add(1, std::memory_order_relaxed);
                {
                    std::lock_guard lk(stats.mu);
                    stats.mode_execs[spec.mode]++;
                }

                std::string diff;
                if (!ran_ok) {
                    char fbuf[192];
                    std::snprintf(fbuf, sizeof(fbuf), "HARD FAULT (rip=%p off=%lld fault_addr=%p va_rel=%llx)",
                                  reinterpret_cast<void*>(t_fctx.fault_rip),
                                  static_cast<long long>(t_fctx.fault_rip - reinterpret_cast<u64>(rt.entries.at(spec.entry_pc))),
                                  reinterpret_cast<void*>(t_fctx.fault_addr),
                                  static_cast<unsigned long long>(t_fctx.fault_addr - t_fctx.fault_r14));
                    diff = fbuf;
                } else if (st.exit != ExitSvc) {
                    diff = "exit=" + std::to_string(st.exit) + " pc=" + std::to_string(st.pc);
                } else if (std::string d = DiffStates(ref, st, spec.aapcs_only || saw_hle || cfg.backend_opts.aapcs_abi); !d.empty()) {
                    diff = d;
                } else {
                    // Compare all 512 KiB of data+stack memory AND L0/L1/L2 write_track_map!
                    for (int w = 0; w < 2 && diff.empty(); ++w) {
                        const u64 base = w ? kMStackBase : kMDataBase;
                        const u64 sz   = w ? kMStackSize : kMDataSize;
                        const auto& r  = w ? ref_stack : ref_data;
                        const auto& b0 = w ? stack_init : data_init;
                        if (std::memcmp(mem.base + base, r.data(), sz) != 0) {
                            for (u64 off = 0; off < sz; ++off) {
                                if (mem.base[base + off] != r[off]) {
                                    char mbuf[96];
                                    std::snprintf(mbuf, sizeof(mbuf), "mem @0x%llx ref=%02x got=%02x",
                                                  static_cast<unsigned long long>(base + off), r[off], mem.base[base + off]);
                                    diff = mbuf;
                                    break;
                                }
                            }
                        }
                        if (diff.empty() && !cfg.backend_opts.hw_write_track) {
                            for (u64 pg_i = 0; pg_i < sz / 4096; ++pg_i) {
                                if (!w && spec.has_hole && pg_i == kMHolePage) continue;
                                if (std::memcmp(r.data() + pg_i * 4096, b0.data() + pg_i * 4096, 4096) == 0) continue;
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
                    }
                    break;  // move on to next program after first failing state
                }
            }
        }
        t_fctx.arena = nullptr;
        t_fctx.membase = nullptr;
    };

    std::vector<std::thread> workers;
    workers.reserve(nthreads);
    for (int t = 0; t < nthreads; ++t) workers.emplace_back(worker_fn, t);
    for (auto& th : workers) th.join();

    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    const u64 progs = stats.programs.load();
    const u64 comp  = stats.compiled.load();
    const u64 execs = stats.executions.load();
    const u64 fails = stats.failures.load();
    const u64 recs  = stats.recoveries.load();
    const u64 hles  = stats.hle_verified.load();

    std::printf("\n=== MASSIVE FUZZ SUMMARY (%.2fs) ===\n", elapsed);
    std::printf("  programs=%llu compiled=%llu executions=%llu (%.0f exec/s) failures=%llu fault_recoveries=%llu hle_fast=%llu\n",
                static_cast<unsigned long long>(progs), static_cast<unsigned long long>(comp),
                static_cast<unsigned long long>(execs), elapsed > 0 ? execs / elapsed : 0.0,
                static_cast<unsigned long long>(fails), static_cast<unsigned long long>(recs),
                static_cast<unsigned long long>(hles));
    for (const auto& [m, c] : stats.mode_execs) {
        std::printf("  mode %-12s %llu verified executions\n", m.c_str(), static_cast<unsigned long long>(c));
    }
    std::vector<std::pair<u64, std::string>> sk;
    for (const auto& [k, v] : stats.skips) sk.emplace_back(v, k);
    std::sort(sk.rbegin(), sk.rend());
    for (size_t i = 0; i < sk.size() && i < 15; ++i) {
        std::printf("  skip %7llu  %s\n", static_cast<unsigned long long>(sk[i].first), sk[i].second.c_str());
    }
    return fails ? 3 : 0;
}

}  // namespace C20
