// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Internal stitched-function IR types shared between aot_func_ir, aot_ssa_opt, and aot_x64_backend.
#pragma once

#include "aot_fault_site.h"
#include "aot_compiler.h"

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace NxCpu::Aot::Internal {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using s32 = int32_t;
using s64 = int64_t;

struct ArgRec {
    u8 kind = 0;  // 0 empty, 1 inst ref, 2 immediate
    u16 type = 0;
    u32 ref = 0;
    u64 imm = 0;
};

constexpr u8 InstWriteTrackSkip = 1 << 0;
constexpr u8 InstWriteTrackGroup = 1 << 1;
constexpr u8 InstMonitorHidden = 1 << 2;  // exclusive load: the guest state does not get the reservation
// The last write of a guest register in its block: nothing reads it past successor 0 or 1. The second form is
// for an edge that closes a loop, whose poll then has to write it (shifted by the successor).
constexpr u8 InstUnreadPast = 1 << 3;
constexpr u8 InstUnreadPastPoll = 1 << 5;

struct InstRec {
    u16 opcode = 0;
    u16 type = 0;
    u8 nargs = 0;
    u8 flags = 0;
    u32 uses = 0;
    ArgRec args[4]{};
    s32 wt_first = 0;
    s32 wt_last = 0;
};

enum class BlockKind : u32 {
    Jump = 0,
    Cond = 1,
    CheckBit = 2,
    Call = 3,
    CallIndirect = 4,
    TailCall = 5,
    Return = 6,
    IndirectJump = 7,
    Exit = 8,
};

// The reservation of an exclusive load that the guest state may not have: the registers that hold it
struct HiddenMonitor {
    u8 address = 0, value = 0;
    u8 bytes = 0;  // 0: none
};

// A block is named by its guest address. In a function copied into its caller, the number of the copy is
// above the address.
constexpr int kCopyShift = 48;
constexpr u32 kMaxCopy = 64, kMaxCopied = 160, kMaxCopies = 96;  // instructions, all of them, functions
constexpr u64 CopyName(u64 pc, u64 copy) { return pc | copy << kCopyShift; }
constexpr u64 GuestPc(u64 name) { return name & ((u64{1} << kCopyShift) - 1); }
constexpr u64 CopyOf(u64 name) { return name >> kCopyShift; }

struct BlockRec {
    u64 pc = 0;  // names, like end_pc and succ
    u64 end_pc = 0;
    u32 first_inst = 0;
    u32 num_insts = 0;
    u32 guest_insts = 0;
    u32 kind = 0;
    u32 cond = 14;
    u64 succ[2]{0, 0};
    u64 call_target = 0;
    u32 call_slot = 0;
    u32 term_value = ~0u;
    bool independent_inputs = false;
    bool cold = false;          // hardly ever runs
    bool exit_to_zero = false;  // Exit block whose branch goes to address 0 (null pointer call)
    HiddenMonitor monitor;      // on entry
};

enum class ByteLoop : u8 { None, Scan, Find, CompareString, Compare, Fill, Copy, Reverse, Fill64, Zero64, Copy64 };

struct FunctionIR {
    ByteLoop byte_loop = ByteLoop::None;
    u64 entry = 0;
    u32 guest_insts = 0;
    bool needs_default_fpcr = true;
    bool hot_pgo = false;
    bool fpcr_zero_only = false;
    bool publish_exclusives = false;  // the value of an exclusive store depends on more than the word it replaces
    double front_ms = 0.0;
    std::vector<BlockRec> blocks;
    std::vector<InstRec> insts;
    std::string error;
    std::map<u64, std::vector<u64>> indirect_targets;  // keyed by BlockRec::end_pc (guarded local jump tables)
};

struct SlotTable {
    std::map<u64, u32> index;
    std::vector<u64> pcs;
    u32 Get(u64 pc);
};

struct RelocRec {
    u32 code_offset = 0;
    u32 slot_index = 0;
    s32 addend = 0;
};


struct CompiledBlob {
    std::vector<u8> code;
    std::vector<RelocRec> relocs;
    std::vector<Fault::Site> traps;
    u32 entry_offset = 0;
    u32 fast_entry_offset = 0;
    u32 trap_sites = 0;
    u32 call_sites = 0;
    bool hle_memcpy = false;
    u8 hle_kind = 0;
    std::vector<AotResumeSite> resumes;
    AotCalleeSummary summary;
    std::vector<std::pair<uint64_t, AotCalleeSummary>> summary_deps;
    std::vector<uint64_t> missing_summary_callees;
};

FunctionIR BuildFunction(u64 entry, u32 fpcr, const CodeReader & read, SlotTable & slots, const StartPredicate & is_start,
                         bool integer_regions = false, const CodeReader & peek_leaf = {}, u32 region_budget = 0,
                         const AotDispatchTable * linked = nullptr, bool precise_exits = false, bool join_suffixes = false, bool group_leaves = false, bool group_imports = false,
                         bool inline_registers = true, bool local_branch = false,
                         const CodeBlockReader& read_table = {}, const StartPredicate& is_target = {},
                         const CallProfile* profile = nullptr, bool learn_targets = false, bool hot_pgo = false,
                         const GuestCpuFeatures& guest = {});
// The slot of an indirect call or jump, next to those of the functions, which are aligned
constexpr u64 TargetCellName(u64 site) { return site | 1; }
// Registers no AAPCS64 caller or callee reads at a return and at a call (aapcs_abi only)
inline constexpr u32 kReturnDeadGprs = 0x0007FEF0u;  // X4..X7, X9..X18
inline constexpr u32 kReturnDeadQs = 0xFFFF00F0u;    // Q4..Q7, Q16..Q31
inline constexpr u32 kCallDeadGprs = 0x0003FE00u;    // X9..X17
inline constexpr u32 kCallDeadQs = 0xFFFF0000u;      // Q16..Q31
FunctionIR OptimizeFunctionIR(FunctionIR fn, bool aapcs_abi = false, bool preempt = false);
// Accesses that keep meeting pages the GPU holds: they test for one instead of faulting
struct AccessChecks {
    u64 module_base = 0;
    std::span<const u32> ids;  // Fault::SiteId
    bool all = false;          // tests
};
using CalleeSummaryLookup = std::function<AotCalleeSummary(uint64_t)>;
std::string CompileFunctionX64(FunctionIR src, const AotCompilerOptions& opts, CompiledBlob& out,
                               bool host_entry = false, const CodeBlockReader& read_ro = {},
                               const AccessChecks* checks = nullptr,
                               const CalleeSummaryLookup* summaries = nullptr);
using CheckedAccessFn = void (*)(Fault::PortableContext*);
bool EmitCheckedAccessThunk(std::vector<u8>& out_code, CheckedAccessFn redo);
bool EmitHostEntryTrampoline(std::vector<u8>& out_code, bool run_until_exit, bool pin_x8, bool float_traps);
bool EmitMissingTargetStub(u64 target_pc, std::vector<u8>& out_code);

}  // namespace NxCpu::Aot::Internal
