// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Both the harness and nxemu-cpu use this bounded interpreter to screen native
// memcpy/memset candidates. The samples are a heuristic, not a proof of equivalence.
#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>
#include <vector>

#include "dynarmic/ir/opcodes.h"

namespace NxCpu::Aot::IrInterp {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

// Flat guest memory window for a test run
struct Window {
    u64 base = 0;
    std::vector<u8> bytes;
    bool writable = false;
    bool Contains(u64 a, u64 n) const { return a >= base && n <= bytes.size() && a - base <= bytes.size() - n; }
};

struct State {
    u64 x[31]{};
    u64 sp = 0;
    u32 nzcv = 0;  // ARM layout: N 31, Z 30, C 29, V 28
    u64 v[32][2]{};
    std::vector<Window> mem;
    bool enforce_memcpy_bounds = true;
    bool (*ro_read)(void*, u64, void*, size_t) = nullptr;
    void* ro_ctx = nullptr;
    u64 return_target = 0;
    // Accumulate both outcomes of each conditional across all samples. Keep
    // scratch capacity between runs, including the hundreds of short tails.
    std::vector<u8> coverage;
    std::vector<int> successors;  // resolved lazily across probes of the same function
    std::vector<u64> val, hi;
    std::vector<u32> flags;

    bool CoveredAllEdges() const {
        for (u8 mask : coverage) {
            if (mask != 3) return false;
        }
        return !coverage.empty();
    }

    // Like CoveredAllEdges(), but excuses LLVM's unreachable 8th/16th/32nd unrolled
    // alignment-prologue tail (e.g. nnSdk strlen / memchr where `while (p & 7)` is unrolled
    // 8 times so the 8th `(p + 7) & 7 == 0` check is mathematically always true).
    template <typename FunctionIR, typename BlockKindT>
    bool CoveredAllEdgesExceptDeadAlign(const FunctionIR& fn) const {
        using Op = Dynarmic::IR::Opcode;
        constexpr u16 kAnd64 = static_cast<u16>(Op::And64);
        constexpr u16 kAnd32 = static_cast<u16>(Op::And32);
        const size_t nb = fn.blocks.size();
        if (nb == 0 || coverage.size() != nb) return false;
        const auto find_blk = [&](u64 pc) -> int {
            for (size_t i = 0; i < nb; ++i) {
                if (fn.blocks[i].pc == pc) return static_cast<int>(i);
            }
            return -1;
        };
        const auto is_align_test_block = [&](size_t bi) -> bool {
            const typename decltype(fn.blocks)::value_type& b = fn.blocks[bi];
            const u32 end = b.first_inst + b.num_insts;
            for (u32 k = b.first_inst; k < end; ++k) {
                const typename decltype(fn.insts)::value_type& i = fn.insts[k];
                if ((i.opcode == kAnd64 || i.opcode == kAnd32) && i.args[1].kind == 2) {
                    const u64 m = i.args[1].imm;
                    if (m == 7u || m == 15u || m == 31u) return true;
                }
            }
            return false;
        };
        std::vector<bool> dead_excused(nb, false);
        std::vector<size_t> work;
        for (size_t bi = 0; bi < nb; ++bi) {
            const u8 m = coverage[bi];
            if (m == 3 || m == 0) continue;
            const typename decltype(fn.blocks)::value_type& b = fn.blocks[bi];
            const BlockKindT bk = static_cast<BlockKindT>(b.kind);
            if (bk != BlockKindT::Cond && bk != BlockKindT::CheckBit) return false;
            const unsigned untaken = (m == 1) ? 1u : 0u;
            const int dst = find_blk(b.succ[untaken]);
            if (dst < 0 || coverage[static_cast<size_t>(dst)] != 0) return false;
            if (!is_align_test_block(bi)) return false;
            if (!dead_excused[static_cast<size_t>(dst)]) {
                dead_excused[static_cast<size_t>(dst)] = true;
                work.push_back(static_cast<size_t>(dst));
            }
        }
        // Propagate dead_excused through small non-looping dead alignment tail blocks.
        for (size_t wi = 0; wi < work.size(); ++wi) {
            const size_t bi = work[wi];
            const typename decltype(fn.blocks)::value_type& b = fn.blocks[bi];
            if (b.num_insts > 48) return false;
            const BlockKindT bk = static_cast<BlockKindT>(b.kind);
            if (bk == BlockKindT::Return) return false;
            const int ns = (bk == BlockKindT::Jump) ? 1 : (bk == BlockKindT::Cond || bk == BlockKindT::CheckBit) ? 2 : 0;
            for (int s = 0; s < ns; ++s) {
                const int dst = find_blk(b.succ[s]);
                if (dst < 0) return false;
                if (coverage[static_cast<size_t>(dst)] == 0 && !dead_excused[static_cast<size_t>(dst)]) {
                    dead_excused[static_cast<size_t>(dst)] = true;
                    work.push_back(static_cast<size_t>(dst));
                }
            }
        }
        for (size_t bi = 0; bi < nb; ++bi) {
            if (coverage[bi] == 0 && !dead_excused[bi]) return false;
        }
        return true;
    }
};

struct RoReader {
    bool (*read)(void*, u64, void*, size_t) = nullptr;
    void* ctx = nullptr;
};

namespace Detail {

using Op = Dynarmic::IR::Opcode;
constexpr u16 O(Op o) { return static_cast<u16>(o); }

inline bool CondHolds(u32 cond, u32 nzcv) {
    const bool n = (nzcv >> 31) & 1, z = (nzcv >> 30) & 1, c = (nzcv >> 29) & 1, v = (nzcv >> 28) & 1;
    bool r = false;
    switch (cond >> 1) {
    case 0: r = z; break;
    case 1: r = c; break;
    case 2: r = n; break;
    case 3: r = v; break;
    case 4: r = c && !z; break;
    case 5: r = n == v; break;
    case 6: r = !z && n == v; break;
    default: return true;  // AL, NV
    }
    return (cond & 1) ? !r : r;
}

inline u32 ArithFlags(u64 a, u64 b, u64 carry, bool is64) {
    if (is64) {
        const u64 r = a + b + carry;
        const bool c = (r < a) || (carry && r == a);
        const bool v = ((~(a ^ b) & (a ^ r)) >> 63) & 1;
        return (u32((r >> 63) & 1) << 31) | (u32(r == 0) << 30) | (u32(c) << 29) | (u32(v) << 28);
    }
    const u32 a32 = u32(a), b32 = u32(b);
    const u64 wide = u64(a32) + u64(b32) + carry;
    const u32 r = u32(wide);
    const bool c = (wide >> 32) & 1;
    const bool v = ((~(a32 ^ b32) & (a32 ^ r)) >> 31) & 1;
    return (u32((r >> 31) & 1) << 31) | (u32(r == 0) << 30) | (u32(c) << 29) | (u32(v) << 28);
}

inline u32 LogicFlags(u64 r, bool is64) {
    const u64 m = is64 ? r : u64(u32(r));
    const u64 top = is64 ? (m >> 63) : (m >> 31);
    return (u32(top & 1) << 31) | (u32(m == 0) << 30);
}

}  // namespace Detail

// Runs `fn` from its entry block until a Return block ends. False when the function uses an
// operation outside the supported subset, touches memory outside the windows, leaves through
// anything but a Return, or runs longer than `max_steps` instructions.
template <typename FunctionIR, typename BlockKindT>
bool Run(const FunctionIR& fn, State& st, u64 max_steps) {
    using namespace Detail;
    std::vector<u64>& val = st.val;
    std::vector<u64>& hi = st.hi;
    std::vector<u32>& flags = st.flags;
    val.assign(fn.insts.size(), 0);
    hi.assign(fn.insts.size(), 0);
    flags.assign(fn.insts.size(), 0);
    st.coverage.resize(fn.blocks.size(), 0);
    const u64 dst = st.x[0], src = st.x[1], len = st.x[2];
    const auto arg = [&](const auto& i, int k) -> u64 { return i.args[k].kind == 1 ? val[i.args[k].ref] : i.args[k].imm; };
    st.successors.resize(2 * fn.blocks.size(), -1);
    const auto successor = [&](int block, unsigned edge) -> int {
        int& cached = st.successors[2 * static_cast<size_t>(block) + edge];
        const u64 pc = fn.blocks[block].succ[edge];
        if (cached >= 0 && fn.blocks[cached].pc == pc) return cached;
        for (size_t b = 0; b < fn.blocks.size(); ++b) {
            if (fn.blocks[b].pc == pc) {
                cached = static_cast<int>(b);
                return cached;
            }
        }
        return -1;
    };
    const auto win = [&](u64 a, u64 n, bool write) -> u8* {
        // Reject even transient out-of-bounds stores and overreads, which
        // comparing only the final image (including guards) cannot detect.
        if (st.enforce_memcpy_bounds && (n > len || a - (write ? dst : src) > len - n)) return nullptr;
        for (Window& w : st.mem) {
            if (w.Contains(a, n)) {
                return (write && !w.writable) ? nullptr : w.bytes.data() + (a - w.base);
            }
        }
        return nullptr;
    };
    int bi = fn.blocks.empty() ? -1 : 0;
    u64 steps = 0;
    while (bi >= 0) {
        if (++steps > max_steps) return false; // also bound cycles of empty blocks
        u8& seen = st.coverage[static_cast<size_t>(bi)];
        const typename decltype(fn.blocks)::value_type& b = fn.blocks[static_cast<size_t>(bi)];
        for (u32 k = b.first_inst; k < b.first_inst + b.num_insts; ++k) {
            if (++steps > max_steps) return false;
            const typename decltype(fn.insts)::value_type& i = fn.insts[k];
            u64 r = 0;
            switch (static_cast<Op>(i.opcode)) {
            case Op::Void: case Op::A64SetPC: case Op::PushRSB: case Op::A64SetCheckBit: break;
            case Op::Identity: r = arg(i, 0); hi[k] = i.args[0].kind == 1 ? hi[i.args[0].ref] : 0; flags[k] = i.args[0].kind == 1 ? flags[i.args[0].ref] : 0; break;
            case Op::A64GetX: r = st.x[i.args[0].imm]; break;
            case Op::A64GetW: r = u32(st.x[i.args[0].imm]); break;
            case Op::A64SetX: st.x[i.args[0].imm] = arg(i, 1); break;
            case Op::A64SetW: st.x[i.args[0].imm] = u32(arg(i, 1)); break;
            case Op::A64GetSP: r = st.sp; break;
            case Op::A64SetSP: st.sp = arg(i, 0); break;
            case Op::A64GetQ: {
                const u64 q = i.args[0].imm;
                if (q >= 32) return false;
                r = st.v[q][0];
                hi[k] = st.v[q][1];
                break;
            }
            case Op::A64SetQ: {
                const u64 q = i.args[0].imm;
                if (q >= 32) return false;
                st.v[q][0] = arg(i, 1);
                st.v[q][1] = i.args[1].kind == 1 ? hi[i.args[1].ref] : 0;
                break;
            }
            case Op::A64GetD: {
                const u64 q = i.args[0].imm;
                if (q >= 32) return false;
                r = st.v[q][0];
                break;
            }
            case Op::A64SetD: {
                const u64 q = i.args[0].imm;
                if (q >= 32) return false;
                st.v[q][0] = arg(i, 1);
                st.v[q][1] = 0;
                break;
            }
            case Op::A64GetS: {
                const u64 q = i.args[0].imm;
                if (q >= 32) return false;
                r = u32(st.v[q][0]);
                break;
            }
            case Op::A64SetS: {
                const u64 q = i.args[0].imm;
                if (q >= 32) return false;
                st.v[q][0] = u32(arg(i, 1));
                st.v[q][1] = 0;
                break;
            }
            case Op::VectorGetElement64: {
                const u64 lane = arg(i, 1);
                if (lane >= 2) return false;
                r = lane == 0 ? arg(i, 0) : (i.args[0].kind == 1 ? hi[i.args[0].ref] : 0);
                break;
            }
            case Op::VectorGetElement32: {
                const u64 lane = arg(i, 1);
                if (lane >= 4) return false;
                const u64 w = lane < 2 ? arg(i, 0) : (i.args[0].kind == 1 ? hi[i.args[0].ref] : 0);
                r = u32(w >> ((lane & 1) * 32));
                break;
            }
            case Op::VectorBroadcast8: {
                r = u8(arg(i, 0)) * 0x0101010101010101ull;
                hi[k] = r;
                break;
            }
            case Op::VectorBroadcast64: {
                const u64 v64 = arg(i, 0);
                r = v64;
                hi[k] = v64;
                break;
            }
            case Op::ZeroExtendLongToQuad: r = arg(i, 0); hi[k] = 0; break;
            case Op::A64GetCFlag: r = (st.nzcv >> 29) & 1; break;
            case Op::A64GetNZCVRaw: r = st.nzcv; break;
            case Op::A64SetNZCVRaw: st.nzcv = u32(arg(i, 0)) & 0xF0000000u; break;
            case Op::A64SetNZCV: st.nzcv = u32(arg(i, 0)); break;
            case Op::GetNZCVFromOp: r = i.args[0].kind == 1 ? flags[i.args[0].ref] : 0; break;
            case Op::GetCarryFromOp: r = i.args[0].kind == 1 ? (flags[i.args[0].ref] >> 29) & 1 : 0; break;
            case Op::GetOverflowFromOp: r = i.args[0].kind == 1 ? (flags[i.args[0].ref] >> 28) & 1 : 0; break;
            case Op::GetCFlagFromNZCV: r = (arg(i, 0) >> 29) & 1; break;
            case Op::Add32: case Op::Add64: case Op::Sub32: case Op::Sub64: {
                const bool is64 = i.opcode == O(Op::Add64) || i.opcode == O(Op::Sub64);
                const bool sub = i.opcode == O(Op::Sub32) || i.opcode == O(Op::Sub64);
                const u64 a = arg(i, 0), c = arg(i, 2) & 1;
                const u64 bb = sub ? ~arg(i, 1) : arg(i, 1);
                const u64 a2 = is64 ? a : u32(a), b2 = is64 ? bb : u32(bb);
                r = a2 + b2 + c;
                if (!is64) r = u32(r);
                flags[k] = ArithFlags(a2, b2, c, is64);
                break;
            }
            case Op::And32: r = u32(arg(i, 0) & arg(i, 1)); flags[k] = LogicFlags(r, false); break;
            case Op::And64: r = arg(i, 0) & arg(i, 1); flags[k] = LogicFlags(r, true); break;
            case Op::AndNot32: r = u32(arg(i, 0) & ~arg(i, 1)); flags[k] = LogicFlags(r, false); break;
            case Op::AndNot64: r = arg(i, 0) & ~arg(i, 1); flags[k] = LogicFlags(r, true); break;
            case Op::Mul32: r = u32(arg(i, 0) * arg(i, 1)); break;
            case Op::Mul64: r = arg(i, 0) * arg(i, 1); break;
            case Op::Or32: r = u32(arg(i, 0) | arg(i, 1)); break;
            case Op::Or64: r = arg(i, 0) | arg(i, 1); break;
            case Op::Eor32: r = u32(arg(i, 0) ^ arg(i, 1)); break;
            case Op::Eor64: r = arg(i, 0) ^ arg(i, 1); break;
            case Op::Not32: r = u32(~arg(i, 0)); break;
            case Op::Not64: r = ~arg(i, 0); break;
            case Op::LogicalShiftLeft32: { const u64 s = arg(i, 1) & 0xFF; r = s >= 32 ? 0 : u32(arg(i, 0) << s); break; }
            case Op::LogicalShiftLeft64: { const u64 s = arg(i, 1) & 0xFF; r = s >= 64 ? 0 : arg(i, 0) << s; break; }
            case Op::LogicalShiftRight32: { const u64 s = arg(i, 1) & 0xFF; r = s >= 32 ? 0 : u32(arg(i, 0)) >> s; break; }
            case Op::LogicalShiftRight64: { const u64 s = arg(i, 1) & 0xFF; r = s >= 64 ? 0 : arg(i, 0) >> s; break; }
            case Op::ArithmeticShiftRight32: { const u64 s = arg(i, 1) & 0xFF; r = u32(static_cast<std::int32_t>(u32(arg(i, 0))) >> (s >= 32 ? 31 : s)); break; }
            case Op::ArithmeticShiftRight64: { const u64 s = arg(i, 1) & 0xFF; r = u64(static_cast<std::int64_t>(arg(i, 0)) >> (s >= 64 ? 63 : s)); break; }
            case Op::RotateRight32: { const u32 s = u32(arg(i, 1)) & 31; const u32 a = u32(arg(i, 0)); r = s ? u32((a >> s) | (a << (32 - s))) : a; break; }
            case Op::RotateRight64: { const u32 s = u32(arg(i, 1)) & 63; const u64 a = arg(i, 0); r = s ? (a >> s) | (a << (64 - s)) : a; break; }
            case Op::LogicalShiftLeftMasked32: r = u32(arg(i, 0) << (arg(i, 1) & 31)); break;
            case Op::LogicalShiftLeftMasked64: r = arg(i, 0) << (arg(i, 1) & 63); break;
            case Op::LogicalShiftRightMasked32: r = u32(arg(i, 0)) >> (arg(i, 1) & 31); break;
            case Op::LogicalShiftRightMasked64: r = arg(i, 0) >> (arg(i, 1) & 63); break;
            case Op::LeastSignificantWord: r = u32(arg(i, 0)); break;
            case Op::LeastSignificantHalf: r = u16(arg(i, 0)); break;
            case Op::LeastSignificantByte: r = u8(arg(i, 0)); break;
            case Op::MostSignificantWord: r = arg(i, 0) >> 32; break;
            case Op::ZeroExtendByteToWord: case Op::ZeroExtendByteToLong: r = u8(arg(i, 0)); break;
            case Op::ZeroExtendHalfToWord: case Op::ZeroExtendHalfToLong: r = u16(arg(i, 0)); break;
            case Op::ZeroExtendWordToLong: r = u32(arg(i, 0)); break;
            case Op::SignExtendByteToWord: r = u32(static_cast<std::int32_t>(static_cast<std::int8_t>(arg(i, 0)))); break;
            case Op::SignExtendHalfToWord: r = u32(static_cast<std::int32_t>(static_cast<std::int16_t>(arg(i, 0)))); break;
            case Op::SignExtendByteToLong: r = u64(static_cast<std::int64_t>(static_cast<std::int8_t>(arg(i, 0)))); break;
            case Op::SignExtendHalfToLong: r = u64(static_cast<std::int64_t>(static_cast<std::int16_t>(arg(i, 0)))); break;
            case Op::SignExtendWordToLong: r = u64(static_cast<std::int64_t>(static_cast<std::int32_t>(arg(i, 0)))); break;
            case Op::IsZero32: r = u32(arg(i, 0)) == 0; break;
            case Op::IsZero64: r = arg(i, 0) == 0; break;
            case Op::TestBit: r = (arg(i, 0) >> (arg(i, 1) & 63)) & 1; break;
            case Op::NZCVFromPackedFlags: r = u32(arg(i, 0)); break;
            case Op::ConditionalSelect32: r = u32(CondHolds(u32(arg(i, 0)), st.nzcv) ? arg(i, 1) : arg(i, 2)); break;
            case Op::ConditionalSelect64: r = CondHolds(u32(arg(i, 0)), st.nzcv) ? arg(i, 1) : arg(i, 2); break;
            case Op::ConditionalSelectNZCV: r = u32(CondHolds(u32(arg(i, 0)), st.nzcv) ? arg(i, 1) : arg(i, 2)); break;
            case Op::Pack2x32To1x64: r = u64(u32(arg(i, 0))) | (u64(u32(arg(i, 1))) << 32); break;
            case Op::A64ReadMemory8: case Op::A64ReadMemory16: case Op::A64ReadMemory32: case Op::A64ReadMemory64: case Op::A64ReadMemory128: {
                const u64 n = i.opcode == O(Op::A64ReadMemory8) ? 1 : i.opcode == O(Op::A64ReadMemory16) ? 2 : i.opcode == O(Op::A64ReadMemory32) ? 4 : i.opcode == O(Op::A64ReadMemory64) ? 8 : 16;
                const u64 addr = arg(i, 1);
                const u8* p = win(addr, n, false);
                if (p) {
                    std::memcpy(&r, p, n > 8 ? 8 : n);
                    if (n == 16) std::memcpy(&hi[k], p + 8, 8);
                } else if (st.ro_read) {
                    u8 tmp[16]{};
                    if (!st.ro_read(st.ro_ctx, addr, tmp, static_cast<size_t>(n))) return false;
                    std::memcpy(&r, tmp, n > 8 ? 8 : n);
                    if (n == 16) std::memcpy(&hi[k], tmp + 8, 8);
                } else {
                    return false;
                }
                break;
            }
            case Op::ByteReverseHalf: {
                const u16 v16 = static_cast<u16>(arg(i, 0));
                r = static_cast<u16>((v16 >> 8) | (v16 << 8));
                break;
            }
            case Op::ByteReverseWord: {
                const u32 v32 = u32(arg(i, 0));
                r = ((v32 & 0x000000FFu) << 24) | ((v32 & 0x0000FF00u) << 8) |
                    ((v32 & 0x00FF0000u) >> 8) | ((v32 & 0xFF000000u) >> 24);
                break;
            }
            case Op::ByteReverseDual: {
                const u64 v64 = arg(i, 0);
                r = ((v64 & 0x00000000000000FFull) << 56) | ((v64 & 0x000000000000FF00ull) << 40) |
                    ((v64 & 0x0000000000FF0000ull) << 24) | ((v64 & 0x00000000FF000000ull) << 8) |
                    ((v64 & 0x000000FF00000000ull) >> 8) | ((v64 & 0x0000FF0000000000ull) >> 24) |
                    ((v64 & 0x00FF000000000000ull) >> 40) | ((v64 & 0xFF00000000000000ull) >> 56);
                break;
            }
            case Op::CountLeadingZeros32: r = static_cast<u32>(std::countl_zero(u32(arg(i, 0)))); break;
            case Op::CountLeadingZeros64: r = static_cast<u64>(std::countl_zero(arg(i, 0))); break;
            case Op::ZeroVector: r = 0; hi[k] = 0; break;
            case Op::VectorZeroUpper: r = arg(i, 0); hi[k] = 0; break;
            case Op::VectorBroadcast32: {
                const u64 v32 = u32(arg(i, 0));
                r = v32 | (v32 << 32);
                hi[k] = r;
                break;
            }
            case Op::VectorAnd: {
                const u64 a1 = i.args[0].kind == 1 ? hi[i.args[0].ref] : 0;
                const u64 b1 = i.args[1].kind == 1 ? hi[i.args[1].ref] : 0;
                r = arg(i, 0) & arg(i, 1);
                hi[k] = a1 & b1;
                break;
            }
            case Op::VectorOr: {
                const u64 a1 = i.args[0].kind == 1 ? hi[i.args[0].ref] : 0;
                const u64 b1 = i.args[1].kind == 1 ? hi[i.args[1].ref] : 0;
                r = arg(i, 0) | arg(i, 1);
                hi[k] = a1 | b1;
                break;
            }
            case Op::VectorEor: {
                const u64 a1 = i.args[0].kind == 1 ? hi[i.args[0].ref] : 0;
                const u64 b1 = i.args[1].kind == 1 ? hi[i.args[1].ref] : 0;
                r = arg(i, 0) ^ arg(i, 1);
                hi[k] = a1 ^ b1;
                break;
            }
            case Op::VectorAndNot: {
                const u64 a1 = i.args[0].kind == 1 ? hi[i.args[0].ref] : 0;
                const u64 b1 = i.args[1].kind == 1 ? hi[i.args[1].ref] : 0;
                r = arg(i, 0) & ~arg(i, 1);
                hi[k] = a1 & ~b1;
                break;
            }
            case Op::VectorEqual8: {
                u8 va[16], vb[16], vo[16];
                const u64 a0 = arg(i, 0), a1 = i.args[0].kind == 1 ? hi[i.args[0].ref] : 0;
                const u64 b0 = arg(i, 1), b1 = i.args[1].kind == 1 ? hi[i.args[1].ref] : 0;
                std::memcpy(va, &a0, 8); std::memcpy(va + 8, &a1, 8);
                std::memcpy(vb, &b0, 8); std::memcpy(vb + 8, &b1, 8);
                for (int j = 0; j < 16; ++j) vo[j] = (va[j] == vb[j]) ? 0xFFu : 0x00u;
                std::memcpy(&r, vo, 8); std::memcpy(&hi[k], vo + 8, 8);
                break;
            }
            case Op::VectorAdd8: case Op::VectorSub8: {
                u8 va[16], vb[16], vo[16];
                const u64 a0 = arg(i, 0), a1 = i.args[0].kind == 1 ? hi[i.args[0].ref] : 0;
                const u64 b0 = arg(i, 1), b1 = i.args[1].kind == 1 ? hi[i.args[1].ref] : 0;
                std::memcpy(va, &a0, 8); std::memcpy(va + 8, &a1, 8);
                std::memcpy(vb, &b0, 8); std::memcpy(vb + 8, &b1, 8);
                const bool is_add = i.opcode == O(Op::VectorAdd8);
                for (int j = 0; j < 16; ++j) vo[j] = static_cast<u8>(is_add ? va[j] + vb[j] : va[j] - vb[j]);
                std::memcpy(&r, vo, 8); std::memcpy(&hi[k], vo + 8, 8);
                break;
            }
            case Op::FPAbs32: r = u32(arg(i, 0)) & 0x7FFFFFFFu; break;
            case Op::FPAbs64: r = arg(i, 0) & 0x7FFFFFFFFFFFFFFFull; break;
            case Op::FPNeg32: r = u32(arg(i, 0)) ^ 0x80000000u; break;
            case Op::FPNeg64: r = arg(i, 0) ^ 0x8000000000000000ull; break;
            case Op::FPAdd32: case Op::FPSub32: case Op::FPMul32: case Op::FPDiv32: {
                const float fa = std::bit_cast<float>(u32(arg(i, 0)));
                const float fb = std::bit_cast<float>(u32(arg(i, 1)));
                const float fr = i.opcode == O(Op::FPAdd32) ? (fa + fb)
                               : i.opcode == O(Op::FPSub32) ? (fa - fb)
                               : i.opcode == O(Op::FPMul32) ? (fa * fb)
                                                            : (fa / fb);
                r = std::bit_cast<u32>(fr);
                break;
            }
            case Op::FPAdd64: case Op::FPSub64: case Op::FPMul64: case Op::FPDiv64: {
                const double da = std::bit_cast<double>(arg(i, 0));
                const double db = std::bit_cast<double>(arg(i, 1));
                const double dr = i.opcode == O(Op::FPAdd64) ? (da + db)
                                : i.opcode == O(Op::FPSub64) ? (da - db)
                                : i.opcode == O(Op::FPMul64) ? (da * db)
                                                             : (da / db);
                r = std::bit_cast<u64>(dr);
                break;
            }
            case Op::FPMulAdd32: case Op::FPMulSub32: {
                const float fa = std::bit_cast<float>(u32(arg(i, 0)));
                const float fb = std::bit_cast<float>(u32(arg(i, 1)));
                const float fc = std::bit_cast<float>(u32(arg(i, 2)));
                const float fr = std::fma(i.opcode == O(Op::FPMulSub32) ? -fb : fb, fc, fa);
                r = std::bit_cast<u32>(fr);
                break;
            }
            case Op::FPMulAdd64: case Op::FPMulSub64: {
                const double da = std::bit_cast<double>(arg(i, 0));
                const double db = std::bit_cast<double>(arg(i, 1));
                const double dc = std::bit_cast<double>(arg(i, 2));
                const double dr = std::fma(i.opcode == O(Op::FPMulSub64) ? -db : db, dc, da);
                r = std::bit_cast<u64>(dr);
                break;
            }
            case Op::FPSqrt32: r = std::bit_cast<u32>(std::sqrt(std::bit_cast<float>(u32(arg(i, 0))))); break;
            case Op::FPSqrt64: r = std::bit_cast<u64>(std::sqrt(std::bit_cast<double>(arg(i, 0)))); break;
            case Op::FPCompare32: {
                const float fa = std::bit_cast<float>(u32(arg(i, 0)));
                const float fb = std::bit_cast<float>(u32(arg(i, 1)));
                if (std::isnan(fa) || std::isnan(fb)) r = 0x30000000u;      // C=1, V=1
                else if (fa == fb) r = 0x60000000u;                         // Z=1, C=1
                else if (fa < fb) r = 0x80000000u;                          // N=1
                else r = 0x20000000u;                                       // C=1
                break;
            }
            case Op::FPCompare64: {
                const double da = std::bit_cast<double>(arg(i, 0));
                const double db = std::bit_cast<double>(arg(i, 1));
                if (std::isnan(da) || std::isnan(db)) r = 0x30000000u;
                else if (da == db) r = 0x60000000u;
                else if (da < db) r = 0x80000000u;
                else r = 0x20000000u;
                break;
            }
            case Op::FPSingleToDouble: r = std::bit_cast<u64>(static_cast<double>(std::bit_cast<float>(u32(arg(i, 0))))); break;
            case Op::FPDoubleToSingle: r = std::bit_cast<u32>(static_cast<float>(std::bit_cast<double>(arg(i, 0)))); break;
            case Op::FPFixedS32ToSingle: {
                if (arg(i, 1) != 0) return false;
                r = std::bit_cast<u32>(static_cast<float>(static_cast<std::int32_t>(u32(arg(i, 0)))));
                break;
            }
            case Op::FPFixedU32ToSingle: {
                if (arg(i, 1) != 0) return false;
                r = std::bit_cast<u32>(static_cast<float>(u32(arg(i, 0))));
                break;
            }
            case Op::FPFixedS32ToDouble: {
                if (arg(i, 1) != 0) return false;
                r = std::bit_cast<u64>(static_cast<double>(static_cast<std::int32_t>(u32(arg(i, 0)))));
                break;
            }
            case Op::FPFixedU32ToDouble: {
                if (arg(i, 1) != 0) return false;
                r = std::bit_cast<u64>(static_cast<double>(u32(arg(i, 0))));
                break;
            }
            case Op::FPFixedS64ToSingle: {
                if (arg(i, 1) != 0) return false;
                r = std::bit_cast<u32>(static_cast<float>(static_cast<std::int64_t>(arg(i, 0))));
                break;
            }
            case Op::FPFixedS64ToDouble: {
                if (arg(i, 1) != 0) return false;
                r = std::bit_cast<u64>(static_cast<double>(static_cast<std::int64_t>(arg(i, 0))));
                break;
            }
            case Op::FPSingleToFixedS32: {
                if (arg(i, 1) != 0) return false;
                const float fa = std::bit_cast<float>(u32(arg(i, 0)));
                if (std::isnan(fa)) { r = 0; break; }
                const u64 rm = arg(i, 2);
                const float fv = rm == 0 ? std::nearbyint(fa) : rm == 1 ? std::ceil(fa)
                               : rm == 2 ? std::floor(fa) : rm == 3 ? std::trunc(fa) : std::round(fa);
                if (fv >= 2147483648.0f) r = 0x7FFFFFFFu;
                else if (fv <= -2147483648.0f) r = 0x80000000u;
                else r = u32(static_cast<std::int32_t>(fv));
                break;
            }
            case Op::FPDoubleToFixedS32: {
                if (arg(i, 1) != 0) return false;
                const double da = std::bit_cast<double>(arg(i, 0));
                if (std::isnan(da)) { r = 0; break; }
                const u64 rm = arg(i, 2);
                const double dv = rm == 0 ? std::nearbyint(da) : rm == 1 ? std::ceil(da)
                                : rm == 2 ? std::floor(da) : rm == 3 ? std::trunc(da) : std::round(da);
                if (dv >= 2147483647.0) r = 0x7FFFFFFFu;
                else if (dv <= -2147483648.0) r = 0x80000000u;
                else r = u32(static_cast<std::int32_t>(dv));
                break;
            }
            case Op::FPRoundInt32: {
                const float fa = std::bit_cast<float>(u32(arg(i, 0)));
                const u64 rm = arg(i, 1);
                const float fv = rm == 0 ? std::nearbyint(fa) : rm == 1 ? std::ceil(fa)
                               : rm == 2 ? std::floor(fa) : rm == 3 ? std::trunc(fa) : std::round(fa);
                r = std::bit_cast<u32>(fv);
                break;
            }
            case Op::FPRoundInt64: {
                const double da = std::bit_cast<double>(arg(i, 0));
                const u64 rm = arg(i, 1);
                const double dv = rm == 0 ? std::nearbyint(da) : rm == 1 ? std::ceil(da)
                                : rm == 2 ? std::floor(da) : rm == 3 ? std::trunc(da) : std::round(da);
                r = std::bit_cast<u64>(dv);
                break;
            }
            case Op::A64WriteMemory8: case Op::A64WriteMemory16: case Op::A64WriteMemory32: case Op::A64WriteMemory64: case Op::A64WriteMemory128: {
                const u64 n = i.opcode == O(Op::A64WriteMemory8) ? 1 : i.opcode == O(Op::A64WriteMemory16) ? 2 : i.opcode == O(Op::A64WriteMemory32) ? 4 : i.opcode == O(Op::A64WriteMemory64) ? 8 : 16;
                u8* p = win(arg(i, 1), n, true);
                if (!p) return false;
                const u64 v = arg(i, 2);
                std::memcpy(p, &v, n > 8 ? 8 : n);
                if (n == 16) {
                    const u64 h = i.args[2].kind == 1 ? hi[i.args[2].ref] : 0;
                    std::memcpy(p + 8, &h, 8);
                }
                break;
            }
            default:
                return false;  // outside the supported subset
            }
            val[k] = r;
        }
        switch (static_cast<BlockKindT>(b.kind)) {
        case BlockKindT::Jump:
            seen = 3;
            bi = successor(bi, 0);
            if (bi < 0) return false;
            break;
        case BlockKindT::Cond: {
            const unsigned edge = CondHolds(b.cond, st.nzcv) ? 0 : 1;
            seen |= static_cast<u8>(1u << edge);
            bi = successor(bi, edge);
            if (bi < 0) return false;
            break;
        }
        case BlockKindT::CheckBit: {
            if (b.term_value == ~0u) return false;
            const typename decltype(fn.insts)::value_type& t = fn.insts[b.term_value];
            const u64 bit = t.args[0].kind == 1 ? val[t.args[0].ref] : t.args[0].imm;
            const unsigned edge = (bit & 1) ? 0 : 1;
            seen |= static_cast<u8>(1u << edge);
            bi = successor(bi, edge);
            if (bi < 0) return false;
            break;
        }
        case BlockKindT::Return: {
            seen = 3;
            if (b.term_value == ~0u) return false;
            const typename decltype(fn.insts)::value_type& t = fn.insts[b.term_value];
            st.return_target = t.args[0].kind == 1 ? val[t.args[0].ref] : t.args[0].imm;
            return true;
        }
        default:
            return false;
        }
    }
    return false;
}

// Vary every byte the interpreter can access, without refilling the maximum
// test window for each short length. Run() also checks every access directly.
inline void FillSample(u64& seed, u8* data, size_t size) {
    for (size_t i = 0; i < size; i += 8) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        const size_t n = size - i;
        std::memcpy(data + i, &seed, n < 8 ? n : 8);
    }
}

namespace Detail {

inline void InitCalleeSaved(State& st) {
    for (int r = 0; r < 31; ++r) st.x[r] = 0x5A5A000000000000ull + static_cast<u64>(r) * 0x1111;
    for (int q = 0; q < 32; ++q) {
        st.v[q][0] = 0xC3C3000000000000ull + static_cast<u64>(q);
        st.v[q][1] = 0x3C3C000000000000ull + static_cast<u64>(q);
    }
    st.x[30] = 0x7000ABC0;
    st.sp = 0x30000000;
    st.nzcv = 0x60000000;
    st.return_target = 0;
}

inline bool CheckCalleeSaved(const State& st) {
    if (st.return_target != 0x7000ABC0 || st.sp != 0x30000000) return false;
    for (int r = 19; r < 31; ++r) {
        if (st.x[r] != (r == 30 ? 0x7000ABC0ull : 0x5A5A000000000000ull + u64(r) * 0x1111)) return false;
    }
    for (int q = 8; q < 16; ++q) {
        if (st.v[q][0] != 0xC3C3000000000000ull + u64(q)) return false;
    }
    return true;
}

}  // namespace Detail

// True when `fn` behaves as memcpy(dst = X0, src = X1, len = X2) returning to X30 with X0 = dst, on
// a set of lengths and alignments, writes nothing outside [dst, dst + len), and keeps SP and
// X19..X30. Registers the AAPCS lets a callee clobber are not checked.
template <typename FunctionIR, typename BlockKindT>
bool BehavesAsMemcpy(const FunctionIR& fn, bool* out_is_memmove = nullptr) {
    if (out_is_memmove) *out_is_memmove = false;
    static const u64 lens[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 12, 15, 16, 17, 23, 24, 31, 32, 33, 40, 47, 48, 49, 63, 64, 65,
                               80, 95, 96, 97, 127, 128, 129, 130, 191, 255, 256, 257, 300, 511, 512, 1000, 4099};
    static const u64 src_offs[] = {0, 3, 13};
    static const u64 dst_offs[] = {0, 7};
    constexpr u64 kSrc = 0x10000000, kDst = 0x20000000, kGuard = 64, kMax = 4099 + 64;
    State st;
    st.mem.push_back(Window{kSrc, std::vector<u8>(kMax + 2 * kGuard), false});
    st.mem.push_back(Window{kDst, std::vector<u8>(kMax + 2 * kGuard), true});
    u64 seed = 12345;
    std::vector<u8> expected;
    const auto sample = [&](u64 len, u64 so, u64 doff, bool alias) {
        std::vector<u8>& dst = st.mem[1].bytes;
        std::vector<u8>& src = alias ? dst : st.mem[0].bytes;
        FillSample(seed, src.data() + kGuard + so, len);
        FillSample(seed, dst.data() + kGuard + doff, len);
        expected = dst;
        std::memmove(expected.data() + kGuard + doff, src.data() + kGuard + so, len);
        const u64 d = kDst + kGuard + doff;
        Detail::InitCalleeSaved(st);
        st.x[0] = d;
        st.x[1] = (alias ? kDst : kSrc) + kGuard + so;
        st.x[2] = len;
        if (!Run<FunctionIR, BlockKindT>(fn, st, 200000) ||
            !Detail::CheckCalleeSaved(st) || st.x[0] != d) return false;
        return dst == expected;
    };
    for (u64 len : lens) {
        for (u64 so : src_offs) {
            for (u64 doff : dst_offs) {
                if (!sample(len, so, doff, false)) return false;
            }
        }
    }
    const bool disjoint_covered = st.CoveredAllEdges();
    // Probe overlapping copies to detect shared memcpy/memmove implementations (and cover
    // backward-copy / equal-pointer branches). Starts with a large backward overlap so pure
    // forward-only memcpy rejects immediately in one probe.
    if (!disjoint_covered || out_is_memmove != nullptr) {
        bool overlap_ok = sample(129u, 0, 7, true);
        if (overlap_ok) {
            static const u64 ov_lens[] = {1u, 7u, 16u, 31u, 32u, 33u, 64u, 65u, 129u, 256u, 4099u};
            for (u64 len : ov_lens) {
                if (!sample(len, 0, 0, true) || !sample(len, 0, 7, true) || !sample(len, 7, 0, true)) {
                    overlap_ok = false;
                    break;
                }
            }
            if (overlap_ok && (!sample(64u, 0, 32, true) || !sample(64u, 32, 0, true))) {
                overlap_ok = false;
            }
        }
        if (overlap_ok && out_is_memmove) {
            *out_is_memmove = true;
        }
        if (!disjoint_covered) {
            return overlap_ok && st.CoveredAllEdges();
        }
    }
    return true;
}

// True when `fn` behaves as memset(dst = X0, byte = W1, len = X2) returning to X30 with X0 = dst,
// on a set of lengths, alignments, and byte values (including non-zero upper bits in X1), writes
// nothing outside [dst, dst + len), and preserves SP, X19..X30, and Q8..Q15.
template <typename FunctionIR, typename BlockKindT>
bool BehavesAsMemset(const FunctionIR& fn) {
    static const u64 lens[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 12, 15, 16, 17, 23, 24, 31, 32, 33, 47, 48, 49, 63, 64, 65,
                               96, 127, 128, 129, 255, 256, 257, 513, 1025};
    static const u64 dst_offs[] = {0, 1, 3, 7, 15};
    static const u64 vals[] = {0x00, 0x5A, 0xFF, 0x123456A5ull};
    constexpr u64 kDst = 0x20000000, kGuard = 64, kMax = 1025 + 64;
    State st;
    st.mem.push_back(Window{kDst, std::vector<u8>(kMax + 2 * kGuard), true});
    u64 seed = 98765;
    std::vector<u8> expected;
    for (u64 len : lens) {
        for (u64 doff : dst_offs) {
            // Test all fill values on key boundary sizes; cycle across the rest to keep compile-time < 1 ms.
            const bool full_vals = (len <= 65 || len == 128 || len == 256 || len == 1025) && (doff == 0 || doff == 7);
            const size_t nvals = full_vals ? 4u : 1u;
            for (size_t vi = 0; vi < nvals; ++vi) {
                const u64 val = vals[full_vals ? vi : ((len + doff) % 4u)];
                FillSample(seed, st.mem[0].bytes.data() + kGuard + doff, len);
                expected = st.mem[0].bytes;
                if (len > 0) {
                    std::memset(expected.data() + kGuard + doff, static_cast<int>(val & 0xFFu), len);
                }
                const u64 d = kDst + kGuard + doff;
                Detail::InitCalleeSaved(st);
                st.x[0] = d;
                st.x[1] = val;
                st.x[2] = len;
                if (!Run<FunctionIR, BlockKindT>(fn, st, 200000) ||
                    !Detail::CheckCalleeSaved(st) || st.x[0] != d) return false;
                if (st.mem[0].bytes != expected) return false;
            }
        }
    }
    return st.CoveredAllEdges();
}

namespace Detail {

// Distinguish a W0 result from a sign-extended X0 result. Only a
// negative byte difference reveals which convention the guest uses.
struct CompareResult {
    bool known = false;
    bool sign_extended = false;

    bool Matches(int diff, u64 got) {
        const u64 narrow = static_cast<u32>(diff);
        const u64 wide = static_cast<u64>(diff);
        if (!known && diff < 0) {
            sign_extended = got == wide;
            known = true;
        }
        return got == (sign_extended ? wide : narrow);
    }
};

inline u32 RefCrc32(u32 poly, u32 init, const u8* data, size_t len, bool final_xor) {
    u32 c = init;
    for (size_t i = 0; i < len; ++i) {
        c ^= data[i];
        for (int b = 0; b < 8; ++b) {
            c = (c >> 1) ^ ((c & 1u) ? poly : 0u);
        }
    }
    return final_xor ? ~c : c;
}

// Finite values with the same sign have monotonically ordered magnitudes.
// A sign mismatch (including signed zero) is observable by the guest.
template <typename Float>
bool NearUlp(Float got, Float ref, u64 max_ulp) {
    using Bits = std::conditional_t<sizeof(Float) == sizeof(u32), u32, u64>;
    if (std::isnan(ref)) return std::isnan(got);
    if (std::signbit(got) != std::signbit(ref)) return false;
    if (!std::isfinite(got) || !std::isfinite(ref) || got == 0 || ref == 0) return got == ref;
    const Bits a = std::bit_cast<Bits>(got);
    const Bits b = std::bit_cast<Bits>(ref);
    return (a >= b ? a - b : b - a) <= max_ulp;
}

}  // namespace Detail

// True when `fn` behaves as strlen(s = X0) -> X0.
template <typename FunctionIR, typename BlockKindT>
bool BehavesAsStrlen(const FunctionIR& fn) {
    static const u64 lens[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 17, 31, 32, 33, 47, 48, 63, 64, 65, 127, 128, 129, 257};
    static const u64 offs[] = {0, 1, 2, 3, 4, 5, 6, 7};
    constexpr u64 kSrc = 0x10000000, kGuard = 64, kMax = 257 + 64;
    State st;
    st.enforce_memcpy_bounds = false;
    st.mem.push_back(Window{kSrc, std::vector<u8>(kMax + 2 * kGuard), false});
    u64 seed = 0x517131ull;
    for (u64 len : lens) {
        for (u64 off : offs) {
            std::vector<u8>& buf = st.mem[0].bytes;
            std::fill(buf.begin(), buf.end(), u8{0x55});
            for (u64 j = 0; j < len; ++j) {
                seed = seed * 6364136223846793005ull + 1442695040888963407ull;
                u8 b = static_cast<u8>(seed >> 56);
                if (b == 0) b = (j & 1) ? 0x80u : 0x7Fu;
                buf[kGuard + off + j] = b;
            }
            buf[kGuard + off + len] = 0;
            Detail::InitCalleeSaved(st);
            st.x[0] = kSrc + kGuard + off;
            // Vary unused arg registers (0, 1, poison) so strnlen(s, maxlen) cannot match strlen(s).
            if (((len + off) & 3u) == 0u) st.x[1] = 0;
            else if (((len + off) & 3u) == 1u) st.x[1] = 1;
            st.x[2] = (len & 1u) ? 0ull : 1ull;
            if (!Run<FunctionIR, BlockKindT>(fn, st, 200000)) return false;
            if (!Detail::CheckCalleeSaved(st) || st.x[0] != len) return false;
        }
    }
    if (!st.CoveredAllEdgesExceptDeadAlign<FunctionIR, BlockKindT>(fn)) return false;
    // The host strlen returns the full length. A guest that masks or wraps its count only differs
    // on long strings: one bit of every result from 2^9 to 2^16 must reach X0.
    static const u64 long_lens[] = {511, 512, 513, 1000, 2048, 4097, 8191, 16384, 32769, 65535, 65536 + 13};
    constexpr u64 kLongMax = 65536 + 13 + 16;
    State big;
    big.enforce_memcpy_bounds = false;
    big.mem.push_back(Window{kSrc, std::vector<u8>(kLongMax + 2 * kGuard, u8{0x41}), false});
    for (u64 len : long_lens) {
        const u64 off = len & 7u;
        std::vector<u8>& buf = big.mem[0].bytes;
        std::fill(buf.begin(), buf.end(), u8{0x41});
        buf[kGuard + off + len] = 0;
        Detail::InitCalleeSaved(big);
        big.x[0] = kSrc + kGuard + off;
        big.x[1] = 1;
        big.x[2] = 0;
        if (!Run<FunctionIR, BlockKindT>(fn, big, 200000 + 8 * len)) return false;
        if (!Detail::CheckCalleeSaved(big) || big.x[0] != len) return false;
    }
    return true;
}

// True when `fn` behaves as memchr(s = X0, c = W1, n = X2) -> X0.
template <typename FunctionIR, typename BlockKindT>
bool BehavesAsMemchr(const FunctionIR& fn) {
    static const u64 lens[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 129, 257};
    static const u64 offs[] = {0, 1, 2, 3, 4, 5, 6, 7};
    static const u64 needles[] = {0x00, 0x7F, 0x80, 0x123456A5ull};
    constexpr u64 kSrc = 0x10000000, kGuard = 64, kMax = 257 + 64;
    State st;
    st.enforce_memcpy_bounds = false;
    st.mem.push_back(Window{kSrc, std::vector<u8>(kMax + 2 * kGuard), false});
    const auto probe = [&](u64 len, u64 off, u64 needle_arg, u64 match_pos) -> bool {
        const u8 needle = static_cast<u8>(needle_arg & 0xFFu);
        std::vector<u8>& buf = st.mem[0].bytes;
        const u8 fill = static_cast<u8>(needle ^ 0x5Au);
        std::fill(buf.begin(), buf.end(), fill);
        if (match_pos < len) {
            buf[kGuard + off + match_pos] = needle;
            // Place a second needle at the end so reverse memrchr() cannot falsely match memchr().
            if (match_pos + 1 < len) {
                buf[kGuard + off + len - 1] = needle;
            }
        } else {
            // Put needle just past the buffer end to catch overrun bugs.
            buf[kGuard + off + len] = needle;
        }
        Detail::InitCalleeSaved(st);
        const u64 base = kSrc + kGuard + off;
        st.x[0] = base;
        st.x[1] = needle_arg;
        st.x[2] = len;
        if (!Run<FunctionIR, BlockKindT>(fn, st, 200000)) return false;
        const u64 expected = match_pos < len ? (base + match_pos) : 0ull;
        return Detail::CheckCalleeSaved(st) && st.x[0] == expected;
    };
    for (u64 len : lens) {
        for (u64 off : offs) {
            const u64 needle = needles[(len + off) % 4u];
            if (!probe(len, off, needle, len)) return false;  // not found
            if (len > 0) {
                if (!probe(len, off, needle, 0)) return false;
                if (!probe(len, off, needle, len - 1)) return false;
                if (len > 2 && !probe(len, off, needle, len / 2)) return false;
            }
        }
    }
    return st.CoveredAllEdgesExceptDeadAlign<FunctionIR, BlockKindT>(fn);
}

// True when `fn` behaves as memcmp(a = X0, b = X1, n = X2) returning exact int(a[i]) - int(b[i]).
template <typename FunctionIR, typename BlockKindT>
bool BehavesAsMemcmp(const FunctionIR& fn, bool& out_sext64) {
    static const u64 lens[] = {0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128, 129, 257};
    static const u64 offs[] = {0, 1, 3, 7};
    constexpr u64 kA = 0x10000000, kB = 0x20000000, kGuard = 64, kMax = 257 + 64;
    State st;
    st.enforce_memcpy_bounds = false;
    st.mem.push_back(Window{kA, std::vector<u8>(kMax + 2 * kGuard), false});
    st.mem.push_back(Window{kB, std::vector<u8>(kMax + 2 * kGuard), false});
    u64 seed = 0xC0FFEE1234ull;
    Detail::CompareResult result;
    const auto probe = [&](u64 len, u64 oa, u64 ob, u64 diff_pos, u8 ba, u8 bb, bool same_tail = false) -> bool {
        std::vector<u8>& ma = st.mem[0].bytes;
        std::vector<u8>& mb = st.mem[1].bytes;
        std::fill(ma.begin(), ma.end(), u8{0x55});
        std::fill(mb.begin(), mb.end(), u8{0x55});
        FillSample(seed, ma.data() + kGuard + oa, len);
        std::memcpy(mb.data() + kGuard + ob, ma.data() + kGuard + oa, static_cast<size_t>(len));
        // Put different bytes past `len` to catch overrun (and also test identical tail so aligned QWORD
        // implementations exercise their zero-XOR short-tail branch).
        if (!same_tail) {
            ma[kGuard + oa + len] = 0x11;
            mb[kGuard + ob + len] = 0xEE;
        }
        int expected = 0;
        if (diff_pos < len) {
            ma[kGuard + oa + diff_pos] = ba;
            mb[kGuard + ob + diff_pos] = bb;
            expected = static_cast<int>(ba) - static_cast<int>(bb);
        }
        Detail::InitCalleeSaved(st);
        st.x[0] = kA + kGuard + oa;
        st.x[1] = kB + kGuard + ob;
        st.x[2] = len;
        if (!Run<FunctionIR, BlockKindT>(fn, st, 200000)) return false;
        return Detail::CheckCalleeSaved(st) && result.Matches(expected, st.x[0]);
    };
    for (u64 len : lens) {
        for (u64 oa : offs) {
            const u64 ob = offs[(len + oa) % 4u];
            if (!probe(len, oa, ob, len, 0, 0, false)) return false;
            if (len < 16 && !probe(len, oa, oa, len, 0, 0, true)) return false;
            if (len > 0) {
                if (!probe(len, oa, ob, 0, 0x7Fu, 0x80u)) return false;
                if (!probe(len, oa, ob, 0, 0x80u, 0x7Fu)) return false;
                if (!probe(len, oa, ob, len - 1, 0x10u, 0x25u)) return false;
                if (!probe(len, oa, ob, len - 1, 0xF0u, 0x05u)) return false;
                if (len > 8 && !probe(len, oa, ob, len / 2, 0x00u, 0xFFu)) return false;
            }
        }
    }
    out_sext64 = result.sign_extended;
    return result.known && st.CoveredAllEdges();
}

// True when `fn` behaves as strcmp(a = X0, b = X1) returning exact int(a[i]) - int(b[i]).
template <typename FunctionIR, typename BlockKindT>
bool BehavesAsStrcmp(const FunctionIR& fn, bool& out_sext64) {
    static const u64 lens[] = {0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 129};
    static const u64 offs[] = {0, 1, 3, 7};
    constexpr u64 kA = 0x10000000, kB = 0x20000000, kGuard = 64, kMax = 135 + 64;
    State st;
    st.enforce_memcpy_bounds = false;
    st.mem.push_back(Window{kA, std::vector<u8>(kMax + 2 * kGuard), false});
    st.mem.push_back(Window{kB, std::vector<u8>(kMax + 2 * kGuard), false});
    u64 seed = 0x57C057C0ull;
    Detail::CompareResult result;
    const auto probe = [&](u64 len, u64 oa, u64 ob, u64 diff_pos, u8 ba, u8 bb) -> bool {
        std::vector<u8>& ma = st.mem[0].bytes;
        std::vector<u8>& mb = st.mem[1].bytes;
        std::fill(ma.begin(), ma.end(), u8{0xAA});
        std::fill(mb.begin(), mb.end(), u8{0x55});
        for (u64 j = 0; j < len; ++j) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            u8 b = static_cast<u8>(seed >> 56);
            if (b == 0) b = 0x42u;
            ma[kGuard + oa + j] = b;
            mb[kGuard + ob + j] = b;
        }
        ma[kGuard + oa + len] = 0;
        mb[kGuard + ob + len] = 0;
        int expected = 0;
        if (diff_pos <= len) {
            ma[kGuard + oa + diff_pos] = ba;
            mb[kGuard + ob + diff_pos] = bb;
            if (ba != 0 && diff_pos == len) ma[kGuard + oa + len + 1] = 0;
            if (bb != 0 && diff_pos == len) mb[kGuard + ob + len + 1] = 0;
            expected = static_cast<int>(ba) - static_cast<int>(bb);
        }
        Detail::InitCalleeSaved(st);
        st.x[0] = kA + kGuard + oa;
        st.x[1] = kB + kGuard + ob;
        // Vary unused X2 (0, 1, poison) so strncmp(a, b, n) cannot match strcmp(a, b).
        if (((len + oa) & 3u) == 0u) st.x[2] = 0;
        else if (((len + oa) & 3u) == 1u) st.x[2] = 1;
        if (!Run<FunctionIR, BlockKindT>(fn, st, 200000)) return false;
        return Detail::CheckCalleeSaved(st) && result.Matches(expected, st.x[0]);
    };
    for (u64 len : lens) {
        for (u64 oa : offs) {
            const u64 ob = offs[(len + oa) % 4u];
            if (!probe(len, oa, ob, len + 1, 0, 0)) return false;  // equal
            if (!probe(len, oa, ob, len, 0x00u, 0x41u)) return false;  // a shorter
            if (!probe(len, oa, ob, len, 0x80u, 0x00u)) return false;  // b shorter
            if (len > 0) {
                if (!probe(len, oa, ob, 0, 0x7Fu, 0x80u)) return false;
                if (!probe(len, oa, ob, len - 1, 0x90u, 0x10u)) return false;
            }
        }
    }
    out_sext64 = result.sign_extended;
    return result.known && st.CoveredAllEdges();
}

// True when `fn` behaves as strnlen(s = X0, maxlen = X1) -> X0.
template <typename FunctionIR, typename BlockKindT>
bool BehavesAsStrnlen(const FunctionIR& fn) {
    static const u64 lens[] = {0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 129};
    static const u64 offs[] = {0, 1, 3, 7};
    constexpr u64 kSrc = 0x10000000, kGuard = 64, kMax = 200 + 64;
    State st;
    st.enforce_memcpy_bounds = false;
    st.mem.push_back(Window{kSrc, std::vector<u8>(kMax + 2 * kGuard), false});
    u64 seed = 0x57B13E01ull;
    const auto probe = [&](u64 nul_pos, u64 maxlen, u64 off) -> bool {
        std::vector<u8>& buf = st.mem[0].bytes;
        std::fill(buf.begin(), buf.end(), u8{0x41});
        for (u64 j = 0; j < nul_pos; ++j) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            u8 b = static_cast<u8>(seed >> 56);
            if (b == 0) b = 0x33u;
            buf[kGuard + off + j] = b;
        }
        if (nul_pos < kMax) {
            buf[kGuard + off + nul_pos] = 0;
        }
        Detail::InitCalleeSaved(st);
        st.x[0] = kSrc + kGuard + off;
        st.x[1] = maxlen;
        if (!Run<FunctionIR, BlockKindT>(fn, st, 200000)) return false;
        const u64 expected = nul_pos < maxlen ? nul_pos : maxlen;
        return Detail::CheckCalleeSaved(st) && st.x[0] == expected;
    };
    for (u64 len : lens) {
        for (u64 off : offs) {
            // 1. NUL strictly before maxlen
            if (!probe(len, len + 16, off)) return false;
            // 2. NUL exactly at maxlen
            if (!probe(len, len, off)) return false;
            // 3. No NUL within maxlen (terminates via maxlen bound, distinguishes from strlen)
            if (!probe(kMax, len, off)) return false;
            if (len > 0 && !probe(len, len - 1, off)) return false;
        }
    }
    return st.CoveredAllEdgesExceptDeadAlign<FunctionIR, BlockKindT>(fn);
}

// True when `fn` behaves as strchr(s = X0, c = W1) -> X0 (including c == 0 returning ptr to NUL).
template <typename FunctionIR, typename BlockKindT>
bool BehavesAsStrchr(const FunctionIR& fn) {
    static const u64 lens[] = {0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 129};
    static const u64 offs[] = {0, 1, 3, 7};
    static const u64 needles[] = {0x00u, 0x41u, 0x80u, 0x1234565Aull};
    constexpr u64 kSrc = 0x10000000, kGuard = 64, kMax = 140 + 64;
    State st;
    st.enforce_memcpy_bounds = false;
    st.mem.push_back(Window{kSrc, std::vector<u8>(kMax + 2 * kGuard), false});
    u64 seed = 0x57C4B001ull;
    const auto probe = [&](u64 len, u64 off, u64 needle_arg, u64 match_pos) -> bool {
        const u8 needle = static_cast<u8>(needle_arg & 0xFFu);
        std::vector<u8>& buf = st.mem[0].bytes;
        std::fill(buf.begin(), buf.end(), u8{0x55});
        for (u64 j = 0; j < len; ++j) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            u8 b = static_cast<u8>(seed >> 56);
            if (b == 0 || b == needle) b = static_cast<u8>((needle + 0x21u) | 1u);
            if (b == needle) b ^= 0x10u;
            buf[kGuard + off + j] = b;
        }
        buf[kGuard + off + len] = 0;
        // Put needle AFTER NUL to verify strchr stops at NUL.
        buf[kGuard + off + len + 1] = needle;
        u64 expected = 0;
        const u64 base = kSrc + kGuard + off;
        if (needle == 0) {
            expected = base + len;
        } else if (match_pos < len) {
            buf[kGuard + off + match_pos] = needle;
            expected = base + match_pos;
        }
        Detail::InitCalleeSaved(st);
        st.x[0] = base;
        st.x[1] = needle_arg;
        // Vary unused X2 (0, 1, poison) so memchr cannot match strchr.
        if (((len + off) & 3u) == 0u) st.x[2] = 0;
        else if (((len + off) & 3u) == 1u) st.x[2] = 1;
        if (!Run<FunctionIR, BlockKindT>(fn, st, 200000)) return false;
        return Detail::CheckCalleeSaved(st) && st.x[0] == expected;
    };
    for (u64 len : lens) {
        for (u64 off : offs) {
            if (!probe(len, off, 0x00u, len)) return false;  // search for NUL
            const u64 needle = needles[1u + ((len + off) % 3u)];
            if (!probe(len, off, needle, len)) return false;  // not found before NUL
            if (len > 0) {
                if (!probe(len, off, needle, 0)) return false;
                if (!probe(len, off, needle, len - 1)) return false;
                if (len > 2 && !probe(len, off, needle, len / 2)) return false;
            }
        }
    }
    return st.CoveredAllEdgesExceptDeadAlign<FunctionIR, BlockKindT>(fn);
}

// True when `fn` behaves as strncmp(a = X0, b = X1, n = X2) returning exact int(a[i]) - int(b[i]).
template <typename FunctionIR, typename BlockKindT>
bool BehavesAsStrncmp(const FunctionIR& fn, bool& out_sext64) {
    static const u64 lens[] = {0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 129};
    static const u64 offs[] = {0, 1, 3, 7};
    constexpr u64 kA = 0x10000000, kB = 0x20000000, kGuard = 64, kMax = 140 + 64;
    State st;
    st.enforce_memcpy_bounds = false;
    st.mem.push_back(Window{kA, std::vector<u8>(kMax + 2 * kGuard), false});
    st.mem.push_back(Window{kB, std::vector<u8>(kMax + 2 * kGuard), false});
    u64 seed = 0x57BC0123ull;
    Detail::CompareResult result;
    const auto probe = [&](u64 len, u64 n, u64 oa, u64 ob, u64 diff_pos, u8 ba, u8 bb) -> bool {
        std::vector<u8>& ma = st.mem[0].bytes;
        std::vector<u8>& mb = st.mem[1].bytes;
        std::fill(ma.begin(), ma.end(), u8{0xAA});
        std::fill(mb.begin(), mb.end(), u8{0x55});
        for (u64 j = 0; j < len; ++j) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            u8 b = static_cast<u8>(seed >> 56);
            if (b == 0) b = 0x42u;
            ma[kGuard + oa + j] = b;
            mb[kGuard + ob + j] = b;
        }
        ma[kGuard + oa + len] = 0;
        mb[kGuard + ob + len] = 0;
        // Put different bytes past NUL to distinguish strncmp from memcmp!
        ma[kGuard + oa + len + 1] = 0x11u;
        mb[kGuard + ob + len + 1] = 0xEEu;
        if (diff_pos <= len) {
            ma[kGuard + oa + diff_pos] = ba;
            mb[kGuard + ob + diff_pos] = bb;
            if (ba != 0 && diff_pos == len) ma[kGuard + oa + len + 1] = 0;
            if (bb != 0 && diff_pos == len) mb[kGuard + ob + len + 1] = 0;
        }
        int expected = 0;
        for (u64 j = 0; j < n; ++j) {
            const u8 ca = ma[kGuard + oa + j];
            const u8 cb = mb[kGuard + ob + j];
            if (ca != cb) { expected = static_cast<int>(ca) - static_cast<int>(cb); break; }
            if (ca == 0) break;
        }
        Detail::InitCalleeSaved(st);
        st.x[0] = kA + kGuard + oa;
        st.x[1] = kB + kGuard + ob;
        st.x[2] = n;
        if (!Run<FunctionIR, BlockKindT>(fn, st, 200000)) return false;
        return Detail::CheckCalleeSaved(st) && result.Matches(expected, st.x[0]);
    };
    for (u64 len : lens) {
        for (u64 oa : offs) {
            const u64 ob = offs[(len + oa) % 4u];
            // Equal strings, n > len (stops at NUL despite different bytes past NUL)
            if (!probe(len, len + 16, oa, ob, len + 2, 0, 0)) return false;
            // Equal prefix up to n == len (stops via n == 0)
            if (!probe(len, len, oa, ob, len, 0x11u, 0xEEu)) return false;
            // n == 0 must return 0 even with immediate difference
            if (oa == 0 && !probe(len, 0, oa, ob, 0, 0x7Fu, 0x80u)) return false;
            // a shorter / b shorter within n
            if (!probe(len, len + 4, oa, ob, len, 0x00u, 0x41u)) return false;
            if (!probe(len, len + 4, oa, ob, len, 0x80u, 0x00u)) return false;
            if (len > 0) {
                if (!probe(len, len + 4, oa, ob, 0, 0x7Fu, 0x80u)) return false;
                if (!probe(len, len + 4, oa, ob, len - 1, 0x90u, 0x10u)) return false;
                // Difference AFTER n -> must return 0 (distinguishes from strcmp!)
                if (len > 1 && !probe(len, len - 1, oa, ob, len - 1, 0x10u, 0x90u)) return false;
            }
        }
    }
    out_sext64 = result.sign_extended;
    return result.known && st.CoveredAllEdges();
}

enum class Crc32Match : u8 {
    None = 0,
    IeeeDataLen,        // (X0=data, X1=len) -> W0, init=0xFFFFFFFF, final=~c
    IeeeInitDataLen,    // (W0=init, X1=data, X2=len) -> W0, init=~W0, final=~c (zlib)
    IeeeRawInitDataLen, // (W0=init, X1=data, X2=len) -> W0, init=W0, no final xor
    IeeeDataLenInit,    // (X0=data, X1=len, W2=init) -> W0, init=~W2, final=~c
    IeeeDataLenRawInit, // (X0=data, X1=len, W2=init) -> W0, init=W2, no final xor
    Crc32cDataLen,
    Crc32cInitDataLen,
    Crc32cRawInitDataLen,
    Crc32cDataLenInit,
    Crc32cDataLenRawInit,
};

// Detects standard IEEE 802.3 (0xEDB88320) or Castagnoli (0x82F63B78) CRC32 leaf routines.
template <typename FunctionIR, typename BlockKindT>
Crc32Match BehavesAsCrc32(const FunctionIR& fn, RoReader ro = {}) {
    constexpr u64 kSrc = 0x10000000, kGuard = 32, kMax = 140;
    State st;
    st.enforce_memcpy_bounds = false;
    st.ro_read = ro.read;
    st.ro_ctx = ro.ctx;
    st.mem.push_back(Window{kSrc, std::vector<u8>(kMax + 2 * kGuard), false});
    st.mem.push_back(Window{0x2FFFF000ull, std::vector<u8>(4096), true});
    u64 seed = 0x32C0C032ull;
    FillSample(seed, st.mem[0].bytes.data() + kGuard, 19);

    const auto eval_variant = [&](Crc32Match m, u64 off, u64 len, u32 init_arg) -> bool {
        const bool is_c = static_cast<u8>(m) >= static_cast<u8>(Crc32Match::Crc32cDataLen);
        const u32 poly = is_c ? 0x82F63B78u : 0xEDB88320u;
        const u8 sub = static_cast<u8>(m) - (is_c ? static_cast<u8>(Crc32Match::Crc32cDataLen)
                                                  : static_cast<u8>(Crc32Match::IeeeDataLen));
        Detail::InitCalleeSaved(st);
        const u64 ptr = kSrc + kGuard + off;
        u32 init_val = 0xFFFFFFFFu;
        bool final_xor = true;
        if (sub == 0) {
            st.x[0] = ptr; st.x[1] = len;
            // Vary unused X2 so a 3-arg crc32(data, len, init) cannot match 2-arg crc32(data, len).
            st.x[2] = init_arg;
        } else if (sub == 1) {
            st.x[0] = init_arg; st.x[1] = ptr; st.x[2] = len;
            init_val = ~init_arg;
        } else if (sub == 2) {
            st.x[0] = init_arg; st.x[1] = ptr; st.x[2] = len;
            init_val = init_arg; final_xor = false;
        } else if (sub == 3) {
            st.x[0] = ptr; st.x[1] = len; st.x[2] = init_arg;
            init_val = ~init_arg;
        } else {
            st.x[0] = ptr; st.x[1] = len; st.x[2] = init_arg;
            init_val = init_arg; final_xor = false;
        }
        const u32 expected = Detail::RefCrc32(poly, init_val, st.mem[0].bytes.data() + kGuard + off,
                                              static_cast<size_t>(len), final_xor);
        if (!Run<FunctionIR, BlockKindT>(fn, st, 250000)) return false;
        return Detail::CheckCalleeSaved(st) && st.x[0] == u64(expected);
    };

    // Fast single-sample screen across all 10 variants
    Crc32Match cand = Crc32Match::None;
    for (u8 m = 1; m <= static_cast<u8>(Crc32Match::Crc32cDataLenRawInit); ++m) {
        st.coverage.clear();
        if (eval_variant(static_cast<Crc32Match>(m), 0, 19, 0x12345678u)) {
            cand = static_cast<Crc32Match>(m);
            break;
        }
    }
    if (cand == Crc32Match::None) return Crc32Match::None;

    st.coverage.clear();
    static const u64 lens[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 64, 129};
    static const u64 offs[] = {0, 1, 3};
    static const u32 inits[] = {0u, 0xFFFFFFFFu, 0x12345678u};
    for (u64 len : lens) {
        for (u64 off : offs) {
            FillSample(seed, st.mem[0].bytes.data() + kGuard + off, len);
            const u32 init_arg = inits[(len + off) % 3u];
            if (!eval_variant(cand, off, len, init_arg)) return Crc32Match::None;
        }
    }
    return st.CoveredAllEdges() ? cand : Crc32Match::None;
}

enum class MathMatch : u8 {
    None = 0,
    Sinf, Cosf, Tanf, Expf, Logf, Asinf, Acosf, Atanf, Atan2f, Powf, Fmodf,
    Sin, Cos, Tan, Exp, Log, Asin, Acos, Atan, Atan2, Pow, Fmod,
};

namespace Detail {

template <typename Float, typename Evaluate>
MathMatch IdentifyMath(State& st, const Evaluate& run) {
    constexpr bool single = sizeof(Float) == sizeof(u32);
    using Unary = Float (*)(Float);
    using Binary = Float (*)(Float, Float);
    constexpr u64 tolerance = single ? 2 : 4;
    constexpr Float qnan = std::numeric_limits<Float>::quiet_NaN();
    constexpr Float inf = std::numeric_limits<Float>::infinity();
    constexpr Float x0 = 0.625, y0 = 0.375;
    Float first;
    if (!run(x0, y0, first)) return MathMatch::None;

    // Check range reduction, domain boundaries and signed exceptional values
    // while compiling. Only sin/cos allow small finite rounding differences.
    constexpr Float tiny = std::numeric_limits<Float>::denorm_min();
    constexpr Float huge = std::numeric_limits<Float>::max();
    constexpr Float half_pi = Float(1.5707963267948966);
    constexpr Float trig[] = {0, -0.0, Float(0.1), -0.25, 0.5, 1, -1.5, Float(2.3), Float(3.141592653589793),
                              -4.5, 10, -25, 100, half_pi, -half_pi, Float(0x1p20), -Float(0x1p30),
                              tiny, -tiny, huge, -huge, inf, -inf, qnan};
    constexpr Float exp[] = {0, -0.0, 0.25, -0.5, 1, -1, 2.5, -3.5, 10, -10, 50, -50,
                             single ? Float(75) : Float(200), 1024, -1024, tiny, inf, -inf, qnan};
    constexpr Float log[] = {Float(0.01), 0.25, 0.5, 1, 1.5, 2, Float(2.718281828459045), 10, 100,
                             single ? Float(1e6) : Float(1e12), tiny, huge, 0, -0.0, -1, inf, -inf, qnan};
    constexpr Float unit[] = {0, -0.0, Float(0.1), Float(-0.1), 0.5, -0.5, Float(0.85), Float(-0.85),
                              Float(0.99), Float(-0.99), 1, -1, 2, -2, tiny, -tiny, inf, -inf, qnan};
    const auto unary = [&](Unary ref, const auto& points, u64 max_ulp = 0) {
        if (!Detail::NearUlp(first, ref(x0), max_ulp)) return false;
        st.coverage.clear();
        // Repeat the same input with a different second operand. A binary
        // routine can coincide with a unary function for one sample.
        Float got;
        if (!run(x0, -y0, got) || !Detail::NearUlp(got, ref(x0), max_ulp)) return false;
        Float y = y0;
        for (Float x : points) {
            y = -y;
            if (!run(x, y, got) || !Detail::NearUlp(got, ref(x), max_ulp)) return false;
        }
        return st.CoveredAllEdges();
    };
    if (unary(std::sin, trig, tolerance)) return single ? MathMatch::Sinf : MathMatch::Sin;
    if (unary(std::cos, trig, tolerance)) return single ? MathMatch::Cosf : MathMatch::Cos;
    if (unary(std::tan, trig)) return single ? MathMatch::Tanf : MathMatch::Tan;
    if (unary(std::exp, exp)) return single ? MathMatch::Expf : MathMatch::Exp;
    if (unary(std::log, log)) return single ? MathMatch::Logf : MathMatch::Log;
    if (unary(std::asin, unit)) return single ? MathMatch::Asinf : MathMatch::Asin;
    if (unary(std::acos, unit)) return single ? MathMatch::Acosf : MathMatch::Acos;
    if (unary(std::atan, trig)) return single ? MathMatch::Atanf : MathMatch::Atan;

    // A rounded quotient followed by FMSUB is not fmod for large ratios.
    constexpr Float pairs[][2] = {
        {0.5, 1}, {-0.5, 1}, {0.5, -1}, {-0.5, -1}, {2, 0.5}, {3, 2}, {0.25, 3}, {1.5, 1.5},
        {10, 3}, {Float(0.1), Float(0.7)}, {4, 1.25}, {single ? Float(0x1p26) : Float(0x1p56), 3},
        {1, inf}, {-0.0, 1}, {1, 0}, {qnan, 1}, {1, qnan}, {0, -0.0}, {-0.0, -0.0},
        {-1, -0.0}, {-2, 3}, {-2, 4}, {-2, 0.5}, {tiny, 2}, {huge, 3}, {inf, -inf}, {-inf, 1}
    };
    const auto binary = [&](Binary ref) {
        if (!Detail::NearUlp(first, ref(x0, y0), 0)) return false;
        st.coverage.clear();
        for (const Float (&pair)[2] : pairs) {
            Float got;
            if (!run(pair[0], pair[1], got) || !Detail::NearUlp(got, ref(pair[0], pair[1]), 0)) return false;
        }
        return st.CoveredAllEdges();
    };
    if (binary(std::atan2)) return single ? MathMatch::Atan2f : MathMatch::Atan2;
    if (binary(std::pow)) return single ? MathMatch::Powf : MathMatch::Pow;
    if (binary(std::fmod)) return single ? MathMatch::Fmodf : MathMatch::Fmod;
    return MathMatch::None;
}

}  // namespace Detail

// Screen scalar libm candidates at both widths. An untested branch can hide
// unrelated work, so only substitute routines with full probe coverage.
template <typename Float, typename FunctionIR, typename BlockKindT>
MathMatch ProbeMath(const FunctionIR& fn, RoReader ro) {
    constexpr bool single = sizeof(Float) == sizeof(u32);
    using Bits = std::conditional_t<single, u32, u64>;
    State st;
    st.enforce_memcpy_bounds = false;
    st.ro_read = ro.read;
    st.ro_ctx = ro.ctx;
    st.mem.push_back(Window{0x2FFFF000ull, std::vector<u8>(4096), true});
    u32 probe = 0;
    const auto run = [&](Float x, Float y, Float& out) {
        Detail::InitCalleeSaved(st);
        st.x[0] = probe++ & 1u;
        st.v[0][0] = std::bit_cast<Bits>(x);
        st.v[1][0] = std::bit_cast<Bits>(y);
        st.v[0][1] = st.v[1][1] = 0;
        if (!Run<FunctionIR, BlockKindT>(fn, st, 50000) || !Detail::CheckCalleeSaved(st) ||
            st.v[0][1] != 0 || (single && (st.v[0][0] >> 32) != 0)) return false;
        out = std::bit_cast<Float>(static_cast<Bits>(st.v[0][0]));
        return true;
    };
    return Detail::IdentifyMath<Float>(st, run);
}

template <typename FunctionIR, typename BlockKindT>
bool BehavesAsLz4Decompress(const FunctionIR& fn, RoReader ro = {}) {
    constexpr u64 kSrc = 0x10000000, kDst = 0x20000000, kGuard = 64, kBuf = 1024;
    State st;
    st.enforce_memcpy_bounds = false;
    st.ro_read = ro.read;
    st.ro_ctx = ro.ctx;
    st.mem.push_back(Window{kSrc, std::vector<u8>(kBuf + 2 * kGuard), false});
    st.mem.push_back(Window{kDst, std::vector<u8>(kBuf + 2 * kGuard), true});
    st.mem.push_back(Window{0x2FFFF000ull, std::vector<u8>(4096), true});

    const auto run_case = [&](const std::vector<u8>& comp, const std::vector<u8>& expected,
                              int dst_cap, u64 so, u64 doff, bool expect_err) -> bool {
        std::vector<u8>& ms = st.mem[0].bytes;
        std::vector<u8>& md = st.mem[1].bytes;
        std::fill(ms.begin(), ms.end(), u8{0xCC});
        std::fill(md.begin(), md.end(), u8{0xEE});
        if (!comp.empty()) {
            std::memcpy(ms.data() + kGuard + so, comp.data(), comp.size());
        }
        Detail::InitCalleeSaved(st);
        st.x[0] = kSrc + kGuard + so;
        st.x[1] = kDst + kGuard + doff;
        st.x[2] = static_cast<u64>(static_cast<u32>(static_cast<std::int32_t>(comp.size())));
        st.x[3] = static_cast<u64>(static_cast<u32>(static_cast<std::int32_t>(dst_cap)));
        if (!Run<FunctionIR, BlockKindT>(fn, st, 250000)) return false;
        if (!Detail::CheckCalleeSaved(st)) return false;
        const std::int32_t ret = static_cast<std::int32_t>(u32(st.x[0]));
        // Guard bytes outside [doff, doff + dst_cap) must never be modified.
        for (u64 k = 0; k < kGuard + doff; ++k) {
            if (md[k] != 0xEEu) return false;
        }
        const u64 after = kGuard + doff + static_cast<u64>(dst_cap > 0 ? dst_cap : 0);
        for (u64 k = after; k < md.size(); ++k) {
            if (md[k] != 0xEEu) return false;
        }
        if (expect_err) return ret < 0;
        if (ret != static_cast<std::int32_t>(expected.size())) return false;
        if (!expected.empty() && std::memcmp(md.data() + kGuard + doff, expected.data(), expected.size()) != 0) {
            return false;
        }
        // A decoder that writes past its returned size cannot be replaced by
        // the staged host decoder, which commits only the returned bytes.
        return std::all_of(md.begin() + kGuard + doff + expected.size(), md.begin() + after,
                           [](u8 byte) { return byte == 0xEEu; });
    };

    // Case 1 (fast screen): 2 literals "AB" + overlapping RLE match (offset=2, len=20 -> 22B) + 5 trailing literals "12345"
    // Token1: lit=2, match_extra=15 (base 4 + 15 + 1 = 20); Token2: lit=5, match=0
    const std::vector<u8> c_rle2 = {0x2Fu, 'A', 'B', 0x02u, 0x00u, 0x01u, 0x50u, '1', '2', '3', '4', '5'};
    const std::vector<u8> e_rle2 = {'A','B','A','B','A','B','A','B','A','B','A','B','A','B','A','B','A','B','A','B','A','B','1','2','3','4','5'};
    if (!run_case(c_rle2, e_rle2, 64, 0, 0, false)) return false;

    // Case 2: offset=1 RLE ('Z' x 35) + 5 trailing literals "hello" (exact match length 34 = 4 + 15 + 15)
    const std::vector<u8> c_rle1 = {0x1Fu, 'Z', 0x01u, 0x00u, 0x0Fu, 0x50u, 'h', 'e', 'l', 'l', 'o'};
    std::vector<u8> e_rle1(35, 'Z');
    e_rle1.insert(e_rle1.end(), {'h', 'e', 'l', 'l', 'o'});
    if (!run_case(c_rle1, e_rle1, 64, 1, 3, false)) return false;

    // Case 3: offset=3 overlapping ("XYZ" x 9) + non-overlapping offset=12 match + 6 trailing literals
    const std::vector<u8> c_off3 = {
        0x3Fu, 'X', 'Y', 'Z', 0x03u, 0x00u, 0x05u,  // 3 + (4+15+5)=24 -> 27 bytes ("XYZ" x 9)
        0x08u, 0x0Cu, 0x00u,                        // 0 lit, offset=12, match=12 (non-overlapping)
        0x60u, '!', '@', '#', '$', '%', '^',        // 6 trailing literals
    };
    std::vector<u8> e_off3;
    for (int k = 0; k < 13; ++k) e_off3.insert(e_off3.end(), {'X', 'Y', 'Z'});
    e_off3.insert(e_off3.end(), {'!', '@', '#', '$', '%', '^'});
    if (!run_case(c_off3, e_off3, 80, 3, 7, false)) return false;

    // Case 4: extended literal length (280 bytes = 15 + 255 + 10) pure literal block
    std::vector<u8> c_extlit = {0xF0u, 0xFFu, 0x0Au};
    std::vector<u8> e_extlit(280);
    for (size_t k = 0; k < 280; ++k) {
        const u8 v = static_cast<u8>((k * 37u + 13u) & 0xFFu);
        c_extlit.push_back(v);
        e_extlit[k] = v;
    }
    if (!run_case(c_extlit, e_extlit, 300, 5, 1, false)) return false;

    // Exercise a second sequence with an extended literal count.
    c_extlit.insert(c_extlit.begin(), {0x13, 'A', 1, 0});
    e_extlit.insert(e_extlit.begin(), 8, 'A');
    if (!run_case(c_extlit, e_extlit, 300, 3, 5, false)) return false;

    // Case 5: extended match length (offset=4, 284 bytes = 4 + 15 + 255 + 10) + 5 trailing literals
    const std::vector<u8> c_extm = {0x4Fu, 'Q', 'W', 'E', 'R', 0x04u, 0x00u, 0xFFu, 0x0Au, 0x50u, 'a', 'b', 'c', 'd', 'e'};
    std::vector<u8> e_extm;
    for (int k = 0; k < 72; ++k) e_extm.insert(e_extm.end(), {'Q', 'W', 'E', 'R'});
    e_extm.insert(e_extm.end(), {'a', 'b', 'c', 'd', 'e'});
    if (!run_case(c_extm, e_extm, 320, 2, 5, false)) return false;

    // Case 6: exact-fit dstCapacity (must succeed) and 1-byte-too-small dstCapacity (must fail < 0)
    if (!run_case(c_rle2, e_rle2, static_cast<int>(e_rle2.size()), 0, 0, false)) return false;
    if (!run_case(c_rle2, e_rle2, static_cast<int>(e_rle2.size()) - 1, 0, 0, true)) return false;

    // Case 7: corrupt inputs (offset=0 and truncated literal) must fail (< 0)
    const std::vector<u8> c_bad_off = {0x10u, 'A', 0x00u, 0x00u};
    if (!run_case(c_bad_off, {}, 32, 0, 0, true)) return false;
    const std::vector<u8> c_trunc = {0x50u, 'A', 'B'};
    if (!run_case(c_trunc, {}, 32, 0, 0, true)) return false;

    // Exercise the remaining error exits and short blocks. Never replace
    // a decoder with unobserved effects (e.g. a dictionary or checksum path).
    if (!run_case({0}, {}, 32, 0, 0, false) ||
        !run_case({0x10, 'Q'}, {'Q'}, 1, 0, 0, false) ||
        !run_case({0x10, 'Q', 1}, {}, 32, 0, 0, true) ||
        !run_case({0x10, 'Q', 2, 0}, {}, 32, 0, 0, true) ||
        !run_case({0x10, 'Q', 1, 0}, {}, 4, 0, 0, true) ||
        !run_case({0xF0, 0}, {}, 32, 0, 0, true) ||
        !run_case({0xF0}, {}, 32, 0, 0, true) ||
        !run_case({0xF0, 255}, {}, 32, 0, 0, true) ||
        !run_case({0x1F, 'Q', 1, 0}, {}, 32, 0, 0, true) ||
        !run_case({0x1F, 'Q', 1, 0, 255}, {}, 32, 0, 0, true)) return false;
    // A block ending in a match is handled entirely by the guest. Some
    // decoders accept it and others reject it.
    if (!run_case({0x10, 'Q', 1, 0}, {'Q', 'Q', 'Q', 'Q', 'Q'}, 32, 0, 0, false) &&
        !run_case({0x10, 'Q', 1, 0}, {}, 32, 0, 0, true)) return false;
    // The host never substitutes zero or negative sizes. Cover these exits
    // separately without requiring a particular guest error convention.
    for (int size : {0, -1}) {
        Detail::InitCalleeSaved(st);
        st.x[0] = kSrc + kGuard;
        st.x[1] = kDst + kGuard;
        st.x[2] = static_cast<u32>(size);
        st.x[3] = 32;
        if (!Run<FunctionIR, BlockKindT>(fn, st, 250000) || !Detail::CheckCalleeSaved(st)) return false;
    }
    // A match always copies at least four bytes. A compiler can still
    // emit a zero-trip bypass that folds into a duplicate loop comparison.
    // Require every block to run, except for such a side-effect-free copy
    // of an already tested condition. In particular every return, memory
    // access and call must have been checked by the interpreter.
    using namespace Detail;
    for (size_t i = 0; i < st.coverage.size(); ++i) {
        if (st.coverage[i]) continue;
        const typename std::remove_cvref_t<decltype(fn.blocks)>::value_type& b = fn.blocks[i];
        if (static_cast<BlockKindT>(b.kind) != BlockKindT::Cond || b.end_pc >= b.pc) return false;
        for (u32 j = b.first_inst; j < b.first_inst + b.num_insts; ++j) {
            switch (static_cast<Op>(fn.insts[j].opcode)) {
            case Op::A64GetX: case Op::Sub64: case Op::GetNZCVFromOp: case Op::A64SetNZCV:
            case Op::A64SetNZCVRaw: case Op::A64SetPC: case Op::Void: break;
            default: return false;
            }
        }
        bool tested = false;
        for (size_t j = 0; j < st.coverage.size(); ++j) {
            const typename std::remove_cvref_t<decltype(fn.blocks)>::value_type& other = fn.blocks[j];
            if (st.coverage[j] == 3 && other.end_pc == b.end_pc && other.kind == b.kind &&
                other.cond == b.cond && other.succ[0] == b.succ[0] && other.succ[1] == b.succ[1]) {
                tested = true;
                break;
            }
        }
        if (!tested) return false;
    }
    return true;
}

}  // namespace NxCpu::Aot::IrInterp
