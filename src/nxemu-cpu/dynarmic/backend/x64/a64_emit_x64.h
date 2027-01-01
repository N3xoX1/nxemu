/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <atomic>
#include <map>
#include <set>
#include <optional>
#include <tuple>

#include "dynarmic/backend/block_range_information.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/fastmem_patch_table.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::Backend::X64 {

class RegAlloc;
struct A64BlockLog;

struct A64EmitContext final : public EmitContext {
    A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block);

    A64::LocationDescriptor Location() const;
    bool IsSingleStep() const;
    FP::FPCR FPCR(bool fpcr_controlled = true) const override;

    bool HasOptimization(OptimizationFlag flag) const override {
        return conf.HasOptimization(flag);
    }

    const A64::UserConfig& conf;
};

class A64EmitX64 final : public EmitX64 {
public:
    A64EmitX64(BlockOfCode& code, A64::UserConfig conf, A64::Jit* jit_interface);
    ~A64EmitX64() override;

    /**
     * Emit host machine code for a basic block with intermediate representation `block`.
     * @note block is modified.
     * If `log` is given, the host address of each part of the block is stored there.
     */
    BlockDescriptor Emit(IR::Block& block, A64BlockLog* log = nullptr);

    void ClearCache() override;

    void InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges);

    struct FastDispatchEntry {
        u64 location_descriptor = 0xFFFF'FFFF'FFFF'FFFFull;
        const void* code_ptr = nullptr;
    };
    static_assert(sizeof(FastDispatchEntry) == 0x10);
    static constexpr u64 fast_dispatch_table_mask = 0xFFFFF0;
    static constexpr size_t fast_dispatch_table_size = 0x100000;
    using FastDispatchTable = std::array<FastDispatchEntry, fast_dispatch_table_size>;

    /// Each core has its own table. Invalidation clears the entries of every added table.
    void AddFastDispatchTable(FastDispatchTable* table);
    void RemoveFastDispatchTable(FastDispatchTable* table);

    const void* LookupFastDispatch(FastDispatchTable* table, u64 location) const {
        if (!fast_dispatch_table_lookup) {
            return nullptr;
        }
        FastDispatchEntry& entry = fast_dispatch_table_lookup(location, table->data());
        // Read without cache_mutex while Unpatch on another core may clear the location
        const u64 entry_location = std::atomic_ref<u64>{entry.location_descriptor}.load(std::memory_order_relaxed);
        return entry_location == location ? entry.code_ptr : nullptr;
    }
    /// Called by the table's core with cache_mutex held.
    void InsertFastDispatch(FastDispatchTable* table, u64 location, const void* code_ptr) const {
        if (!fast_dispatch_table_lookup) {
            return;
        }
        FastDispatchEntry& entry = fast_dispatch_table_lookup(location, table->data());
        entry.code_ptr = code_ptr;
        entry.location_descriptor = location;
    }

    /// Callbacks of a core that still exists, used to resolve the core callbacks when compiling.
    /// Called with cache_mutex held.
    void SetDevirtualizeCallbacks(A64::UserCallbacks* callbacks) { devirtualize_callbacks = callbacks; }
    A64::UserCallbacks* DevirtualizeCallbacks() const { return devirtualize_callbacks; }

protected:
    /// A user callback whose object comes from the running core's JIT state.
    template<auto mfp>
    ArgCallback CoreCallback() const {
        return DevirtualizeFromState<mfp>(devirtualize_callbacks, offsetof(A64JitState, core_callbacks));
    }

    const A64::UserConfig conf;
    A64::UserCallbacks* devirtualize_callbacks;
    A64::Jit* jit_interface;
    BlockRangeInformation<u64> block_ranges;
    /// Set while the block's If exit is emitted when the host flags hold the stored NZCV: as the
    /// guest's, or as the FCMP's ucomis left them
    enum class TerminalFlags { Guest, FCompare };
    std::optional<TerminalFlags> terminal_flags;
    /// The block's CheckBit exit tests ZF (set by a fused IsZero) instead of the stack byte
    bool terminal_check_bit_in_zf = false;

    std::vector<FastDispatchTable*> fast_dispatch_tables;
    void ClearFastDispatchTable();

    void PlanNZCVAtExits(A64EmitContext& ctx) const;
    void PlanRegistersAtExits(A64EmitContext& ctx) const;
    void PlanFoldedAddresses(A64EmitContext& ctx) const;
    void EmitStoreNZCVFromHostFlags();

    void (*memory_read_128)();
    void (*memory_write_128)();
    void (*memory_exclusive_write_128)();
    void GenMemory128Accessors();

    std::map<std::tuple<bool, size_t, int, int>, void (*)()> read_fallbacks;
    // 32/64-bit reads into an XMM register (vector loads), by (ordered, bitsize, vaddr, xmm)
    std::map<std::tuple<bool, size_t, int, int>, void (*)()> read_fallbacks_xmm;
    static constexpr bool has_xmm_read_fallbacks = true;
    std::map<std::tuple<bool, size_t, int, int>, void (*)()> write_fallbacks;
    std::map<std::tuple<bool, size_t, int, int>, void (*)()> exclusive_write_fallbacks;
    void GenFastmemFallbacks();
    void GenWriteMarkThunks();

    const void* terminal_handler_pop_rsb_hint;
    const void* terminal_handler_fast_dispatch_hint = nullptr;
    const void* terminal_handler_rsb_miss = nullptr;
    const void* terminal_handler_fast_dispatch_miss = nullptr;
    FastDispatchEntry& (*fast_dispatch_table_lookup)(u64, FastDispatchEntry*) = nullptr;
    std::optional<Xbyak::Reg64> terminal_pc;
    /// The block being emitted contains an MSR FPCR
    bool block_sets_fpcr = false;
    bool ExitFpcrIsZero(IR::LocationDescriptor entry) const;
    void EmitCalculateLocationDescriptor(bool zero_fpcr = false);
    void EmitFastDispatchIndex(Xbyak::Reg64 index, Xbyak::Reg64 descriptor);
    void EmitReturnIfInterrupted();
    template<typename MissTarget>
    void EmitPopRSBLookup(const MissTarget& miss);
    template<typename MissTarget>
    void EmitFastDispatchLookup(const MissTarget& miss);
    void GenTerminalHandlers();

    // Microinstruction emitters
    void EmitPushRSB(EmitContext& ctx, IR::Inst* inst);
#define OPCODE(...)
#define A32OPC(...)
#define A64OPC(name, type, ...) void EmitA64##name(A64EmitContext& ctx, IR::Inst* inst);
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC

    // Helpers
    std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const override;

    // Fastmem information
    using DoNotFastmemMarker = std::tuple<IR::LocationDescriptor, unsigned>;
    struct FastmemPatchInfo {
        u64 resume_rip;
        u64 callback;
        DoNotFastmemMarker marker;
        bool recompile;
    };
    FastmemPatchTable<FastmemPatchInfo, DoNotFastmemMarker> fastmem_patch_info;
    std::set<DoNotFastmemMarker> do_not_fastmem;
    std::optional<DoNotFastmemMarker> ShouldFastmem(A64EmitContext& ctx, IR::Inst* inst) const;
    void PlanWriteTracking(A64EmitContext& ctx) const;
    FakeCall FastmemCallback(u64 rip);

    // Memory access helpers
    void EmitCheckMemoryAbort(A64EmitContext& ctx, IR::Inst* inst, Xbyak::Label* end = nullptr);
    void EmitExitOnDataAbort(u64 pc, Xbyak::Label * end = nullptr);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryRead(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryWrite(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemoryInline(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemoryInline(A64EmitContext& ctx, IR::Inst* inst);
    template <std::size_t bitsize>
    void EmitAtomicMemory(A64EmitContext & ctx, IR::Inst * inst);
    template <std::size_t bitsize>
    void EmitCompareAndSwapMemory(A64EmitContext & ctx, IR::Inst * inst);
    struct AtomicFallbackSite
    {
        u64 pc;
        u64 fallback;
        Xbyak::Reg64 vaddr;
        Xbyak::Reg64 value;
        std::optional<Xbyak::Reg64> second_value;
        u8 atomic_op;
        std::vector<const void *> fault_locations;
        SharedLabel abort;
        SharedLabel end;
        DoNotFastmemMarker marker;
    };
    void EmitAtomicFallback(const AtomicFallbackSite & site);

    // Terminal instruction emitters
    void EmitTerminalImpl(IR::Term::Interpret terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::ReturnToDispatch terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::LinkBlock terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::LinkBlockFast terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::PopRSBHint terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::FastDispatchHint terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;

    // Patching
    // A link site is a jg/jz/jmp whose rel32 is 4-byte aligned, so linking and unlinking is one
    // aligned store. Unlinked, it jumps to a stub after the block that stores the target PC and
    // returns to the dispatcher. The imm64 of the RSB mov rcx is 8-byte aligned.
    struct PendingLinkStub {
        CodePtr site;
        u8* rel32;
        u64 target_pc;
        bool unlinked;
    };
    struct LinkSite {
        u8* rel32;
        CodePtr stub;
    };
    std::vector<PendingLinkStub> pending_link_stubs;
    tsl::robin_map<CodePtr, LinkSite> link_sites;
    bool OldLinkPatching() const { return (conf.test_variant & 128) != 0; }
    void EmitLinkSite(u8 condition_opcode, const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr);
    void EmitLinkStubs();

    void Patch(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) override;
    void Unpatch(const IR::LocationDescriptor& target_desc) override;
    void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) override;
};

}  // namespace Dynarmic::Backend::X64
