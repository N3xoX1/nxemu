// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// T7.1: Persistent AOT code cache binary format shared by Dynarmic blocks (C1)
// and function-level AOT code (C2.2 own SSA backend).
#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace NxCpu::Aot {

inline constexpr std::array<char, 8> kAotMagic = {'N', 'X', 'A', 'O', 'T', '0', '1', '\0'};
inline constexpr uint32_t kAotFormatVersion = 6;  // 6: the guest CPU in the header

enum class HostArch : uint16_t {
    Unknown = 0,
    X86_64 = 1,
    Arm64 = 2,
};

enum HostIsaFlags : uint32_t {
    IsaNone = 0,
    IsaSse42 = 1u << 0,
    IsaAvx = 1u << 1,
    IsaAvx2 = 1u << 2,
    IsaFma = 1u << 3,
    IsaBmi1 = 1u << 4,
    IsaBmi2 = 1u << 5,
    IsaLzcnt = 1u << 6,
    IsaAvx512F = 1u << 7,
    IsaAes = 1u << 8,
    IsaSha = 1u << 9,
    IsaGfni = 1u << 10,
    IsaF16c = 1u << 11,
    IsaAvx512DQ = 1u << 12,
    IsaAvx512VL = 1u << 13,
};

enum class CodegenId : uint16_t {
    Unknown = 0,
    DynarmicBlock = 1,
    OwnSsaV1 = 2,
};

enum class AbiId : uint16_t {
    Default = 0,
    OwnStrict = 1,
    OwnRecompAapcs = 2,
};

enum IrOptionFlags : uint32_t {
    IrOptNone = 0,
    IrOptFmaFusion = 1u << 0,
    IrOptFastNan = 1u << 1,
    IrOptHwWriteTrack = 1u << 2,
    IrOptAapcsAbi = 1u << 3,
    IrOptHleMem = 1u << 4,
    IrOptPreemptCheck = 1u << 6,
    IrOptFastmemTrap = 1u << 7,
    IrOptIntegerRegions = 1u << 8,
    IrOptInlineLeaves = 1u << 9,
    IrOptCompactRegions = 1u << 10,
    IrOptShareRegions = 1u << 11,
    IrOptRunUntilExit = 1u << 12,
    IrOptResumeEntries = 1u << 13,
    IrOptJoinSuffixes = 1u << 14,
    IrOptPinX8 = 1u << 15,
    IrOptCallLiveness = 1u << 16,
    IrOptGroupLeaves = 1u << 17,
    IrOptGroupImports = 1u << 18,
    IrOptLocalBranch = 1u << 19,
    IrOptFloatTraps = 1u << 21,
    IrOptLearnTargets = 1u << 20,
};

struct AotCacheConfig {
    HostArch host_arch = HostArch::Unknown;
    uint32_t host_isa_flags = IsaNone;
    CodegenId codegen_id = CodegenId::OwnSsaV1;
    uint16_t codegen_version = 1;
    AbiId abi_id = AbiId::OwnStrict;
    uint32_t ir_options = IrOptFmaFusion;
    uint32_t guest_cpu = 0;  // GuestCpuFeatures::ToCacheId: they change the translated IR
    // Hash of the emulator build that generated the code. Native code depends on guest state offsets
    // and helper ABIs that codegen_version, bumped by hand, can miss: another build never loads it.
    uint64_t build_hash = 0;

    bool operator==(const AotCacheConfig& o) const {
        return host_arch == o.host_arch && host_isa_flags == o.host_isa_flags && codegen_id == o.codegen_id &&
               codegen_version == o.codegen_version && abi_id == o.abi_id && ir_options == o.ir_options &&
               guest_cpu == o.guest_cpu && build_hash == o.build_hash;
    }
    bool operator!=(const AotCacheConfig& o) const { return !(*this == o); }
};

using BuildId = std::array<uint8_t, 32>;

struct AotModuleKey {
    BuildId build_id{};
    uint64_t nso_hash = 0;

    bool operator==(const AotModuleKey& o) const { return build_id == o.build_id && nso_hash == o.nso_hash; }
    bool operator!=(const AotModuleKey& o) const { return !(*this == o); }
};

struct AotCodeRange {
    uint64_t module_offset = 0;
    uint32_t size = 0;
    uint32_t reserved = 0;
    uint64_t content_hash = 0;

    bool operator==(const AotCodeRange& o) const {
        return module_offset == o.module_offset && size == o.size && content_hash == o.content_hash;
    }
};

enum class SlotKind : uint16_t {
    DirectCall = 0,
    TailCall = 1,
    TargetCell = 2,  // what an indirect call or jump reached last: target_module_offset is its own address
};

struct AotSlot {
    uint32_t slot_index = 0;
    SlotKind kind = SlotKind::DirectCall;
    uint16_t reserved = 0;
    uint64_t target_module_offset = 0;

    bool operator==(const AotSlot& o) const {
        return slot_index == o.slot_index && kind == o.kind && reserved == o.reserved && target_module_offset == o.target_module_offset;
    }
};

enum class RelocKind : uint16_t {
    Rel32 = 0,
    Abs64 = 1,
    SlotTable = 2,
    RipSlot = 3,
};

struct AotRelocation {
    uint32_t code_offset = 0;
    RelocKind kind = RelocKind::Rel32;
    uint16_t reserved = 0;
    uint32_t target_index = 0;
    int32_t addend = 0;

    bool operator==(const AotRelocation& o) const {
        return code_offset == o.code_offset && kind == o.kind && target_index == o.target_index && addend == o.addend;
    }
};

// Fastmem fault table entry, one per guest load/store (see aot_fault_site.h)
struct AotTrapSite {
    uint32_t host_offset = 0;    // faulting load/store instruction, from the blob start
    uint32_t resume_offset = 0;  // next instruction
    uint8_t kind = 0;            // Fault::Kind
    uint8_t bytes = 0;           // 1, 2, 4, 8, 16
    uint8_t va_reg = 0;          // host GPR holding the guest address
    uint8_t data_reg = 0;        // host GPR or XMM
    int32_t disp = 0;
    uint32_t imm = 0;
    uint32_t id = 0;             // Fault::SiteId, Fault::kSiteChecked

    bool operator==(const AotTrapSite& o) const {
        return host_offset == o.host_offset && resume_offset == o.resume_offset && kind == o.kind &&
               bytes == o.bytes && va_reg == o.va_reg && data_reg == o.data_reg && disp == o.disp && imm == o.imm &&
               id == o.id;
    }
};

// Reuses the unused 16-byte call-site table in format 2. Interpreted
// only with IrOptResumeEntries. All three offsets survive relocation.
struct AotResumeSite {
    uint32_t block_offset = 0;
    uint32_t prologue_offset = 0;
    uint64_t guest_pc_offset = 0;

    bool operator==(const AotResumeSite& o) const {
        return block_offset == o.block_offset && prologue_offset == o.prologue_offset &&
               guest_pc_offset == o.guest_pc_offset;
    }
};

struct AotExitSite {
    uint32_t host_offset = 0;
    uint32_t reason = 0;
    uint64_t guest_pc_offset = 0;

    bool operator==(const AotExitSite& o) const {
        return host_offset == o.host_offset && reason == o.reason && guest_pc_offset == o.guest_pc_offset;
    }
};

struct AotUnwindInfo {
    uint16_t prologue_size = 0;
    uint16_t pushed_gpr_mask = 0;
    uint32_t frame_size = 0;
    uint32_t saved_xmm_mask = 0;
    std::vector<uint8_t> platform_data;  // Windows UNWIND_INFO or Linux .eh_frame FDE

    bool operator==(const AotUnwindInfo& o) const {
        return prologue_size == o.prologue_size && pushed_gpr_mask == o.pushed_gpr_mask &&
               frame_size == o.frame_size && saved_xmm_mask == o.saved_xmm_mask && platform_data == o.platform_data;
    }
};

struct AotCalleeSummary {
    uint32_t gpr_read = ~0u;
    uint32_t gpr_written = ~0u;
    uint32_t q_read = ~0u;
    uint32_t q_written = ~0u;
    uint16_t host_gpr_clobbered = 0xFFFFu;
    uint16_t host_xmm_clobbered = 0xFFFFu;
    uint8_t flags = 0;  // bit 0: valid, bit 1: no_fault_no_halt

    static constexpr uint8_t kValid = 1u << 0;
    static constexpr uint8_t kNoFault = 1u << 1;
    static constexpr uint8_t kHotPgo = 1u << 2;

    bool Valid() const noexcept { return (flags & kValid) != 0; }
    bool NoFault() const noexcept { return (flags & kNoFault) != 0; }
    bool HotPgo() const noexcept { return (flags & kHotPgo) != 0; }
    // True if a callee with `*this` summary satisfies all assumptions made under `assumed`.
    bool Preserves(const AotCalleeSummary& assumed) const noexcept {
        if (!assumed.Valid()) return true;
        if (!Valid()) return false;
        if (assumed.NoFault() && !NoFault()) return false;
        return (gpr_read & ~assumed.gpr_read) == 0 && (gpr_written & ~assumed.gpr_written) == 0 &&
               (q_read & ~assumed.q_read) == 0 && (q_written & ~assumed.q_written) == 0 &&
               (host_gpr_clobbered & ~assumed.host_gpr_clobbered) == 0 &&
               (host_xmm_clobbered & ~assumed.host_xmm_clobbered) == 0;
    }
    bool operator==(const AotCalleeSummary& o) const = default;
};

struct AotEntry {
    uint64_t module_offset = 0;  // entry PC relative to module base
    uint32_t entry_offset = 0;   // standard entry point inside `code`
    uint32_t fast_entry_offset = 0;  // direct AOT->AOT call-slot entry point inside `code`
    uint32_t guest_inst_count = 0;
    std::vector<uint8_t> code;
    std::vector<AotCodeRange> guest_ranges;
    std::vector<AotSlot> slots;
    std::vector<AotRelocation> relocations;
    std::vector<AotTrapSite> trap_sites;
    std::vector<AotResumeSite> resume_sites;
    std::vector<AotExitSite> exit_sites;
    AotUnwindInfo unwind;

    // Non-serialized view of machine code already placed in ExecutableArena.
    // Once placed, `code` is released from heap RAM and cache serialization
    // reconstructs the unpatched bytes from this arena slice.
    const uint8_t* placed_code = nullptr;
    uint32_t placed_code_size = 0;
    uint64_t code_hash = 0;
    // Inter-procedural callee summary & intra-module dependencies (persisted in format v5).
    AotCalleeSummary summary;
    std::vector<std::pair<uint64_t, AotCalleeSummary>> summary_deps;
    std::vector<uint64_t> missing_summary_callees;
    uint64_t summary_base = 0;  // runtime module base used to encode summary_deps as module-relative offsets

    uint32_t CodeSize() const noexcept {
        return !code.empty() ? static_cast<uint32_t>(code.size()) : placed_code_size;
    }

    size_t ApproxBytes() const {
        return code.size() + guest_ranges.size() * sizeof(AotCodeRange) + slots.size() * sizeof(AotSlot) +
               relocations.size() * sizeof(AotRelocation) + trap_sites.size() * sizeof(AotTrapSite) +
               resume_sites.size() * sizeof(AotResumeSite) + exit_sites.size() * sizeof(AotExitSite) +
               unwind.platform_data.size() + sizeof(AotEntry);
    }

    bool SameCompiledBody(const AotEntry& o) const {
        return module_offset == o.module_offset && entry_offset == o.entry_offset &&
               fast_entry_offset == o.fast_entry_offset && guest_inst_count == o.guest_inst_count &&
               CodeSize() == o.CodeSize() && code_hash == o.code_hash &&
               guest_ranges == o.guest_ranges && slots == o.slots && relocations == o.relocations &&
               trap_sites == o.trap_sites && resume_sites == o.resume_sites && exit_sites == o.exit_sites &&
               unwind == o.unwind && summary == o.summary && summary_deps == o.summary_deps;
    }

    bool operator==(const AotEntry& o) const {
        return module_offset == o.module_offset && entry_offset == o.entry_offset &&
               fast_entry_offset == o.fast_entry_offset && guest_inst_count == o.guest_inst_count &&
               code == o.code && guest_ranges == o.guest_ranges &&
               slots == o.slots && relocations == o.relocations && trap_sites == o.trap_sites &&
               resume_sites == o.resume_sites && exit_sites == o.exit_sites && unwind == o.unwind;
    }
};

// Fast 64-bit hash (wyhash/splitmix-style) for checksums and guest code range hashing.
uint64_t HashBytes64(const void* data, size_t size, uint64_t seed = 0x9E3779B97F4A7C15ull);

// Compute the four build-id hashes in one pass over the text segment.
AotModuleKey MakeModuleKey(const uint8_t* text, size_t size, uint64_t base);

// Detects the current host architecture and ISA feature flags (AVX2, FMA, BMI2, SSE4.2, etc.).
HostArch DetectHostArch();
uint32_t DetectHostIsaFlags();
AotCacheConfig MakeDefaultHostConfig(CodegenId codegen_id, uint16_t codegen_version, AbiId abi_id, uint32_t ir_options);

// Binary serialization/deserialization of a module file (header + per-entry checksummed records).
bool SerializeModule(const AotCacheConfig& cfg, const AotModuleKey& key, const std::vector<AotEntry>& entries,
                     std::vector<uint8_t>& out_bytes);

struct LoadModuleStats {
    uint32_t entries_loaded = 0;
    uint32_t entries_corrupt = 0;
    bool header_valid = false;
    bool config_matched = false;
};

bool DeserializeModule(const uint8_t* data, size_t size, const AotCacheConfig& expected_cfg,
                       const AotModuleKey& expected_key, std::vector<AotEntry>& out_entries,
                       LoadModuleStats* stats = nullptr);

}  // namespace NxCpu::Aot
