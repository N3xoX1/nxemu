// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Internal stitched-function IR types shared between aot_func_ir, aot_ssa_opt, and aot_x64_backend.
#pragma once

#include "aot_abi_scan.h"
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

struct BlockRec {
    u64 pc = 0;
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
    bool import_call = false;
    bool exit_to_zero = false;  // Exit block whose branch goes to address 0 (null pointer call)
};

enum class ByteLoop : u8 { None, Scan, Find, CompareString, Compare, Fill, Copy, Reverse, Fill64, Zero64, Copy64 };

struct FunctionIR {
    ByteLoop byte_loop = ByteLoop::None;
    u64 entry = 0;
    u32 guest_insts = 0;
    bool needs_default_fpcr = true;
    double front_ms = 0.0;
    std::vector<BlockRec> blocks;
    std::vector<InstRec> insts;
    std::string error;
    // Verified ABI facts (AbiScan), used with the verified_abi option: registers to keep, beyond
    // the AAPCS sets, at the returns and at each direct call (keyed by the call's return address).
    bool abi_known = false;
    NxCpu::Aot::AbiScan::Regs ret_keep;
    std::map<u64, NxCpu::Aot::AbiScan::Regs> call_keep;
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
};

FunctionIR BuildFunction(u64 entry, u32 fpcr, const CodeReader & read, SlotTable & slots, const StartPredicate & is_start,
                         bool integer_regions = false, const CodeReader & peek_leaf = {}, u32 region_budget = 0,
                         const AotDispatchTable * linked = nullptr, bool precise_exits = false, bool join_suffixes = false, bool group_leaves = false, bool group_imports = false,
                         bool inline_registers = true, bool local_branch = false,
                         const CodeBlockReader & read_table = {},
                         const GuestCpuFeatures & guest = {});
// One block, for AbiScan::Scanner: registers read before written, written, and how it ends
bool SummarizeBlock(u64 pc, const CodeReader & read, NxCpu::Aot::AbiScan::Block & out,
                    const GuestCpuFeatures & guest = {});
std::vector<u64> ResolveSwitchBlock(u64 pc, u32 bound, const CodeReader & read, const CodeBlockReader & read_table,
                                    u64 module_base, u64 module_size,
                                    const GuestCpuFeatures & guest = {});
FunctionIR OptimizeFunctionIR(FunctionIR fn, bool aapcs_abi = false, bool preempt = false);
// Accesses that keep meeting pages the GPU holds: they test for one instead of faulting
struct AccessChecks {
    u64 module_base = 0;
    std::span<const u32> ids;  // Fault::SiteId
    bool all = false;          // tests
};
std::string CompileFunctionX64(FunctionIR src, const AotCompilerOptions& opts, CompiledBlob& out,
                               bool host_entry = false, const CodeBlockReader& read_ro = {},
                               const AccessChecks* checks = nullptr);
using CheckedAccessFn = void (*)(Fault::PortableContext*);
bool EmitCheckedAccessThunk(std::vector<u8>& out_code, CheckedAccessFn redo);
bool EmitHostEntryTrampoline(std::vector<u8>& out_code, bool run_until_exit, bool pin_x8);
bool EmitMissingTargetStub(u64 target_pc, std::vector<u8>& out_code);

}  // namespace NxCpu::Aot::Internal
