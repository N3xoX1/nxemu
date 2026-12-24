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

A64::TranslationOptions TranslationOptionsFor(const GuestCpuFeatures & guest)
{
    A64::TranslationOptions options{};
    options.define_unpredictable_behaviour = true;
    options.wall_clock_cntpct = true;
    options.side_exits = false;
    options.arch_features = guest.arch_features;
    options.virtual_address_bits = guest.virtual_address_bits;
    return options;
}

}  // namespace

FunctionIR BuildFunction(u64 entry, u32 fpcr, const CodeReader & read, SlotTable & slots, const StartPredicate & is_start,
                         bool integer_regions, const CodeReader & peek_leaf, u32 region_budget,
                         const AotDispatchTable * linked, bool precise_exits, bool join_suffixes, bool group_leaves,
                         bool group_imports, bool inline_registers, bool local_branch,
                         const CodeBlockReader & read_table, const GuestCpuFeatures & guest)
{
    const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    FunctionIR fn;
    fn.entry = entry;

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

    // Speculate only on bounded same-module leaves ending
    // in RET X30. Preserve the BL write of X30, including reads by the leaf.
    // Re-read accepted words through the normal range hasher for invalidation.
    unsigned attempts = 32;
    unsigned group_budget = 128; // bound expansion per region, including returns
    const auto inline_leaf = [&](IR::Block& block, BlockRec& rec) {
        if (!peek_leaf || !attempts) return false;
        const IR::Terminal terminal = block.GetTerminal();
        const IR::Term::LinkBlock* link = boost::get<IR::Term::LinkBlock>(&terminal);
        if (!link || std::none_of(block.begin(), block.end(), [](const IR::Inst& i) {
                return i.GetOpcode() == IR::Opcode::PushRSB;
            })) return false;
        --attempts;
        const A64::LocationDescriptor callee{link->next};
        const u64 target = callee.PC();
        // Fold the standard A64 PLT sequence into BL while retaining the
        // dynamic GOT load, both scratch register writes, LR and PushRSB.
        // Never specialize on a resolved address. Verify all four words
        // through the normal range hasher before changing the caller IR.
        if (group_imports && group_budget >= 4) {
            const std::optional<uint32_t> first = peek_leaf(target);
            if (first && (*first & 0x9f00001fu) == 0x90000010u) {
                const std::optional<uint32_t> load = peek_leaf(target + 4);
                const std::optional<uint32_t> add = peek_leaf(target + 8);
                const std::optional<uint32_t> jump = peek_leaf(target + 12);
                if (load && (*load & 0xffc003ffu) == 0xf9400211u &&
                    add && (*add & 0xffc003ffu) == 0x91000210u &&
                    jump && *jump == 0xd61f0220u) {
                    const std::array<u32, 4> stub{*first, *load, *add, *jump};
                    for (size_t j = 0; j < stub.size(); ++j)
                        if (read(target + 4 * j) != stub[j]) return false;
                    const IR::LocationDescriptor continuation = block.EndLocation();
                    block.ReplaceTerminal(IR::Term::Invalid{});
                    for (size_t j = 0; j < stub.size(); ++j) {
                        if (A64::TranslateSingleInstruction(
                                block, callee.AdvancePC(static_cast<int>(4 * j)), stub[j], options) != (j < 3))
                        {
                            fn.error = "unexpected control flow in import";
                            return false;
                        }
                    }
                    block.SetEndLocation(continuation);
                    group_budget -= 4;
                    rec.import_call = true;
                    return false; // keep PushRSB for ordinary BLR classification
                }
            }
        }
        if (!inline_registers && !group_leaves) return false;
        std::array<u32, 17> words;
        const size_t limit = group_leaves ? std::min<size_t>(words.size(), group_budget) : 9;
        for (size_t i = 0; i < limit; ++i) {
            const std::optional<uint32_t> word = peek_leaf(target + 4 * i);
            if (!word) return false;
            const u32 w = words[i] = *word;
            if (w == 0xD65F03C0u) {
                for (size_t j = 0; j <= i; ++j)
                    if (read(target + 4 * j) != words[j]) return false;
                const IR::LocationDescriptor continuation = block.EndLocation();
                for (size_t j = 0; j < i; ++j) {
                    if (!A64::TranslateSingleInstruction(
                            block, callee.AdvancePC(static_cast<int>(4 * j)), words[j], options))
                    {
                        fn.error = "unexpected control flow in inline leaf";
                        return false;
                    }
                }
                block.SetEndLocation(continuation);
                block.ReplaceTerminal(IR::Term::LinkBlock{continuation});
                ++block.CycleCount(); // RET
                if (group_leaves) group_budget -= static_cast<unsigned>(i + 1);
                return true;
            }
            if ((w & 31) == 30) return false;
            const bool add_imm = (w & 0x1F800000u) == 0x11000000u;
            const bool valid_shift = (w >> 31) || !(w & (1u << 15));
            const bool logical = (w & 0x1F000000u) == 0x0A000000u && valid_shift;
            const bool add_reg = (w & 0x1F200000u) == 0x0B000000u && ((w >> 22) & 3) != 3 && valid_shift;
            const bool move_wide = (w & 0x1F800000u) == 0x12800000u && ((w >> 29) & 3) != 1 &&
                                   ((w >> 31) || !(w & (1u << 22)));
            // SBFM/BFM/UBFM, including immediate shifts and extensions.
            // N must match sf and W forms have 5-bit immr/imms fields.
            const bool bitfield = (w & 0x1F800000u) == 0x13000000u && ((w >> 29) & 3) != 3 &&
                                  (w >> 31) == ((w >> 22) & 1) && ((w >> 31) || !(w & 0x208000u));
            const bool madd = (w & 0x7FE00000u) == 0x1B000000u; // MADD/MSUB, including MUL
            if (add_imm || logical || add_reg || move_wide || bitfield || madd) continue;
            if (!group_leaves) return false;
            // Keep the original memory operations in the caller's IR. Their
            // fastmem fault records and dirty tracking are emitted normally.
            // Integer unsigned offsets only, no writeback, exclusive or SIMD.
            const bool scalar = (w & 0x3f800000u) == 0x39000000u;
            const u32 rt2 = (w >> 10) & 31;
            const bool pair = (w & 0x7f800000u) == 0x29000000u && rt2 != 30 &&
                              (!(w & (1u << 22)) || rt2 != (w & 31));
            const bool select = (w & 0x3fe00800u) == 0x1a800000u;
            if (!scalar && !pair && !select) return false;
        }
        return false;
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
    const auto local = [&](u64 pc) { return pc == entry || !is_start(pc); };
    while (!work.empty()) {
        const u64 pc = work.front();
        work.pop_front();
        auto [it, inserted] = blocks.try_emplace(pc);
        if (!inserted) continue;
        auto& [block, rec] = it->second;
        const A64::LocationDescriptor loc{pc, FP::FPCR{fpcr}, false};
        block = std::make_unique<IR::Block>(loc);
        rec.pc = pc;
        // A conditional side exit or call continuation can also land at a function
        // boundary. A zero-length tail block lets the normal linker handle that edge.
        // Stop expanding the graph only at a new block. Backedges to
        // existing blocks stay local even when the budget is exhausted.
        if (!local(pc) || (linked && continuations.count(pc)) || (region_budget && translated >= region_budget)) {
            rec.end_pc = pc;
            rec.kind = static_cast<u32>(BlockKind::TailCall);
            rec.call_target = pc;
            rec.call_slot = slots.Get(pc);
            continue;
        }
        sensitive = false;
        // The taken successor is often translated before the fallthrough,
        // which may end in the same sequence. Join at an existing local
        // header, preserving a normal CFG edge with no ABI transition.
        const std::map<u64, Pending>::iterator next_block = std::next(it);
        if (join_suffixes && next_block != blocks.end() && next_block->second.rec.guest_insts) {
            A64::TranslateUntil(*block, loc, get_code, options, next_block->first);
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
        const bool inlined = inline_leaf(*block, rec);
        if (!fn.error.empty()) return fn;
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

        rec.end_pc = A64::LocationDescriptor{block->EndLocation()}.PC();
        rec.guest_insts = static_cast<u32>(block->CycleCount());
        translated += rec.guest_insts;
        rec.term_value = ~0u;
        rec.call_slot = ~0u;
        bool push_rsb = false;
        for (const IR::Inst& inst : *block) {
            push_rsb |= !inlined && inst.GetOpcode() == IR::Opcode::PushRSB;
            if (inst.ExitsOnDataAbort())
            {
                fn.error = "instruction that exits on a data abort";
            }
        }
        if (!fn.error.empty()) return fn;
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
                rec.call_slot = slots.Get(next);
                if (linked && !blocks.count(rec.end_pc) && linked->LookupFunction(rec.end_pc))
                    continuations.insert(rec.end_pc);
                work.push_back(rec.end_pc);
            } else if (local(next)) {
                rec.kind = static_cast<u32>(BlockKind::Jump);
                rec.succ[0] = next;
                work.push_back(next);
            } else {
                rec.kind = static_cast<u32>(BlockKind::TailCall);
                rec.call_target = next;
                rec.call_slot = slots.Get(next);
            }
        } else if (const IR::Term::If* t = boost::get<IR::Term::If>(&term)) {
            bool a = false, b = false;
            rec.succ[0] = link_pc(t->then_, a);
            rec.succ[1] = link_pc(t->else_, b);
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
            rec.succ[0] = link_pc(cb->then_, a);
            rec.succ[1] = link_pc(cb->else_, b);
            rec.kind = static_cast<u32>(BlockKind::CheckBit);
            if (!a || !b) {
                fn.error = "unsupported test branch terminal";
                return fn;
            }
            work.push_back(rec.succ[0]);
            work.push_back(rec.succ[1]);
        } else if (boost::get<IR::Term::PopRSBHint>(&term)) {
            rec.kind = static_cast<u32>(BlockKind::Return);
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
                rec.succ[0] = rec.end_pc;
                if (linked && !blocks.count(rec.end_pc) && linked->LookupFunction(rec.end_pc))
                    continuations.insert(rec.end_pc);
                work.push_back(rec.end_pc);
            } else if (set_pc) {
                rec.kind = static_cast<u32>(BlockKind::IndirectJump);
                if (local_branch && rec.end_pc >= 4) {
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
                        } else if (std::map<u64, uint32_t>::iterator bit = switch_bounds.find(pc); bit != switch_bounds.end()) {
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
            } else if (boost::get<IR::Term::CheckHalt>(&term) && local(rec.end_pc)) {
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

bool SummarizeBlock(u64 pc, const CodeReader & read, NxCpu::Aot::AbiScan::Block & out,
                    const GuestCpuFeatures & guest)
{
    using NxCpu::Aot::AbiScan::Kind;
    const auto get_code = [&](u64 vaddr) { return read(vaddr); };
    const A64::TranslationOptions options = TranslationOptionsFor(guest);
    if (!read(pc)) {
        return false;
    }
    const A64::LocationDescriptor loc{pc, FP::FPCR{0}, false};
    IR::Block block(loc);
    A64::Translate(block, loc, get_code, options);

    out = NxCpu::Aot::AbiScan::Block{};
    NxCpu::Aot::AbiScan::Regs& use = out.use;
    NxCpu::Aot::AbiScan::Regs& def = out.def;
    const auto read_nzcv = [&] {
        if (!def.nzcv) use.nzcv = true;
    };
    bool push_rsb = false, set_pc = false, trap = false, svc = false;
    for (const IR::Inst& inst : block) {
        const IR::Opcode op = inst.GetOpcode();
        for (size_t a = 0; a < inst.NumArgs(); ++a) {
            if (inst.GetArg(a).GetType() == IR::Type::Cond) read_nzcv();
        }
        switch (op) {
        case IR::Opcode::A64GetW: case IR::Opcode::A64GetX: {
            const u32 r = static_cast<u32>(inst.GetArg(0).GetA64RegRef());
            if (r < 31 && !((def.x >> r) & 1)) use.x |= 1u << r;
            break;
        }
        case IR::Opcode::A64SetW: case IR::Opcode::A64SetX: {
            const u32 r = static_cast<u32>(inst.GetArg(0).GetA64RegRef());
            if (r < 31) def.x |= 1u << r;
            break;
        }
        case IR::Opcode::A64GetS: case IR::Opcode::A64GetD: case IR::Opcode::A64GetQ: {
            const u32 v = static_cast<u32>(inst.GetArg(0).GetA64VecRef());
            if (!((def.q >> v) & 1)) use.q |= 1u << v;
            break;
        }
        case IR::Opcode::A64SetS: case IR::Opcode::A64SetD: case IR::Opcode::A64SetQ:
            def.q |= 1u << static_cast<u32>(inst.GetArg(0).GetA64VecRef());
            break;
        case IR::Opcode::A64GetCFlag: case IR::Opcode::A64GetNZCVRaw:
            read_nzcv();
            break;
        case IR::Opcode::A64SetNZCV: case IR::Opcode::A64SetNZCVRaw:
            def.nzcv = true;
            break;
        case IR::Opcode::PushRSB:
            push_rsb = true;
            break;
        case IR::Opcode::A64SetPC:
            set_pc = true;
            break;
        case IR::Opcode::A64CallSupervisor:  // the kernel reads X0-X7 and the code goes on
            svc = true;
            for (u32 r = 0; r < 8; ++r) {
                if (!((def.x >> r) & 1)) use.x |= 1u << r;
            }
            break;
        case IR::Opcode::A64ExceptionRaised: {
            // WFI, WFE, SEV, SEVL, YIELD go on; BRK, undefined or unpredictable code stop the program
            const u64 exc = inst.GetArg(1).IsImmediate() ? inst.GetArg(1).GetU64() : 0;
            (exc >= static_cast<u64>(A64::Exception::WaitForInterrupt) && exc <= static_cast<u64>(A64::Exception::Yield) ? svc : trap) = true;
            break;
        }
        default:
            break;
        }
    }
    const IR::Terminal& term = block.GetTerminal();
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
    const u64 end_pc = A64::LocationDescriptor{block.EndLocation()}.PC();
    out.kind = Kind::Unknown;
    bool ok = false;
    if (const u64 next = link_pc(term, ok); ok) {
        if (push_rsb) {
            out.kind = Kind::Call;
            out.call_target = next;
            out.succ[0] = end_pc;
        } else {
            out.kind = Kind::Jump;
            out.succ[0] = next;
        }
    } else if (const IR::Term::If* t = boost::get<IR::Term::If>(&term)) {
        bool a = false, b = false;
        out.succ[0] = link_pc(t->then_, a);
        out.succ[1] = link_pc(t->else_, b);
        if (a && b) {
            out.kind = Kind::Cond;
            out.switch_bound[0] = NxCpu::Aot::ExtractSwitchBound(block, static_cast<u32>(t->if_), true);
            out.switch_bound[1] = NxCpu::Aot::ExtractSwitchBound(block, static_cast<u32>(t->if_), false);
        }
        if (t->if_ != IR::Cond::AL && t->if_ != IR::Cond::NV) read_nzcv();
    } else if (const IR::Term::CheckBit* cb = boost::get<IR::Term::CheckBit>(&term)) {
        bool a = false, b = false;
        out.succ[0] = link_pc(cb->then_, a);
        out.succ[1] = link_pc(cb->else_, b);
        if (a && b) out.kind = Kind::Cond;
    } else if (boost::get<IR::Term::PopRSBHint>(&term)) {
        out.kind = Kind::Return;
    } else if (boost::get<IR::Term::FastDispatchHint>(&term) || boost::get<IR::Term::ReturnToDispatch>(&term)) {
        if (push_rsb) {
            out.kind = Kind::CallIndirect;
            out.succ[0] = end_pc;
        } else if (set_pc) {
            for (const IR::Inst& inst : block) {  // BR X16 / X17: veneer or import stub
                if (inst.GetOpcode() != IR::Opcode::A64SetPC || inst.GetArg(0).IsImmediate()) continue;
                const IR::Inst* target = inst.GetArg(0).GetInstRecursive();
                if (target->GetOpcode() == IR::Opcode::A64GetX) {
                    const u32 r = static_cast<u32>(target->GetArg(0).GetA64RegRef());
                    if (r == 16 || r == 17) out.kind = Kind::IndirectTail;
                }
            }
        }
    }
    if (svc && !trap && !set_pc && out.kind == Kind::Unknown) {
        out.kind = Kind::Jump;  // SVC or hint ends the block: continue after it
        out.succ[0] = end_pc;
    }
    if (out.kind == Kind::Unknown) {
        out.why = set_pc ? 2 : 4;
    }
    if (trap) {
        out.kind = Kind::Trap;
    }
    return true;
}

std::vector<u64> ResolveSwitchBlock(u64 pc, u32 bound, const CodeReader & read, const CodeBlockReader & read_table,
                                    u64 module_base, u64 module_size,
                                    const GuestCpuFeatures & guest)
{
    if (bound < 2 || bound > 256 || !read(pc)) return {};
    const auto get_code = [&](u64 vaddr) { return read(vaddr); };
    const A64::TranslationOptions options = TranslationOptionsFor(guest);
    const A64::LocationDescriptor loc{pc, FP::FPCR{0}, false};
    IR::Block block(loc);
    A64::Translate(block, loc, get_code, options);
    Optimization::A64GetSetElimination(block, true);
    Optimization::DeadCodeElimination(block);
    Optimization::ConstantPropagation(block);
    Optimization::DeadCodeElimination(block);
    const auto local = [&](u64 addr) {
        return addr >= module_base && (!module_size || addr - module_base < module_size);
    };
    const auto read_bytes = [&](u64 addr, void* dst, size_t sz) -> bool {
        if (read_table) return read_table(addr, dst, sz);
        uint8_t* out = static_cast<uint8_t*>(dst);
        for (size_t off = 0; off < sz; ) {
            const u64 aligned = (addr + off) & ~u64{3};
            const std::optional<uint32_t> w = read(aligned);
            if (!w) return false;
            const size_t shift = static_cast<size_t>((addr + off) & 3u);
            const size_t take = std::min<size_t>(4u - shift, sz - off);
            std::memcpy(out + off, reinterpret_cast<const uint8_t*>(&*w) + shift, take);
            off += take;
        }
        return true;
    };
    return NxCpu::Aot::ResolveLocalJumpTable(block, bound, read_bytes, local);
}

}  // namespace NxCpu::Aot::Internal
