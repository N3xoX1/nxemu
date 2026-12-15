// SPDX-License-Identifier: GPL-2.0-or-later
// Fastmem fault recovery for AOT code: one table entry per guest load/store, no per-site code.
// The fault handler redoes the access through a memory callback and fixes the host registers.
#pragma once

#include <cstdint>
#include <cstring>

#if (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
#ifdef __APPLE__
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#endif

namespace NxCpu::Aot::Fault {

enum Kind : uint8_t {
    RetryCopy = 7,   // retry a native copy or single-page probe in the scalar guest routine
    LoadGpr = 0,     // data = destination GPR (zero-extended like movzx / mov r32)
    LoadXmm = 1,     // data = destination XMM (vmovd / vmovq / vmovups)
    StoreGpr = 2,    // data = source GPR, low `bytes`
    StoreXmm = 3,    // data = source XMM, low `bytes`
    StoreXmmHi = 4,  // data = source XMM, high quadword (vpextrq 1)
    StoreImm = 5,    // imm = value
    ExclStore = 6,   // lock cmpxchg [va], data with rax = expected; sets ZF when stored
    StoreXmmLane = 8,// data = source XMM, imm = byte offset (0..15) of lane
    HleCopy = 9,     // finish memcpy(rbx, rbp, rsi) in the memory callback: imm = offset after the copy,
                     // resume_offset = scalar guest routine when the callback declines
    HleFill = 10,    // same for memset(rbx, bpl, rsi)
};

// Stable name of an access across two compilations of one function, 0 = none
constexpr uint32_t kSiteHle = 0x7FFFFFFF;
constexpr uint32_t kSiteChecked = 0x80000000;  // the code tests for a GPU-held page before this access

constexpr uint32_t SiteId(uint64_t block_offset, uint32_t op) {
    return (static_cast<uint32_t>((block_offset >> 2) & 0xFFFFF) << 11 | (op & 0x7FF)) + 1;
}

struct Site {
    uint32_t host_offset = 0;    // faulting instruction, from the code blob start
    uint32_t resume_offset = 0;  // next instruction
    uint8_t kind = 0;
    uint8_t bytes = 0;
    uint8_t va_reg = 0;    // host GPR index of the guest address (r14 + va + disp)
    uint8_t data_reg = 0;  // host GPR or XMM index
    int32_t disp = 0;
    uint32_t imm = 0;
    uint32_t id = 0;       // SiteId, kSiteChecked
};

// Memory callback stored in the guest state (`mem_fallback`): buf[0..1] holds the data.
// info = bytes | 0x100 (write) | 0x200 (exclusive write: buf[0] = value, buf[1] = expected,
// buf[1] = 1 on return when stored) | kInfoCopy (buf = source, size) | kInfoFill (buf = byte, size).
// Returns 0 on success.
using MemFallbackFn = uint32_t (*)(void* state, uint64_t vaddr, uint64_t info, uint64_t* buf);
constexpr int kStMemFallbackOffset = 880;
constexpr uint64_t kInfoCopy = 0x400;
constexpr uint64_t kInfoFill = 0x800;

// Ctx is the Windows x64 CONTEXT (a template, so this header needs no windows.h).
template <class Ctx>
decltype(Ctx::Rax)& Gpr(Ctx& ctx, int idx) {
    return (&ctx.Rax)[idx];  // Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi, R8..R15 (x86 encoding order)
}
template <class Ctx>
decltype(Ctx::Xmm0)& Xmm(Ctx& ctx, int idx) {
    return (&ctx.Xmm0)[idx];
}

// Redoes the access of `site` with the registers of `ctx`, then moves Rip past it.
// `code_base` is where the blob was placed. Returns false if the callback failed.
template <class Ctx>
bool Emulate(Ctx& ctx, const Site& site, uintptr_t code_base) {
    if (site.kind == RetryCopy) {
        ctx.Rip = code_base + site.resume_offset;
        return true;
    }
    const uint8_t* state = reinterpret_cast<uint8_t*>(ctx.R15);
    MemFallbackFn fb = nullptr;
    std::memcpy(&fb, state + kStMemFallbackOffset, sizeof(fb));
    if (fb == nullptr) {
        return false;
    }
    if (site.kind == HleCopy || site.kind == HleFill) {
        uint64_t args[2]{static_cast<uint64_t>(ctx.Rbp), static_cast<uint64_t>(ctx.Rsi)};
        const bool done = fb(const_cast<uint8_t*>(state), ctx.Rbx, site.kind == HleCopy ? kInfoCopy : kInfoFill, args) == 0;
        ctx.Rip = code_base + (done ? site.imm : site.resume_offset);
        return true;
    }
    const uint64_t va = Gpr(ctx, site.va_reg) + static_cast<int64_t>(site.disp);
    const int bytes = site.bytes;
    const uint64_t mask = bytes >= 8 ? ~uint64_t{0} : ((uint64_t{1} << (bytes * 8)) - 1);
    uint64_t buf[2]{};
    switch (site.kind) {
    case LoadGpr:
    case LoadXmm:
        if (fb(const_cast<uint8_t*>(state), va, static_cast<uint64_t>(bytes), buf) != 0) return false;
        if (site.kind == LoadGpr) {
            Gpr(ctx, site.data_reg) = buf[0] & mask;
        } else {
            decltype(Ctx::Xmm0)& x = Xmm(ctx, site.data_reg);
            x.Low = buf[0] & mask;
            x.High = bytes == 16 ? static_cast<int64_t>(buf[1]) : 0;
        }
        break;
    case StoreGpr:
        buf[0] = Gpr(ctx, site.data_reg) & mask;
        if (fb(const_cast<uint8_t*>(state), va, static_cast<uint64_t>(bytes) | 0x100, buf) != 0) return false;
        break;
    case StoreXmm:
    case StoreXmmHi: {
        const decltype(Ctx::Xmm0)& x = Xmm(ctx, site.data_reg);
        if (site.kind == StoreXmmHi) {
            buf[0] = static_cast<uint64_t>(x.High);
        } else {
            buf[0] = x.Low & mask;
            buf[1] = static_cast<uint64_t>(x.High);
        }
        if (fb(const_cast<uint8_t*>(state), va, static_cast<uint64_t>(bytes) | 0x100, buf) != 0) return false;
        break;
    }
    case StoreXmmLane: {
        const decltype(Ctx::Xmm0)& x = Xmm(ctx, site.data_reg);
        uint8_t raw[16];
        std::memcpy(raw, &x.Low, 8);
        std::memcpy(raw + 8, &x.High, 8);
        const uint32_t off = site.imm;
        if (off + static_cast<uint32_t>(bytes) > 16u) return false;
        std::memcpy(&buf[0], raw + off, static_cast<size_t>(bytes));
        if (fb(const_cast<uint8_t*>(state), va, static_cast<uint64_t>(bytes) | 0x100, buf) != 0) return false;
        break;
    }
    case StoreImm:
        buf[0] = site.imm & mask;
        if (fb(const_cast<uint8_t*>(state), va, static_cast<uint64_t>(bytes) | 0x100, buf) != 0) return false;
        break;
    case ExclStore:
        buf[0] = Gpr(ctx, site.data_reg) & mask;
        buf[1] = ctx.Rax & mask;
        if (fb(const_cast<uint8_t*>(state), va, static_cast<uint64_t>(bytes) | 0x200, buf) != 0) return false;
        // Only ZF is read after the cmpxchg (setne)
        ctx.EFlags = buf[1] == 1 ? (ctx.EFlags | 0x40u) : (ctx.EFlags & ~0x40u);
        break;
    default:
        return false;
    }
    ctx.Rip = code_base + site.resume_offset;
    return true;
}

// Portable x86-64 register context matching the Windows CONTEXT field layout
// expected by Emulate() (x86 GPR encoding order: Rax..Rdi, R8..R15).
struct PortableXmm {
    uint64_t Low = 0;
    int64_t High = 0;
};

struct PortableContext {
    uint64_t Rax = 0, Rcx = 0, Rdx = 0, Rbx = 0, Rsp = 0, Rbp = 0, Rsi = 0, Rdi = 0;
    uint64_t R8 = 0, R9 = 0, R10 = 0, R11 = 0, R12 = 0, R13 = 0, R14 = 0, R15 = 0;
    uint64_t Rip = 0;
    uint64_t EFlags = 0;
    PortableXmm Xmm0{}, Xmm1{}, Xmm2{}, Xmm3{}, Xmm4{}, Xmm5{}, Xmm6{}, Xmm7{};
    PortableXmm Xmm8{}, Xmm9{}, Xmm10{}, Xmm11{}, Xmm12{}, Xmm13{}, Xmm14{}, Xmm15{};
};

#if (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
inline bool EmulatePosix(ucontext_t& uc, const Site& site, uintptr_t code_base) {
    PortableContext ctx{};
#if defined(__linux__)
    static constexpr int kLinuxGpr[16] = {
        REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
        REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15,
    };
    const gregset_t& gregs = uc.uc_mcontext.gregs;
    for (int i = 0; i < 16; ++i) {
        Gpr(ctx, i) = static_cast<uint64_t>(gregs[kLinuxGpr[i]]);
    }
    ctx.Rip = static_cast<uint64_t>(gregs[REG_RIP]);
    ctx.EFlags = static_cast<uint32_t>(gregs[REG_EFL]);
    if (uc.uc_mcontext.fpregs != nullptr) {
        for (int i = 0; i < 16; ++i) {
            std::memcpy(&Xmm(ctx, i), &uc.uc_mcontext.fpregs->_xmm[i], 16);
        }
    }
#elif defined(__APPLE__)
    decltype(uc.uc_mcontext->__ss)& ss = uc.uc_mcontext->__ss;
    decltype(uc.uc_mcontext->__fs)& fs = uc.uc_mcontext->__fs;
    ctx.Rax = ss.__rax; ctx.Rcx = ss.__rcx; ctx.Rdx = ss.__rdx; ctx.Rbx = ss.__rbx;
    ctx.Rsp = ss.__rsp; ctx.Rbp = ss.__rbp; ctx.Rsi = ss.__rsi; ctx.Rdi = ss.__rdi;
    ctx.R8  = ss.__r8;  ctx.R9  = ss.__r9;  ctx.R10 = ss.__r10; ctx.R11 = ss.__r11;
    ctx.R12 = ss.__r12; ctx.R13 = ss.__r13; ctx.R14 = ss.__r14; ctx.R15 = ss.__r15;
    ctx.Rip = ss.__rip;
    ctx.EFlags = static_cast<uint32_t>(ss.__rflags);
    decltype(fs.__fpu_xmm0)* xmm_ptrs[16] = {
        &fs.__fpu_xmm0,  &fs.__fpu_xmm1,  &fs.__fpu_xmm2,  &fs.__fpu_xmm3,
        &fs.__fpu_xmm4,  &fs.__fpu_xmm5,  &fs.__fpu_xmm6,  &fs.__fpu_xmm7,
        &fs.__fpu_xmm8,  &fs.__fpu_xmm9,  &fs.__fpu_xmm10, &fs.__fpu_xmm11,
        &fs.__fpu_xmm12, &fs.__fpu_xmm13, &fs.__fpu_xmm14, &fs.__fpu_xmm15,
    };
    for (int i = 0; i < 16; ++i) {
        std::memcpy(&Xmm(ctx, i), xmm_ptrs[i], 16);
    }
#endif

    if (!Emulate(ctx, site, code_base)) {
        return false;
    }

#if defined(__linux__)
    gregset_t& out_gregs = uc.uc_mcontext.gregs;
    out_gregs[REG_RIP] = static_cast<greg_t>(ctx.Rip);
    out_gregs[REG_EFL] = static_cast<greg_t>((static_cast<uint64_t>(out_gregs[REG_EFL]) & ~uint64_t{0xFFFFFFFFu}) | ctx.EFlags);
    if (site.kind == LoadGpr && site.data_reg < 16) {
        out_gregs[kLinuxGpr[site.data_reg]] = static_cast<greg_t>(Gpr(ctx, site.data_reg));
    } else if (site.kind == LoadXmm && site.data_reg < 16 && uc.uc_mcontext.fpregs != nullptr) {
        std::memcpy(&uc.uc_mcontext.fpregs->_xmm[site.data_reg], &Xmm(ctx, site.data_reg), 16);
    }
#elif defined(__APPLE__)
    ss.__rip = ctx.Rip;
    ss.__rflags = (ss.__rflags & ~uint64_t{0xFFFFFFFFu}) | ctx.EFlags;
    if (site.kind == LoadGpr && site.data_reg < 16) {
        uint64_t* gpr_ptrs[16] = {
            &ss.__rax, &ss.__rcx, &ss.__rdx, &ss.__rbx, &ss.__rsp, &ss.__rbp, &ss.__rsi, &ss.__rdi,
            &ss.__r8,  &ss.__r9,  &ss.__r10, &ss.__r11, &ss.__r12, &ss.__r13, &ss.__r14, &ss.__r15,
        };
        *gpr_ptrs[site.data_reg] = Gpr(ctx, site.data_reg);
    } else if (site.kind == LoadXmm && site.data_reg < 16) {
        std::memcpy(xmm_ptrs[site.data_reg], &Xmm(ctx, site.data_reg), 16);
    }
#endif
    return true;
}
#endif

}  // namespace NxCpu::Aot::Fault
