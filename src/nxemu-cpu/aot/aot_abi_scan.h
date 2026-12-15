// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Verified AAPCS64 facts for the function tier. A compiled function may skip writing back a
// register at a return or a call only if nobody can read it there. The AAPCS says caller-saved
// registers (X9-X17, the upper vector registers, NZCV...) are dead at those points, but code that
// does not follow the AAPCS breaks that rule: LLVM machine-outlined functions pass values in X9-X17
// across BL and RET, and so can hand-written assembly. This scanner checks the rule on the module:
//  - RetKeep(f): registers of the AAPCS "dead at return" set that a direct caller of f (BL f) may
//    read after the call before writing them, following the caller's code. Tail calls into f (a
//    branch to f's start) add what the tail caller's own callers read.
//  - EntryReads(g): registers g may read on entry before writing them.
// Assumptions, by design: indirect calls (BLR, and BR X16/X17 as used by veneers and import
// stubs) and their returns follow the AAPCS (the outliner only makes direct calls), and so does a function more than kDepth call levels above the one
// being checked. Anything the scan cannot follow (indirect jump, SVC, untranslatable code, size
// limits) keeps every register live.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

namespace NxCpu::Aot::AbiScan {

struct Regs {
    std::uint32_t x = 0;  // X0..X30 (bit n = Xn)
    std::uint32_t q = 0;  // Q0..Q31
    bool nzcv = false;

    static constexpr Regs All() { return Regs{0x7FFFFFFFu, 0xFFFFFFFFu, true}; }
    constexpr Regs operator|(const Regs& o) const { return Regs{x | o.x, q | o.q, nzcv || o.nzcv}; }
    constexpr Regs operator&(const Regs& o) const { return Regs{x & o.x, q & o.q, nzcv && o.nzcv}; }
    constexpr Regs Minus(const Regs& o) const { return Regs{x & ~o.x, q & ~o.q, nzcv && !o.nzcv}; }
    constexpr bool Empty() const { return x == 0 && q == 0 && !nzcv; }
    constexpr bool operator==(const Regs& o) const { return x == o.x && q == o.q && nzcv == o.nzcv; }
    constexpr bool operator!=(const Regs& o) const { return !(*this == o); }
};

// AAPCS64: what a compiled function may leave unwritten at a return (X4-X7, X9-X18, Q4-Q7,
// Q16-Q31, NZCV) and at a call (X9-X17, Q16-Q31, NZCV).
inline constexpr Regs kRetDropped{0x0007FEF0u, 0xFFFF00F0u, true};
inline constexpr Regs kCallDropped{0x0003FE00u, 0xFFFF0000u, true};
// What an AAPCS callee reads on entry, of the registers above: arguments only (X0-X8, Q0-Q7)
inline constexpr Regs kAapcsEntryReads{0x000001FFu, 0x000000FFu, false};

enum class Kind : std::uint8_t {
    Jump,          // succ[0]
    Cond,          // succ[0] or succ[1]
    Call,          // BL call_target, then succ[0]
    CallIndirect,  // BLR, then succ[0]
    Return,
    IndirectTail,  // BR X16 / BR X17 (veneer, import stub): an indirect tail call
    Trap,          // BRK, UDF, HLT...: the program stops, nothing reads registers after it
    Unknown,       // other indirect jump, SVC, exception, untranslatable: everything is live
};

// One A64 basic block (side exits off: the block ends at its first branch)
struct Block {
    Kind kind = Kind::Unknown;
    std::uint64_t succ[2] = {0, 0};
    std::uint64_t call_target = 0;
    std::uint32_t switch_bound[2] = {0, 0};  // optional CMP+B.HI/LS bound for succ[0]/succ[1]
    Regs use;  // read before written in the block
    Regs def;  // written in the block
    std::uint8_t why = 0;  // Kind::Unknown: 1 untranslatable, 2 indirect jump, 4 other
};

// Front end for one block; returns false if the block cannot be translated
using Summarize = std::function<bool(std::uint64_t pc, Block& out)>;
// Optional jump-table resolver for Kind::Unknown indirect jumps reached with a switch bound
using ResolveSwitch = std::function<std::vector<std::uint64_t>(std::uint64_t pc, std::uint32_t bound)>;

class Scanner {
public:
    static constexpr int kDepth = 2;              // caller levels checked above the function
    static constexpr std::size_t kMaxSites = 512;  // direct callers per function, else all live
    static constexpr std::size_t kMaxWalkBlocks = 48;
    static constexpr std::size_t kMaxBlocksPerQuery = 20000;  // translations + walks

    // code: the module's code [base, base + size), 4-byte aligned
    Scanner(const std::uint8_t* code, std::uint64_t base, std::uint64_t size, Summarize summarize,
            ResolveSwitch resolve_switch = {})
        : m_summarize(std::move(summarize)), m_resolve_switch(std::move(resolve_switch)) {
        for (std::uint64_t off = 0; off + 4 <= size; off += 4) {
            std::uint32_t w;
            std::memcpy(&w, code + off, 4);
            const std::uint64_t pc = base + off;
            if ((w & 0xFC000000u) == 0x94000000u) {  // BL
                m_bl[pc + SignExtend(w & 0x03FFFFFFu, 26) * 4].push_back(pc);
            }
        }
        m_starts.reserve(m_bl.size());
        for (const auto& [t, sites] : m_bl) {
            m_starts.push_back(t);
        }
        std::sort(m_starts.begin(), m_starts.end());
        for (std::uint64_t off = 0; off + 4 <= size; off += 4) {
            std::uint32_t w;
            std::memcpy(&w, code + off, 4);
            const std::uint64_t pc = base + off;
            std::uint64_t t = 0;
            if ((w & 0xFC000000u) == 0x14000000u) {  // B
                t = pc + SignExtend(w & 0x03FFFFFFu, 26) * 4;
            } else if ((w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u) {  // B.cond, CBZ, CBNZ
                t = pc + SignExtend((w >> 5) & 0x7FFFFu, 19) * 4;
            } else if ((w & 0x7E000000u) == 0x36000000u) {  // TBZ, TBNZ
                t = pc + SignExtend((w >> 5) & 0x3FFFu, 14) * 4;
            } else {
                continue;
            }
            if (IsStart(t)) {
                m_tail[t].push_back(pc);
            }
        }
    }

    bool IsStart(std::uint64_t pc) const { return std::binary_search(m_starts.begin(), m_starts.end(), pc); }
    std::size_t NumStarts() const { return m_starts.size(); }
    std::size_t BlocksTranslated() const { return m_blocks.size(); }

    // Registers of kRetDropped that f's direct callers may read after it returns
    Regs RetKeep(std::uint64_t f) {
        m_budget = kMaxBlocksPerQuery;
        return RetKeepAt(f, 0);
    }

    // Diagnostics: what each direct caller of f reads after the call (depth 0)
    std::vector<std::pair<std::uint64_t, Regs>> ExplainRetKeep(std::uint64_t f) {
        std::vector<std::pair<std::uint64_t, Regs>> out;
        m_budget = kMaxBlocksPerQuery;
        if (const std::unordered_map<uint64_t, std::vector<uint64_t>>::iterator bl = m_bl.find(f); bl != m_bl.end()) {
            for (std::uint64_t site : bl->second) {
                std::uint64_t c = 0;
                const Regs at_ret = Container(site, c) ? RetKeepAt(c, 1) : Regs{};
                out.emplace_back(site, Walk(site + 4, kRetDropped, at_ret));
            }
        }
        if (const std::unordered_map<uint64_t, std::vector<uint64_t>>::iterator tail = m_tail.find(f); tail != m_tail.end()) {
            for (std::uint64_t site : tail->second) {
                std::uint64_t c = 0;
                if (Container(site, c) && c != f) out.emplace_back(site | (std::uint64_t{1} << 63), RetKeepAt(c, 1));
            }
        }
        return out;
    }

    // Registers g may read on entry (all registers when unknown)
    Regs EntryReads(std::uint64_t g) {
        m_budget = kMaxBlocksPerQuery;
        return EntryAt(g);
    }

private:
    static std::uint64_t SignExtend(std::uint32_t v, int bits) {
        const std::uint64_t m = std::uint64_t{1} << (bits - 1);
        return (static_cast<std::uint64_t>(v) ^ m) - m;
    }

    // Function that contains pc: the closest BL target at or below it
    bool Container(std::uint64_t pc, std::uint64_t& out) const {
        std::vector<uint64_t>::const_iterator it = std::upper_bound(m_starts.begin(), m_starts.end(), pc);
        if (it == m_starts.begin()) return false;
        out = *--it;
        return true;
    }

    const Block* GetBlock(std::uint64_t pc) {
        if (const std::unordered_map<uint64_t, Block>::iterator it = m_blocks.find(pc); it != m_blocks.end()) {
            return &it->second;
        }
        if (m_budget == 0) return nullptr;
        --m_budget;
        Block b;
        if (!m_summarize(pc, b)) {
            b = Block{};
            b.kind = Kind::Unknown;
            b.why = 1;
        }
        return &m_blocks.emplace(pc, b).first->second;
    }

    // Registers (of cand) live at `start`. at_return: what is live after a return from the walked
    // code; a branch to another function's start is a tail call (its entry reads, then at_return).
    Regs Walk(std::uint64_t start, const Regs& cand, const Regs& at_return) {
        if (m_budget == 0) return cand;
        --m_budget;
        std::vector<std::uint64_t> order;
        std::unordered_map<std::uint64_t, std::size_t> index;
        std::vector<const Block*> blocks;
        std::unordered_map<std::uint64_t, std::uint32_t> switch_bounds;
        std::unordered_map<std::size_t, std::vector<std::uint64_t>> resolved_switches;
        const auto add = [&](std::uint64_t pc) {
            if (index.count(pc)) return;
            if (order.size() >= kMaxWalkBlocks) {
                return;  // not followed: all live (live_at)
            }
            index.emplace(pc, order.size());
            order.push_back(pc);
            blocks.push_back(nullptr);
        };
        add(start);
        for (std::size_t i = 0; i < order.size(); ++i) {
            const Block* b = GetBlock(order[i]);
            blocks[i] = b;
            if (!b) {
                continue;  // budget spent: all live
            }
            const auto follow = [&](std::uint64_t t) {
                if (t != start && IsStart(t)) return;  // tail call
                add(t);
            };
            switch (b->kind) {
            case Kind::Jump: follow(b->succ[0]); break;
            case Kind::Cond:
                if (b->switch_bound[0]) switch_bounds[b->succ[0]] = b->switch_bound[0];
                if (b->switch_bound[1]) switch_bounds[b->succ[1]] = b->switch_bound[1];
                follow(b->succ[0]);
                follow(b->succ[1]);
                break;
            case Kind::Call: case Kind::CallIndirect: add(b->succ[0]); break;
            case Kind::Unknown:
                if (b->why == 2 && m_resolve_switch) {
                    if (const std::unordered_map<uint64_t, uint32_t>::iterator sbit = switch_bounds.find(order[i]); sbit != switch_bounds.end()) {
                        std::vector<uint64_t> targets = m_resolve_switch(order[i], sbit->second);
                        if (!targets.empty()) {
                            for (std::uint64_t t : targets) follow(t);
                            resolved_switches.emplace(i, std::move(targets));
                        }
                    }
                }
                break;
            default: break;
            }
        }
        // live at a successor pc: a block of the walk, a tail call, or unknown
        std::vector<Regs> live(order.size());
        const auto live_at = [&](std::uint64_t t) -> Regs {
            if (t != start && IsStart(t)) {
                return (EntryAt(t) | at_return) & cand;
            }
            const std::unordered_map<uint64_t, size_t>::iterator it = index.find(t);
            return it == index.end() ? cand : live[it->second];
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t i = order.size(); i-- > 0;) {
                const Block* b = blocks[i];
                Regs in = cand;
                if (b) {
                    Regs out;
                    switch (b->kind) {
                    case Kind::Jump: out = live_at(b->succ[0]); break;
                    case Kind::Cond: out = live_at(b->succ[0]) | live_at(b->succ[1]); break;
                    case Kind::Call: out = (EntryAt(b->call_target) & cand) | live_at(b->succ[0]); break;
                    case Kind::CallIndirect: out = (kAapcsEntryReads & cand) | live_at(b->succ[0]); break;
                    case Kind::Return: out = at_return & cand; break;
                    case Kind::IndirectTail: out = (kAapcsEntryReads | at_return) & cand; break;
                    case Kind::Trap: out = Regs{}; break;
                    default:
                        if (const std::unordered_map<size_t, std::vector<uint64_t>>::iterator sw = resolved_switches.find(i); sw != resolved_switches.end()) {
                            for (std::uint64_t t : sw->second) out = out | live_at(t);
                        } else {
                            out = cand;
                        }
                        break;
                    }
                    in = (b->use | out.Minus(b->def)) & cand;
                }
                if (in != live[i]) {
                    live[i] = in;
                    changed = true;
                }
            }
        }
        return live[0];
    }

    // Least fixpoint over recursion (Tarjan style): a query that meets one still in progress uses
    // its value so far. The query at the head of such a cycle repeats until stable; the ones
    // inside it are not memoized, since they used a value that may still grow.
    struct Memo {
        Regs value;
        int stack = -1;  // >= 0 while in progress
    };
    template<class Map, class Key, class Compute>
    Regs Fix(Map& memo, const Key& key, const Regs& give_up, Compute compute) {
        if (const typename Map::iterator it = memo.find(key); it != memo.end()) {
            if (it->second.stack >= 0) m_low = std::min(m_low, it->second.stack);
            return it->second.value;
        }
        const int me = m_stack++;
        memo[key] = Memo{Regs{}, me};
        const int outer_low = m_low;
        Regs r;
        for (int iter = 0;; ++iter) {
            m_low = kNoLow;
            r = compute();
            if (m_low < me) {  // depends on an outer query still in progress
                const int low = m_low;
                memo.erase(key);
                --m_stack;
                m_low = std::min(outer_low, low);
                return r;
            }
            if (m_low != me || r == memo[key].value) break;
            memo[key].value = r;
            if (iter == 8) {
                r = give_up;
                break;
            }
        }
        m_low = outer_low;
        --m_stack;
        memo[key] = Memo{r, -1};
        return r;
    }

    Regs EntryAt(std::uint64_t g) {
        return Fix(m_entry, g, Regs::All(), [&] { return Walk(g, Regs::All(), Regs{}); });
    }

    Regs RetKeepAt(std::uint64_t f, int depth) {
        if (depth > kDepth) {
            return Regs{};  // assumed AAPCS
        }
        return Fix(m_ret, std::make_pair(f, depth), kRetDropped, [&] { return RetKeepOnce(f, depth); });
    }

    Regs RetKeepOnce(std::uint64_t f, int depth) {
        Regs r;
        const std::unordered_map<uint64_t, std::vector<uint64_t>>::iterator bl = m_bl.find(f);
        const std::unordered_map<uint64_t, std::vector<uint64_t>>::iterator tail = m_tail.find(f);
        const std::size_t n = (bl != m_bl.end() ? bl->second.size() : 0) + (tail != m_tail.end() ? tail->second.size() : 0);
        if (n > kMaxSites) {
            return kRetDropped;
        }
        if (bl != m_bl.end()) {
            for (std::uint64_t site : bl->second) {
                std::uint64_t c = 0;
                const Regs at_ret = Container(site, c) ? RetKeepAt(c, depth + 1) : Regs{};
                r = r | Walk(site + 4, kRetDropped, at_ret);
                if (r == kRetDropped) return r;
            }
        }
        if (tail != m_tail.end()) {
            for (std::uint64_t site : tail->second) {
                std::uint64_t c = 0;
                if (Container(site, c) && c != f) {
                    r = r | RetKeepAt(c, depth + 1);
                }
            }
        }
        if (m_budget == 0) {
            return kRetDropped;
        }
        return r & kRetDropped;
    }

    static constexpr int kNoLow = 1 << 30;

    Summarize m_summarize;
    ResolveSwitch m_resolve_switch;
    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> m_bl;    // target -> BL sites
    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> m_tail;  // start -> branch sites
    std::vector<std::uint64_t> m_starts;
    std::unordered_map<std::uint64_t, Block> m_blocks;
    std::unordered_map<std::uint64_t, Memo> m_entry;
    std::map<std::pair<std::uint64_t, int>, Memo> m_ret;
    std::size_t m_budget = 0;  // block translations and walks left for this query
    int m_stack = 0;
    int m_low = kNoLow;
};

// Fills fn's verified ABI facts (FunctionIR.abi_known, ret_keep, call_keep)
template<class FunctionIR, class BlockKindT>
void Annotate(FunctionIR& fn, Scanner& scan) {
    fn.abi_known = true;
    fn.ret_keep = scan.RetKeep(fn.entry);
    fn.call_keep.clear();
    for (const typename decltype(fn.blocks)::value_type& b : fn.blocks) {
        if (b.kind == static_cast<std::uint32_t>(BlockKindT::Call) ||
            b.kind == static_cast<std::uint32_t>(BlockKindT::TailCall)) {
            fn.call_keep[b.end_pc] = scan.EntryReads(b.call_target) & kCallDropped;
        }
    }
}

}  // namespace NxCpu::Aot::AbiScan
