// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Both the harness and nxemu-cpu use this bounded interpreter to screen native
// memcpy/memset candidates. The samples are a heuristic, not a proof of equivalence.
#pragma once

#include <cstdint>
#include <cstring>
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
    u64 return_target = 0;
    // Accumulate both outcomes of each conditional across all samples. Keep
    // scratch capacity between runs, including the hundreds of short tails.
    std::vector<u8> coverage;
    std::vector<u64> val, hi;
    std::vector<u32> flags;

    bool CoveredAllEdges() const {
        for (u8 mask : coverage) {
            if (mask != 3) return false;
        }
        return !coverage.empty();
    }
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
    const auto find_block = [&](u64 pc) -> int {
        for (size_t b = 0; b < fn.blocks.size(); ++b) {
            if (fn.blocks[b].pc == pc) return static_cast<int>(b);
        }
        return -1;
    };
    const auto win = [&](u64 a, u64 n, bool write) -> u8* {
        // Reject even transient out-of-bounds stores and overreads, which
        // comparing only the final image (including guards) cannot detect.
        if (n > len || a - (write ? dst : src) > len - n) return nullptr;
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
            case Op::ConditionalSelect32: r = u32(CondHolds(u32(arg(i, 0)), st.nzcv) ? arg(i, 1) : arg(i, 2)); break;
            case Op::ConditionalSelect64: r = CondHolds(u32(arg(i, 0)), st.nzcv) ? arg(i, 1) : arg(i, 2); break;
            case Op::A64ReadMemory8: case Op::A64ReadMemory16: case Op::A64ReadMemory32: case Op::A64ReadMemory64: case Op::A64ReadMemory128: {
                const u64 n = i.opcode == O(Op::A64ReadMemory8) ? 1 : i.opcode == O(Op::A64ReadMemory16) ? 2 : i.opcode == O(Op::A64ReadMemory32) ? 4 : i.opcode == O(Op::A64ReadMemory64) ? 8 : 16;
                const u8* p = win(arg(i, 1), n, false);
                if (!p) return false;
                std::memcpy(&r, p, n > 8 ? 8 : n);
                if (n == 16) std::memcpy(&hi[k], p + 8, 8);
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
            bi = find_block(b.succ[0]);
            if (bi < 0) return false;
            break;
        case BlockKindT::Cond: {
            const unsigned edge = CondHolds(b.cond, st.nzcv) ? 0 : 1;
            seen |= static_cast<u8>(1u << edge);
            bi = find_block(b.succ[edge]);
            if (bi < 0) return false;
            break;
        }
        case BlockKindT::CheckBit: {
            if (b.term_value == ~0u) return false;
            const typename decltype(fn.insts)::value_type& t = fn.insts[b.term_value];
            const u64 bit = t.args[0].kind == 1 ? val[t.args[0].ref] : t.args[0].imm;
            const unsigned edge = (bit & 1) ? 0 : 1;
            seen |= static_cast<u8>(1u << edge);
            bi = find_block(b.succ[edge]);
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

// True when `fn` behaves as memcpy(dst = X0, src = X1, len = X2) returning to X30 with X0 = dst, on
// a set of lengths and alignments, writes nothing outside [dst, dst + len), and keeps SP and
// X19..X30. Registers the AAPCS lets a callee clobber are not checked.
template <typename FunctionIR, typename BlockKindT>
bool BehavesAsMemcpy(const FunctionIR& fn) {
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
        std::memcpy(expected.data() + kGuard + doff, src.data() + kGuard + so, len);
        const u64 d = kDst + kGuard + doff;
        for (int r = 0; r < 31; ++r) st.x[r] = 0x5A5A000000000000ull + static_cast<u64>(r) * 0x1111;
        st.x[0] = d;
        st.x[1] = (alias ? kDst : kSrc) + kGuard + so;
        st.x[2] = len;
        st.x[30] = 0x7000ABC0;
        st.sp = 0x30000000;
        st.nzcv = 0x60000000;
        st.return_target = 0;
        if (!Run<FunctionIR, BlockKindT>(fn, st, 200000)) return false;
        if (st.return_target != 0x7000ABC0 || st.x[0] != d || st.sp != 0x30000000) return false;
        for (int r = 19; r < 31; ++r) {
            if (st.x[r] != (r == 30 ? 0x7000ABC0ull : 0x5A5A000000000000ull + u64(r) * 0x1111)) return false;
        }
        return dst == expected;
    };
    for (u64 len : lens) {
        for (u64 so : src_offs) {
            for (u64 doff : dst_offs) {
                if (!sample(len, so, doff, false)) return false;
            }
        }
    }
    // A shared memcpy/memmove implementation may have backward-copy and
    // equal-pointer branches. The emitter still delegates overlap to the guest.
    if (!st.CoveredAllEdges()) {
        for (u64 len : {129u, 256u, 4099u}) {
            if (!sample(len, 0, 0, true) || !sample(len, 0, 7, true) || !sample(len, 7, 0, true)) return false;
        }
    }
    return st.CoveredAllEdges();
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
                for (int r = 0; r < 31; ++r) st.x[r] = 0x5A5A000000000000ull + static_cast<u64>(r) * 0x1111;
                for (int q = 0; q < 32; ++q) {
                    st.v[q][0] = 0xC3C3000000000000ull + static_cast<u64>(q);
                    st.v[q][1] = 0x3C3C000000000000ull + static_cast<u64>(q);
                }
                st.x[0] = d;
                st.x[1] = val;
                st.x[2] = len;
                st.x[30] = 0x7000ABC0;
                st.sp = 0x30000000;
                st.nzcv = 0x60000000;
                st.return_target = 0;
                if (!Run<FunctionIR, BlockKindT>(fn, st, 200000)) return false;
                if (st.return_target != 0x7000ABC0 || st.x[0] != d || st.sp != 0x30000000) return false;
                for (int r = 19; r < 31; ++r) {
                    if (st.x[r] != (r == 30 ? 0x7000ABC0ull : 0x5A5A000000000000ull + u64(r) * 0x1111)) return false;
                }
                for (int q = 8; q < 16; ++q) {
                    if (st.v[q][0] != 0xC3C3000000000000ull + u64(q)) return false;
                }
                if (st.mem[0].bytes != expected) return false;
            }
        }
    }
    return st.CoveredAllEdges();
}

}  // namespace NxCpu::Aot::IrInterp
