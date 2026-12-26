// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <oaknut/code_block.hpp>
#include <oaknut/oaknut.hpp>
#include <span>
#include <unordered_map>
#include <vector>

#include <cstdint>

namespace Core::NCE
{

enum class PatchMode : uint32_t
{
    None,
    PreText,  ///< Patch section is inserted before .text
    PostData, ///< Patch section is inserted after .data
};

using ModuleTextAddress = uint64_t;
using PatchTextAddress = uint64_t;
using EntryTrampolines = std::unordered_map<ModuleTextAddress, PatchTextAddress>;
using RestartPcs = std::vector<std::pair<PatchTextAddress, PatchTextAddress>>;

class Patcher
{
public:
    explicit Patcher(uint32_t max_svc_id);
    ~Patcher();

    bool PatchText(const uint8_t * program_image, uint64_t image_size, uint64_t code_offset, uint64_t code_size, uint64_t atomic_table = 0, bool legacy_36bit = false, bool legacy_36bit_sdk = false, bool read_thunks = false, bool all_read_bases = false, bool float_reads = false, bool store_thunks = false);
    // Call after PatchText for the same module
    void PatchCaves(const uint8_t * program_image, uint64_t code_offset, uint64_t cave_offset, uint64_t cave_size);
    bool RelocateAndCopy(uint64_t load_base, uint64_t code_offset, uint64_t code_size, uint8_t * program_image, uint64_t * image_size, EntryTrampolines * out_trampolines, RestartPcs * out_restart_pcs = nullptr, EntryTrampolines* out_atomics = nullptr, EntryTrampolines* out_reads = nullptr);
    // Relocate one module without assuming that its patch section is part of the image.
    // All branches are checked before either buffer is modified.
    bool RelocateModule(uint64_t text_base, uint64_t patch_base, uint8_t* text,
                        uint64_t code_size, EntryTrampolines& trampolines,
                        RestartPcs& restart_pcs, EntryTrampolines* atomics = nullptr, EntryTrampolines* reads = nullptr);
    void SetAtomicTable(uint64_t table);
    void SetLegacy36BitRegion(uint64_t start, uint64_t end) { m_legacy_region_start = start; m_legacy_region_end = end; }
    const std::vector<uint32_t>& GetInstructions() const { return m_patch_instructions; }
    size_t GetSectionSize() const noexcept;
    size_t GetDynamicArenaOffset() const noexcept;
    size_t GetDynamicArenaSize() const noexcept { return m_dynamic_arena_size; }

    static bool EmitDynamicThunk(uint64_t original_pc, uint32_t instruction, bool is_write,
                                 uint64_t thunk_va, uint64_t atomic_table,
                                 uint32_t* out_words, size_t max_words, size_t& out_word_count,
                                 std::pair<uint64_t, uint64_t>* out_restarts, size_t max_restarts,
                                 size_t& out_restart_count);

    [[nodiscard]] PatchMode GetPatchMode() const noexcept
    {
        return mode;
    }

private:
    using ModuleDestLabel = uintptr_t;

    struct Trampoline
    {
        ptrdiff_t patch_offset;
        uintptr_t module_offset;
    };

    void WriteLoadContext();
    void WriteSaveContext();
    void LockContext();
    void UnlockContext();
    void WriteSvcTrampoline(ModuleDestLabel module_dest, uint32_t svc_id);
    void WriteMrsHandler(ModuleDestLabel module_dest, oaknut::XReg dest_reg, oaknut::SystemReg src_reg);
    void WriteMsrHandler(ModuleDestLabel module_dest, oaknut::XReg src_reg);
    void WriteCntpctHandler(ModuleDestLabel module_dest, oaknut::XReg dest_reg);
    void WriteConstantMrsHandler(ModuleDestLabel module_dest, oaknut::XReg dest_reg, uint64_t value);
    void LoadThreadParameters(oaknut::XReg reg);
    void WriteStoreHandler(ModuleDestLabel module_dest, uint32_t instruction);
    void WriteReadHandler(ModuleDestLabel module_dest, uint32_t instruction);
    void WriteExclusiveHandler(ModuleDestLabel module_dest, uint32_t instruction, uint64_t atomic_table);

private:
    void BranchToPatch(uintptr_t module_dest)
    {
        curr_patch->m_branch_to_patch_relocations.push_back({c.offset(), module_dest});
    }

    void BranchToModule(uintptr_t module_dest)
    {
        curr_patch->m_branch_to_module_relocations.push_back({c.offset(), module_dest});
        c.dw(0);
    }

    void WriteModulePc(uintptr_t module_dest)
    {
        curr_patch->m_write_module_pc_relocations.push_back({c.offset(), module_dest});
        c.dx(0);
    }

private:
    // List of patch instructions we have generated.
    std::vector<uint32_t> m_patch_instructions{};
    // PCs immediately after reading the host TSD base. That base cannot survive migration.
    std::vector<ptrdiff_t> m_thread_parameters_loads{};
    std::vector<std::pair<ptrdiff_t, ptrdiff_t>> m_fault_restarts;
    std::vector<ptrdiff_t> m_atomic_table_relocations;
    size_t m_basic_read_bytes{}, m_extra_read_bytes{}, m_store_bytes{};
    size_t m_dynamic_arena_size{};
    uint32_t m_max_svc_id;
    uint64_t m_legacy_region_start{};
    uint64_t m_legacy_region_end{};

    // Relocation type for relative branch from module to patch.
    struct Relocation
    {
        ptrdiff_t patch_offset;  ///< Offset in bytes from the start of the patch section.
        uintptr_t module_offset; ///< Offset in bytes from the start of the text section.
    };

    struct ModulePatch
    {
        std::vector<Trampoline> m_trampolines;
        std::vector<Relocation> m_branch_to_patch_relocations{};
        std::vector<Relocation> m_branch_to_module_relocations{};
        std::vector<Relocation> m_write_module_pc_relocations{};
        // Literal kind: 0 = MapSmall start, 1 = ASLR end, 2 = MapSmall end.
        std::vector<Relocation> m_write_legacy_region_relocations{};
        std::vector<ModuleTextAddress> m_exclusives{};
        std::vector<Trampoline> m_atomic_handlers;
        std::vector<Trampoline> m_read_handlers;
        uint64_t m_patched_size{};
    };

    oaknut::VectorCodeGenerator c;
    oaknut::Label m_save_context{};
    oaknut::Label m_load_context{};
    PatchMode mode{PatchMode::None};
    size_t total_program_size{};
    size_t m_relocate_module_index{};
    std::vector<ModulePatch> modules;
    ModulePatch * curr_patch;
};

} // namespace Core::NCE
