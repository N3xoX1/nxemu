// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <vector>

#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "common/swap.h"
#include "core/file_sys/vfs/vfs_types.h"
#include <nxemu-module-spec/operating_system.h>

namespace FileSys {

enum class ProgramFilePermission : uint64_t {
    MountContent = 1ULL << 0,
    SaveDataBackup = 1ULL << 5,
    SdCard = 1ULL << 21,
    Calibration = 1ULL << 34,
    Bit62 = 1ULL << 62,
    Everything = 1ULL << 63,
};

/**
 * Helper which implements an interface to parse Program Description Metadata (NPDM)
 * Data can either be loaded from a file path or with data and an offset into it.
 */
class ProgramMetadata :
    public IProgramMetadata
{
public:
    using KernelCapabilityDescriptors = std::vector<uint32_t>;

    ProgramMetadata();
    ~ProgramMetadata();

    ProgramMetadata(const ProgramMetadata&) = default;
    ProgramMetadata& operator=(const ProgramMetadata&) = default;

    ProgramMetadata(ProgramMetadata&&) = default;
    ProgramMetadata& operator=(ProgramMetadata&&) = default;

    /// Gets a default ProgramMetadata configuration, should only be used for homebrew formats where
    /// we do not have an NPDM file
    static ProgramMetadata GetDefault();

    LoaderResultStatus Load(VirtualFile file);
    LoaderResultStatus Reload(VirtualFile file);

    /// Load from parameters instead of NPDM file, used for KIP
    void LoadManual(bool is_64_bit, ProgramAddressSpaceType address_space, int32_t main_thread_prio,
                    uint32_t main_thread_core, uint32_t main_thread_stack_size, uint64_t title_id,
                    uint64_t filesystem_permissions, uint32_t system_resource_size,
                    KernelCapabilityDescriptors capabilities);

    bool Is64BitProgram() const;
    ProgramAddressSpaceType GetAddressSpaceType() const;
    uint8_t GetMainThreadPriority() const;
    uint8_t GetMainThreadCore() const;
    uint32_t GetMainThreadStackSize() const;
    uint64_t GetTitleID() const;
    uint64_t GetFilesystemPermissions() const;
    uint32_t GetSystemResourceSize() const;
    PoolPartition GetPoolPartition() const;
    const uint32_t * GetKernelCapabilities() const;
    uint32_t GetKernelCapabilitiesSize() const;
    const char * GetName() const;
    int64_t GetRemoteMemorySize() const;
    uint32_t GetMaxSvcId() const;

    void Print() const;

private:
    struct Header {
        std::array<char, 4> magic;
        std::array<uint8_t, 8> reserved;
        union {
            uint8_t flags;

            BitField<0, 1, uint8_t> has_64_bit_instructions;
            BitField<1, 3, ProgramAddressSpaceType> address_space_type;
            BitField<4, 4, uint8_t> reserved_2;
        };
        uint8_t reserved_3;
        uint8_t main_thread_priority;
        uint8_t main_thread_cpu;
        u32_le remote_memory_size;
        u32_le system_resource_size;
        u32_le process_category;
        u32_le main_stack_size;
        std::array<uint8_t, 0x10> application_name;
        std::array<uint8_t, 0x40> reserved_5;
        u32_le aci_offset;
        u32_le aci_size;
        u32_le acid_offset;
        u32_le acid_size;
    };

    static_assert(sizeof(Header) == 0x80, "NPDM header structure size is wrong");

    struct AcidHeader {
        std::array<uint8_t, 0x100> signature;
        std::array<uint8_t, 0x100> nca_modulus;
        std::array<char, 4> magic;
        u32_le nca_size;
        std::array<uint8_t, 0x4> reserved;
        union {
            uint32_t flags;

            BitField<0, 1, uint32_t> production_flag;
            BitField<1, 1, uint32_t> unqualified_approval;
            BitField<2, 4, PoolPartition> pool_partition;
        };
        u64_le title_id_min;
        u64_le title_id_max;
        u32_le fac_offset;
        u32_le fac_size;
        u32_le sac_offset;
        u32_le sac_size;
        u32_le kac_offset;
        u32_le kac_size;
        INSERT_PADDING_BYTES(0x8);
    };

    static_assert(sizeof(AcidHeader) == 0x240, "ACID header structure size is wrong");

    struct AciHeader {
        std::array<char, 4> magic;
        std::array<uint8_t, 0xC> reserved;
        u64_le title_id;
        INSERT_PADDING_BYTES(0x8);
        u32_le fah_offset;
        u32_le fah_size;
        u32_le sac_offset;
        u32_le sac_size;
        u32_le kac_offset;
        u32_le kac_size;
        INSERT_PADDING_BYTES(0x8);
    };

    static_assert(sizeof(AciHeader) == 0x40, "ACI0 header structure size is wrong");

    // FileAccessControl and FileAccessHeader need loaded per-component: this layout does not
    // reflect the real layout to avoid reference binding to misaligned addresses
    struct FileAccessControl {
        uint8_t version;
        // 3 padding bytes
        u64_le permissions;
        std::array<uint8_t, 0x20> unknown;
    };

    struct FileAccessHeader {
        uint8_t version;
        // 3 padding bytes
        u64_le permissions;
        u32_le unk_offset;
        u32_le unk_size;
        u32_le unk_offset_2;
        u32_le unk_size_2;
    };

    Header npdm_header{};
    AciHeader aci_header{};
    AcidHeader acid_header{};

    FileAccessControl acid_file_access{};
    FileAccessHeader aci_file_access{};

    KernelCapabilityDescriptors aci_kernel_capabilities{};
    bool switch2_acid{};
};

} // namespace FileSys
