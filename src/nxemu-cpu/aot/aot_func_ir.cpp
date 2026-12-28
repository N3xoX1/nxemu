// C2.0 spike: function discovery and stitching of Dynarmic IR blocks into one function.
// Each A64 basic block is translated by Dynarmic's own A64 frontend (side exits off, so a block
// ends at the first branch) and goes through the same block passes as the JIT. The blocks are
// then linked by their terminals into a control flow graph that the two backends consume.
#include "aot_ir_types.h"
#include "aot_runtime.h"
#include <set>

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>

#include "dynarmic/frontend/A64/a64_ir_emitter.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/opt/passes.h"
#include "dynarmic/ir/terminal.h"
#include "dynarmic/ir/value.h"
#include "local_branch.h"

namespace NxCpu::Aot::Internal {

using namespace Dynarmic;

u32 SlotTable::Get(u64 pc) {
    const std::map<u64, u32>::iterator it = index.find(pc);
    if (it != index.end()) {
        return it->second;
    }
    const u32 i = static_cast<u32>(pcs.size());
    index.emplace(pc, i);
    pcs.push_back(pc);
    return i;
}

namespace {

ArgRec MakeArg(const IR::Value& v) {
    ArgRec a{};
    if (v.IsEmpty()) {
        return a;
    }
    a.type = static_cast<u16>(v.GetType());
    if (!v.IsImmediate()) {
        a.kind = 1;
        const IR::Inst* inst = v.GetInstRecursive();
        a.ref = inst->GetName() - 1;
        a.type = static_cast<u16>(inst->GetType());
        return a;
    }
    a.kind = 2;
    switch (v.GetType()) {
    case IR::Type::A64Reg:
        a.imm = static_cast<u64>(v.GetA64RegRef());
        break;
    case IR::Type::A64Vec:
        a.imm = static_cast<u64>(v.GetA64VecRef());
        break;
    case IR::Type::Cond:
        a.imm = static_cast<u64>(v.GetCond());
        break;
    case IR::Type::AccType:
        a.imm = static_cast<u64>(v.GetAccType());
        break;
    case IR::Type::NZCVFlags:
        a.imm = 0;
        break;
    default:
        a.imm = v.GetImmediateAsU64();
        break;
    }
    return a;
}

A64::TranslationOptions TranslationOptionsFor(const GuestCpuFeatures& guest) {
    A64::TranslationOptions options{};
    options.define_unpredictable_behaviour = true;
    options.wall_clock_cntpct = true;
    options.side_exits = false;
    options.atomics_as_exclusives = true;
    options.arch_features = guest.arch_features;
    options.virtual_address_bits = guest.virtual_address_bits;
    return options;
}

}  // namespace

FunctionIR BuildFunction(u64 entry, u32 fpcr, const CodeReader& read, SlotTable& slots, const StartPredicate& is_start,
                         bool integer_regions, const CodeReader& peek_leaf, u32 region_budget,
                         const AotDispatchTable* linked, bool precise_exits, bool join_suffixes, bool group_leaves,
                         bool group_imports, bool inline_registers, bool local_branch, const CodeBlockReader& read_table,
                         const StartPredicate& is_target, const CallProfile* profile, bool learn_targets, bool hot_pgo,
                         const GuestCpuFeatures& guest) {
    const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    FunctionIR fn;
    fn.entry = entry;
    fn.hot_pgo = hot_pgo;

    struct Pending {
        std::unique_ptr<IR::Block> block;
        BlockRec rec;
    };
    std::map<u64, Pending> blocks;
    std::deque<u64> work{entry};
    fn.needs_default_fpcr = false;
    bool sensitive = false;
    const auto get_code = [&](u64 vaddr) {
        std::optional<uint32_t> word = read(vaddr);
        if (word) {
            // A64 SIMD/FP (op0 = x111), SVE (0010), and system instructions.
            const u32 group = (*word >> 25) & 15;
            sensitive |= (group & 7) == 7 || group == 2 || (*word >> 22) == (0xD5000000u >> 22);
        }
        return word;
    };
    const A64::TranslationOptions options = TranslationOptionsFor(guest);

    // Small functions of the module are copied into their caller. Each copy has its own blocks, named by
    // the guest address and the number of the copy: they keep the guest state of the call (X30 included),
    // and a return goes on in the caller. A call out of a copy returns there too. The copy of a function
    // reached by a tail call has no block to resume: it leaves like the function itself.
    struct Copy {
        u64 resume = 0;       // name of the block after the call, 0 after a tail call
        std::set<u64> code;   // its instructions
        bool cold = false;
        bool writes_x30 = false;  // PGO multi-level copy that executes BL or saves/restores X30
        u64 cold_ret = 0;         // shared cold IndirectJump block when X30 != resume on RET
    };
    const u32 max_copy = hot_pgo ? 128u : kMaxCopy;
    const u32 max_copied = hot_pgo ? 384u : kMaxCopied;
    const u32 max_copies = hot_pgo ? 128u : kMaxCopies;
    std::vector<Copy> copies(1);
    u32 copied = 0;
    // The standard PLT sequence: ADRP X16; LDR X17,[X16,#]; ADD X16,X16,#; BR X17. Returns the address of
    // the pointer that the guest linker filled.
    const auto import_pointer = [&](u64 pc) -> std::optional<u64> {
        if (!peek_leaf || !group_imports) return std::nullopt;
        const std::optional<uint32_t> page = peek_leaf(pc);
        if (!page || (*page & 0x9F00001F) != 0x90000010) return std::nullopt;
        const std::optional<uint32_t> load = peek_leaf(pc + 4), add = peek_leaf(pc + 8), jump = peek_leaf(pc + 12);
        if (!load || (*load & 0xFFC003FF) != 0xF9400211 || !add || (*add & 0xFFC003FF) != 0x91000210 || !jump ||
            *jump != 0xD61F0220) return std::nullopt;
        const u64 pages = (*page >> 29 & 3) | (*page >> 5 & 0x7FFFF) << 2;
        return (pc & ~u64{0xFFF}) + (static_cast<u64>(static_cast<s64>(pages << 43) >> 43) << 12) + (*load >> 10 & 0xFFF) * 8;
    };
    // The function behind an import, as the pointer is now. Only a guess: the code tests it.
    const auto import_target = [&](u64 pc) -> std::optional<u64> {
        const std::optional<u64> pointer = import_pointer(pc);
        u64 target = 0;
        if (!pointer || !read_table || !read_table(*pointer, &target, sizeof(target)) || !target || (target & 3) ||
            target >> kCopyShift || !peek_leaf(target)) return std::nullopt;
        return target;
    };
    // The instructions of a function if it can be copied. Normally it has no call, loop, system instruction
    // or write to X30, so that every RET goes back to the call. Under hot_pgo at depth 0 (called from the
    // root function), small acyclic non-leaf functions with direct BL and/or X30 save/restore are also
    // eligible (writes_x30 = true), with an exact X30 == resume guard at RET and leaf-only level-2 inlining.
    const auto copy_code = [&](u64 start, std::set<u64>& seen, bool allow_calls, bool& writes_x30) {
        writes_x30 = false;
        const u32 limit = std::min(max_copy, max_copied - std::min(copied, max_copied));
        if (import_pointer(start)) {
            for (int k = 0; k < 4; ++k) seen.insert(start + 4 * k);
            return true;
        }
        const StartPredicate& starts = is_target ? is_target : is_start;
        std::vector<u64> todo{start};
        bool adr = false, indirect = false;
        u32 cost = 0;  // without the constants
        while (!todo.empty()) {
            u64 pc = todo.back();
            todo.pop_back();
            while (true) {
                if (pc != start && starts(pc)) break;  // another function: called from here
                if (!seen.insert(pc).second) break;
                const std::optional<uint32_t> word = cost < limit && seen.size() <= 2 * limit ? peek_leaf(pc) : std::nullopt;
                if (!word) return false;
                const u32 w = *word, rd = w & 31, rn = w >> 5 & 31;
                const bool constant = (w & 0x1F800000) == 0x12800000 && (w >> 29 & 3) != 1;  // MOVZ, MOVN, MOVK
                cost += !constant && (w & 0x9F000000) != 0x90000000;                          // ADRP
                const auto target = [&](int shift, int bits) {
                    return pc + 4 * (static_cast<s64>(static_cast<u64>(w >> shift) << (64 - bits)) >> (64 - bits));
                };
                if (IsReturn(w)) break;
                if ((w & 0xFFFFFC1F) == 0xD61F0000 && rn != 30) {  // BR: a tail call, or a jump table
                    indirect = true;
                    break;
                }
                if (w >> 26 == 5) {  // B
                    const u64 to = target(0, 26);
                    if (to > pc && to - start < 4 * max_copy) todo.push_back(to);
                    else if (to - start <= pc - start) return false;
                    break;
                }
                const bool test = (w & 0x7E000000) == 0x36000000;
                if (test || (w & 0xFF000010) == 0x54000000 || (w & 0x7E000000) == 0x34000000) {
                    const u64 to = target(5, test ? 14 : 19);
                    if (to <= pc || to - start >= 4 * max_copy) return false;
                    todo.push_back(to);
                } else if ((w >> 26) == 0x25) {  // BL imm26
                    if (!allow_calls || !group_leaves) return false;
                    const u64 to = target(0, 26);
                    if (to == start || to == entry) return false;  // avoid recursive inlining
                    writes_x30 = true;
                } else if ((w >> 26 & 7) == 5) {  // other branches and system instructions
                    const bool harmless = w == 0xD503201F || (w & 0xFFFFF0FF) == 0xD50330BF ||  // NOP, DMB
                                          (w & 0xFFFFFF1F) == 0xD503231F ||                      // PACIASP, AUTIBSP...
                                          (w & 0xFFFFFFC0) == 0xD53BD040 ||                      // TPIDR_EL0
                                          (w & 0xFFFFFFE0) == 0xD53BE020;                        // CNTPCT_EL0
                    if (!harmless || rd == 30) return false;
                } else if ((w >> 25 & 5) == 4) {  // loads and stores
                    const bool simd = w >> 26 & 1, exclusive = (w & 0x3F000000) == 0x08000000;
                    const bool pair = exclusive || (w & 0x3A000000) == 0x28000000;
                    if (!group_leaves || rn == 30) return false;
                    const bool touches_x30 = (!simd && (rd == 30 || (pair && (w >> 10 & 31) == 30))) ||
                                             ((w >> 16 & 31) == 30 && (exclusive || (w & 0x3B200C00) == 0x38200000));
                    if (touches_x30) {
                        if (!allow_calls || exclusive) return false;
                        writes_x30 = true;
                    }
                } else if (rd == 30) {
                    if (!allow_calls || !group_leaves) return false;
                    writes_x30 = true;
                }
                adr |= (w & 0x1F000000) == 0x10000000;
                pc += 4;
            }
        }
        if ((adr || writes_x30) && indirect) return false;
        copied += cost;
        return true;
    };
    const auto add_copy = [&](u64 pc, u64 resume, std::set<u64> code, bool writes_x30 = false) {
        copies.push_back({resume, std::move(code), false, writes_x30, 0});
        return CopyName(pc, copies.size() - 1);
    };
    // The name of a new copy of the function, or 0
    const auto copy_function = [&](u64 target, u64 resume, bool allow_calls = false, bool inherit_writes_x30 = false) -> u64 {
        std::set<u64> code;
        if (!peek_leaf || copies.size() + 2 >= max_copies) return 0;
        if (!inline_registers && !group_leaves && !import_pointer(target)) return 0;
        bool writes_x30 = false;
        if (!copy_code(target, code, allow_calls, writes_x30)) return 0;
        return add_copy(target, resume, std::move(code), writes_x30 || inherit_writes_x30);
    };
    // Goes on in a copy of the function instead of calling it
    const auto copy_call = [&](BlockRec& rec, bool allow_calls = false, bool inherit_writes_x30 = false) {
        const u64 name = copy_function(rec.call_target, rec.succ[0], allow_calls, inherit_writes_x30);
        if (!name) return;
        rec.kind = static_cast<u32>(BlockKind::Jump);
        rec.succ[0] = name;
        rec.call_slot = ~0u;
    };

    // An indirect call or jump that nearly always goes to one function: that function is called directly,
    // or copied, behind a test of the address. The others go through the instruction itself, in a block of
    // its own. Without a profile the instruction gets a slot, which tells later where it went.
    const auto guess_target = [&](IR::Block& block, BlockRec& rec, u64 copy, u64 back) {
        const u64 site = A64::LocationDescriptor{block.EndLocation()}.PC() - 4;
        const std::optional<u32> word = read(site);
        if (copies[copy].cold || !word || (*word & 0xFFDFFC1F) != 0xD61F0000) return;  // BR or BLR
        const CallProfile::const_iterator known = profile ? profile->find(site) : CallProfile::const_iterator{};
        if (!profile || known == profile->end()) {
            if (learn_targets) rec.call_slot = slots.Get(TargetCellName(site));
            return;
        }
        const CallProfileTargets pt = known->second;
        const u64 target = pt.primary;
        const u32 rn = (*word >> 5) & 31;
        const bool bimorphic = pt.IsBimorphic() && pt.secondary != target && copies.size() + 3 <= max_copies;
        if (pt.IsMegamorphic() || rn == 30 || copies.size() + (bimorphic ? 3 : 2) > max_copies) return;
        IR::Value to;
        for (const IR::Inst& inst : block) {
            if (inst.GetOpcode() == IR::Opcode::A64SetPC) to = inst.GetArg(0);
        }
        if (to.IsEmpty() || to.IsImmediate()) return;
        for (IR::Inst& inst : block) {
            if (inst.GetOpcode() == IR::Opcode::A64SetPC || inst.GetOpcode() == IR::Opcode::PushRSB) inst.Invalidate();
        }
        A64::IREmitter ir{block, A64::LocationDescriptor{site, FP::FPCR{fpcr}, false}};
        ir.SetCheckBit(ir.IsZero(ir.Sub(IR::U64{to}, ir.Imm64(target))));
        rec.kind = static_cast<u32>(BlockKind::CheckBit);
        // A BR leaves X30 as the copy has it, a BLR sets it
        const bool inherit_writes_x30 = (*word & 0x200000) == 0 && copies[copy].writes_x30;
        rec.succ[0] = copy_function(target, back, false, inherit_writes_x30);
        if (!rec.succ[0]) rec.succ[0] = add_copy(target, back, {}, inherit_writes_x30);
        work.push_back(rec.succ[0]);
        if (bimorphic) {
            // Second polymorphic guard: test Xn against pt.secondary before falling back to cold indirect BLR/BR.
            const u64 guard2_name = add_copy(site, back, {});
            auto [git, g_ins] = blocks.try_emplace(guard2_name);
            if (g_ins) {
                const A64::LocationDescriptor gloc{site, FP::FPCR{fpcr}, false};
                git->second.block = std::make_unique<IR::Block>(gloc);
                A64::IREmitter ir2{*git->second.block, gloc};
                ir2.SetCheckBit(ir2.IsZero(ir2.Sub(ir2.GetX(static_cast<A64::Reg>(rn)), ir2.Imm64(pt.secondary))));
                BlockRec& grec = git->second.rec;
                grec.pc = guard2_name;
                grec.end_pc = CopyName(site + 4, CopyOf(guard2_name));
                grec.guest_insts = 0;
                grec.kind = static_cast<u32>(BlockKind::CheckBit);
                grec.succ[0] = copy_function(pt.secondary, back, false, inherit_writes_x30);
                if (!grec.succ[0]) grec.succ[0] = add_copy(pt.secondary, back, {}, inherit_writes_x30);
                grec.succ[1] = add_copy(site, back, {site});
                copies.back().cold = true;
                rec.succ[1] = guard2_name;
                work.push_back(grec.succ[0]);
                work.push_back(grec.succ[1]);
                return;
            }
        }
        rec.succ[1] = add_copy(site, back, {site});
        copies.back().cold = true;
        work.push_back(rec.succ[1]);
    };

    // A real BL/BLR already materializes the full guest state. If its
    // return PC has a translation, reuse that entry via a revocable slot.
    // Never cut an arbitrary internal block or an existing loop backedge.
    std::set<u64> continuations;
    std::map<u64, uint32_t> switch_bounds;
    const auto read_table_bytes = [&](u64 addr, void* dst, size_t size) -> bool {
        if (read_table) return read_table(addr, dst, size);
        uint8_t* out = static_cast<uint8_t*>(dst);
        for (size_t off = 0; off < size; ) {
            const u64 aligned = (addr + off) & ~u64{3};
            const std::optional<uint32_t> w = read(aligned);
            if (!w) return false;
            const size_t shift = static_cast<size_t>((addr + off) & 3u);
            const size_t take = std::min<size_t>(4u - shift, size - off);
            std::memcpy(out + off, reinterpret_cast<const uint8_t*>(&*w) + shift, take);
            off += take;
        }
        return true;
    };
    u32 translated = 0;
    while (!work.empty()) {
        const u64 name = work.front();
        work.pop_front();
        auto [it, inserted] = blocks.try_emplace(name);
        if (!inserted) continue;
        const u64 pc = GuestPc(name), copy = CopyOf(name);
        const auto named = [copy](u64 at) { return CopyName(at, copy); };
        const auto local = [&](u64 at) { return copy ? copies[copy].code.contains(at) : at == entry || !is_start(at); };
        // A tail call leaves this function, but only the copied one if it is in a copy
        const u64 resume = copies[copy].resume;
        const auto leave = [&](BlockRec& rec, u64 target) {
            rec.kind = static_cast<u32>(resume ? BlockKind::Call : BlockKind::TailCall);
            rec.call_target = target;
            if (resume) rec.succ[0] = rec.end_pc = resume;
            if (copy || is_start(target)) copy_call(rec, hot_pgo && copy == 0, copies[copy].writes_x30);
            if (rec.kind != static_cast<u32>(BlockKind::Jump)) rec.call_slot = slots.Get(target);
            if (rec.succ[0]) work.push_back(rec.succ[0]);
        };
        auto& [block, rec] = it->second;
        const A64::LocationDescriptor loc{pc, FP::FPCR{fpcr}, false};
        block = std::make_unique<IR::Block>(loc);
        rec.pc = name;
        rec.cold = copies[copy].cold;
        // A conditional side exit or call continuation can also land at a function
        // boundary. A zero-length tail block lets the normal linker handle that edge.
        // Stop expanding the graph only at a new block. Backedges to
        // existing blocks stay local even when the budget is exhausted.
        if (!local(pc) || (linked && continuations.count(name)) || (region_budget && translated >= region_budget)) {
            rec.end_pc = name;
            leave(rec, pc);
            continue;
        }
        sensitive = false;
        // The taken successor is often translated before the fallthrough,
        // which may end in the same sequence. Join at an existing local
        // header, preserving a normal CFG edge with no ABI transition.
        const std::map<u64, Pending>::iterator next_block = std::next(it);
        const std::optional<u64> import = copies.size() + 2 <= max_copies ? import_target(pc) : std::nullopt;
        if (import) {
            // The pointer read here is compared with the function seen at compile time. The function
            // is called directly, or copied, and any other one goes through the BR.
            bool ok = true;
            for (int k = 0; k < 4 && ok; ++k) {
                const std::optional<uint32_t> word = read(pc + 4 * k);
                ok = word && (k == 3 || A64::TranslateSingleInstruction(*block, loc.AdvancePC(4 * k), *word, options));
            }
            if (!ok) {
                fn.error = "unexpected control flow in import";
                return fn;
            }
            A64::IREmitter ir{*block, loc.AdvancePC(12)};
            ir.SetCheckBit(ir.IsZero(ir.Sub(ir.GetX(A64::Reg::R17), ir.Imm64(*import))));
            ir.SetTerm(IR::Term::CheckBit{IR::Term::LinkBlock{loc.SetPC(*import)}, IR::Term::LinkBlock{loc.AdvancePC(12)}});
            block->SetEndLocation(loc.AdvancePC(12));
        } else if (join_suffixes && next_block != blocks.end() && next_block->second.rec.guest_insts && CopyOf(next_block->first) == copy) {
            A64::TranslateUntil(*block, loc, get_code, options, GuestPc(next_block->first));
        } else {
            A64::Translate(*block, loc, get_code, options);
        }
        // MRS FPSR is compiled: it adds the sticky host flags like the exit does
        (void)precise_exits;
        if (integer_regions && sensitive) {
            // Avoid translating the rest of the graph and emitting machine
            // code that an FPCR guard would immediately reject on this tier.
            fn.error = "function requires FPCR-aware translation";
            return fn;
        }
        fn.needs_default_fpcr |= sensitive;
        // Match NXEmu's Dynarmic cache maintenance policy. In particular
        // DC ZVA becomes aligned writes with the usual fault/dirty handling.
        static const A64::UserConfig cache_config = [] {
            A64::UserConfig cfg;
            cfg.dczid_el0 = 4;
            return cfg;
        }();
        Optimization::A64CallbackConfigPass(*block, cache_config);
        Optimization::A64GetSetElimination(*block, true);
        Optimization::DeadCodeElimination(*block);
        Optimization::ConstantPropagation(*block);
        Optimization::DeadCodeElimination(*block);

        rec.end_pc = named(A64::LocationDescriptor{block->EndLocation()}.PC());
        rec.guest_insts = static_cast<u32>(block->CycleCount());
        translated += rec.guest_insts;
        rec.term_value = ~0u;
        rec.call_slot = ~0u;
        if (import) {
            rec.kind = static_cast<u32>(BlockKind::CheckBit);
            const bool inherit_writes_x30 = copies[copy].writes_x30;
            rec.succ[0] = copy_function(*import, resume, false, inherit_writes_x30);
            if (!rec.succ[0]) rec.succ[0] = add_copy(*import, resume, {}, inherit_writes_x30);
            rec.succ[1] = add_copy(pc + 12, resume, {pc + 12});
            copies.back().cold = true;
            work.push_back(rec.succ[0]);
            work.push_back(rec.succ[1]);
            continue;
        }
        bool push_rsb = false;
        for (const IR::Inst& inst : *block) {
            push_rsb |= inst.GetOpcode() == IR::Opcode::PushRSB;
            if (inst.ExitsOnDataAbort()) fn.error = "instruction that exits on a data abort";
        }
        const IR::Terminal& term = block->GetTerminal();
        const auto link_pc = [](const IR::Terminal& t, bool& ok) -> u64 {
            if (const IR::Term::LinkBlock* l = boost::get<IR::Term::LinkBlock>(&t)) {
                ok = true;
                return A64::LocationDescriptor{l->next}.PC();
            }
            if (const IR::Term::LinkBlockFast* l = boost::get<IR::Term::LinkBlockFast>(&t)) {
                ok = true;
                return A64::LocationDescriptor{l->next}.PC();
            }
            ok = false;
            return 0;
        };
        bool ok = false;
        if (const u64 next = link_pc(term, ok); ok) {
            if (push_rsb) {
                rec.kind = static_cast<u32>(BlockKind::Call);
                rec.call_target = next;
                rec.succ[0] = rec.end_pc;
                copy_call(rec, hot_pgo && copy == 0, false);
                if (rec.kind == static_cast<u32>(BlockKind::Jump)) {
                    work.push_back(rec.succ[0]);
                    continue;
                }
                rec.call_slot = slots.Get(next);
                if (linked && !blocks.count(rec.end_pc) && linked->LookupFunction(rec.end_pc))
                    continuations.insert(rec.end_pc);
                work.push_back(rec.end_pc);
            } else if (local(next)) {
                rec.kind = static_cast<u32>(BlockKind::Jump);
                rec.succ[0] = named(next);
                work.push_back(rec.succ[0]);
            } else {
                leave(rec, next);
            }
        } else if (const IR::Term::If* t = boost::get<IR::Term::If>(&term)) {
            bool a = false, b = false;
            rec.succ[0] = named(link_pc(t->then_, a));
            rec.succ[1] = named(link_pc(t->else_, b));
            rec.kind = static_cast<u32>(BlockKind::Cond);
            rec.cond = static_cast<u32>(t->if_);
            if (!a || !b) {
                fn.error = "unsupported conditional branch terminal";
                return fn;
            }
            work.push_back(rec.succ[0]);
            work.push_back(rec.succ[1]);
            if (local_branch) {
                if (uint32_t c = NxCpu::Aot::ExtractSwitchBound(*block, rec.cond, false)) {
                    switch_bounds[rec.succ[1]] = c;
                }
                if (uint32_t c = NxCpu::Aot::ExtractSwitchBound(*block, rec.cond, true)) {
                    switch_bounds[rec.succ[0]] = c;
                }
            }
        } else if (const IR::Term::CheckBit* cb = boost::get<IR::Term::CheckBit>(&term)) {
            bool a = false, b = false;
            rec.succ[0] = named(link_pc(cb->then_, a));
            rec.succ[1] = named(link_pc(cb->else_, b));
            rec.kind = static_cast<u32>(BlockKind::CheckBit);
            if (!a || !b) {
                fn.error = "unsupported test branch terminal";
                return fn;
            }
            work.push_back(rec.succ[0]);
            work.push_back(rec.succ[1]);
        } else if (boost::get<IR::Term::PopRSBHint>(&term)) {
            rec.kind = static_cast<u32>(BlockKind::Return);
            if (resume && copies[copy].writes_x30) {
                // This multi-level copy executed BL or wrote X30: guard that X30 matches the caller's resume PC.
                IR::Value ret_pc;
                for (const IR::Inst& inst : *block) {
                    if (inst.GetOpcode() == IR::Opcode::A64SetPC) ret_pc = inst.GetArg(0);
                }
                if (ret_pc.IsEmpty()) {
                    fn.error = "copied return without PC";
                    return fn;
                }
                for (IR::Inst& inst : *block) {
                    if (inst.GetOpcode() == IR::Opcode::A64SetPC) inst.Invalidate();
                }
                const u64 ret_site = GuestPc(rec.end_pc) - 4;
                const A64::LocationDescriptor rloc{ret_site, FP::FPCR{fpcr}, false};
                A64::IREmitter ir{*block, rloc};
                ir.SetCheckBit(ir.IsZero(ir.Sub(IR::U64{ret_pc}, ir.Imm64(GuestPc(resume)))));
                rec.kind = static_cast<u32>(BlockKind::CheckBit);
                rec.succ[0] = resume;
                if (!copies[copy].cold_ret) {
                    const u64 cold_ret = add_copy(ret_site, 0, {});
                    copies.back().cold = true;
                    copies[copy].cold_ret = cold_ret;
                    auto [cit, c_ins] = blocks.try_emplace(cold_ret);
                    if (c_ins) {
                        cit->second.block = std::make_unique<IR::Block>(rloc);
                        A64::IREmitter cir{*cit->second.block, rloc};
                        cir.SetPC(cir.GetX(A64::Reg::R30));
                        BlockRec& crec = cit->second.rec;
                        crec.pc = cold_ret;
                        crec.end_pc = CopyName(ret_site + 4, CopyOf(cold_ret));
                        crec.guest_insts = 0;
                        crec.kind = static_cast<u32>(BlockKind::IndirectJump);
                        crec.cold = true;
                        crec.term_value = ~0u;
                        crec.call_slot = ~0u;
                    }
                }
                rec.succ[1] = copies[copy].cold_ret;
                work.push_back(rec.succ[0]);
            } else if (resume) {  // to the call: X30 has not changed
                rec.kind = static_cast<u32>(BlockKind::Jump);
                rec.succ[0] = resume;
                work.push_back(rec.succ[0]);
            }
        } else if (boost::get<IR::Term::FastDispatchHint>(&term) || boost::get<IR::Term::ReturnToDispatch>(&term)) {
            bool set_pc = false;
            bool set_fpcr = false;
            for (const IR::Inst& inst : *block) {
                set_pc |= inst.GetOpcode() == IR::Opcode::A64SetPC;
                set_fpcr |= inst.GetOpcode() == IR::Opcode::A64SetFPCR;
            }
            if (set_fpcr) {
                // MSR FPCR: native code runs with the host MXCSR the trampoline loaded for the old
                // value, and a compiled successor would keep it. Leave so the next entry reloads it.
                rec.kind = static_cast<u32>(BlockKind::Exit);
            } else if (push_rsb) {
                rec.kind = static_cast<u32>(BlockKind::CallIndirect);
                if (copy) rec.end_pc = resume;  // the call of guess_target
                rec.succ[0] = rec.end_pc;
                if (linked && !blocks.count(rec.end_pc) && linked->LookupFunction(rec.end_pc))
                    continuations.insert(rec.end_pc);
                work.push_back(rec.end_pc);
            } else if (set_pc && resume) {
                rec.kind = static_cast<u32>(BlockKind::CallIndirect);
                rec.succ[0] = rec.end_pc = resume;
                work.push_back(rec.succ[0]);
            } else if (set_pc) {
                rec.kind = static_cast<u32>(BlockKind::IndirectJump);
                if (local_branch && !copy && rec.end_pc >= 4) {
                    const std::optional<uint32_t> word = read(rec.end_pc - 4);
                    if (word && (*word & 0xfffffc1fu) == 0xd61f0000u) {
                        if (std::optional<NxCpu::Aot::LocalBranch> edge = NxCpu::Aot::ResolveLocalBranch(*block, local)) {
                            rec.kind = static_cast<u32>(BlockKind::Jump);
                            rec.succ[0] = edge->yes;
                            work.push_back(edge->yes);
                            if (edge->yes != edge->no) {
                                rec.kind = static_cast<u32>(BlockKind::Cond);
                                rec.cond = edge->cond;
                                rec.succ[1] = edge->no;
                                work.push_back(edge->no);
                            }
                        } else if (std::map<u64, uint32_t>::iterator bit = switch_bounds.find(name); bit != switch_bounds.end()) {
                            std::vector<u64> targets = NxCpu::Aot::ResolveLocalJumpTable(*block, bit->second, read_table_bytes, local);
                            if (!targets.empty()) {
                                for (u64 tgt : targets) work.push_back(tgt);
                                fn.indirect_targets[rec.end_pc] = std::move(targets);
                            }
                        }
                    }
                }
            } else {
                rec.kind = static_cast<u32>(BlockKind::Exit);
            }
        } else {
            rec.kind = static_cast<u32>(BlockKind::Exit);  // CheckHalt (after SVC), Interpret
            if (boost::get<IR::Term::Interpret>(&term)) {
                fn.error = "interpreter fallback";
            } else if (boost::get<IR::Term::CheckHalt>(&term) && !copy && local(rec.end_pc)) {
                // Stitch the code after an SVC into the function. Pure read-only SVCs
                // (GetCurrentProcessorNumber 0x10, GetSystemTick 0x1E) are served without leaving
                // the trampoline. The others still exit, and the code after them gets a resume
                // entry: the core comes back there once the kernel is done.
                bool svc_ok = false;
                for (const IR::Inst& inst : *block) {
                    const IR::Opcode op = inst.GetOpcode();
                    if (op == IR::Opcode::A64CallSupervisor && inst.GetArg(0).IsImmediate()) {
                        svc_ok = true;
                    } else if (op == IR::Opcode::A64ExceptionRaised) {
                        svc_ok = false;
                        break;
                    }
                }
                if (svc_ok) {
                    rec.kind = static_cast<u32>(BlockKind::Jump);
                    rec.succ[0] = rec.end_pc;
                    work.push_back(rec.end_pc);
                }
            }
        }
        if (!fn.error.empty()) return fn;
        if (rec.kind == static_cast<u32>(BlockKind::CallIndirect) ||
            (rec.kind == static_cast<u32>(BlockKind::IndirectJump) && !fn.indirect_targets.contains(rec.end_pc))) {
            guess_target(*block, rec, copy, push_rsb ? rec.end_pc : resume);
        }
    }

    // Number the instructions, then serialize
    u32 n = 0;
    for (auto& [pc, pending] : blocks) {
        for (IR::Inst& inst : *pending.block) {
            // MakeArg resolves identities recursively. They need no storage or live interval.
            if (inst.GetOpcode() != IR::Opcode::Identity) inst.SetName(++n);
        }
    }
    fn.insts.reserve(n);
    fn.blocks.reserve(blocks.size());
    for (auto& [pc, pending] : blocks) {
        auto& [block, rec] = pending;
        rec.first_inst = static_cast<u32>(fn.insts.size());
        // The SSA pass groups stores after block merging and address forwarding.
        for (IR::Inst& inst : *block) {
            if (inst.GetOpcode() == IR::Opcode::Identity) continue;
            InstRec r{};
            r.opcode = static_cast<u16>(inst.GetOpcode());
            r.nargs = static_cast<u8>(inst.NumArgs());
            r.type = static_cast<u16>(inst.GetType());
            r.uses = static_cast<u32>(inst.UseCount());
            for (size_t i = 0; i < inst.NumArgs() && i < 4; ++i) {
                r.args[i] = MakeArg(inst.GetArg(i));
            }
            if (inst.NumArgs() > 4) {
                fn.error = "instruction with more than 4 arguments";
            }
            const IR::Opcode op = inst.GetOpcode();
            if ((op == IR::Opcode::A64SetPC) && (rec.kind == static_cast<u32>(BlockKind::Return) || rec.kind == static_cast<u32>(BlockKind::CallIndirect)
                                                 || rec.kind == static_cast<u32>(BlockKind::IndirectJump))) {
                // ArgGpr materializes constant targets. A zero return is
                // reserved for abnormal exits by the native calling convention.
                if (r.args[0].kind == 2 && !r.args[0].imm) {
                    // A branch to a constant 0 (a deliberate null call): the block runs here, then
                    // the core goes on at address 0 outside native code, as the console would.
                    rec.kind = static_cast<u32>(BlockKind::Exit);
                    rec.exit_to_zero = true;
                }
                rec.term_value = inst.GetName() - 1;  // backends read the target from arg 0
            }
            if (op == IR::Opcode::A64SetCheckBit) {
                rec.term_value = inst.GetName() - 1;
            }
            // The call of guess_target writes what X30 already holds; PGO multi-level copies guard RET on X30.
            if (op == IR::Opcode::A64SetX && CopyOf(pc) && r.args[0].imm == 30 && !copies[CopyOf(pc)].cold &&
                !copies[CopyOf(pc)].writes_x30) {
                fn.error = "copied function writes X30";
            }
            fn.insts.push_back(r);
        }
        rec.num_insts = static_cast<u32>(fn.insts.size()) - rec.first_inst;
        fn.guest_insts += rec.guest_insts;
        fn.blocks.push_back(rec);
    }
    // Entry block first
    std::stable_partition(fn.blocks.begin(), fn.blocks.end(), [&](const BlockRec& b) { return b.pc == entry; });
    fn.front_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return fn;
}

std::string OpcodeName(u16 op) {
    return IR::GetNameOf(static_cast<IR::Opcode>(op));
}

std::map<std::string, u32> OpcodeHistogram(const FunctionIR& fn) {
    std::map<std::string, u32> h;
    for (const InstRec& r : fn.insts) {
        h[OpcodeName(r.opcode)]++;
    }
    return h;
}

}  // namespace NxCpu::Aot::Internal
