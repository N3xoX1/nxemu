// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/asserts.h"
#include "yuzu_common/common_funcs.h"
#include <array>
#include <cstdint>

namespace Service::RO {

enum class NrrKind : uint8_t {
    User = 0,
    JitPlugin = 1,
    Count,
};

static constexpr size_t ModuleIdSize = 0x20;
struct ModuleId {
    std::array<uint8_t, ModuleIdSize> data;
};
static_assert(sizeof(ModuleId) == ModuleIdSize);

struct NrrCertification {
    static constexpr size_t RsaKeySize = 0x100;
    static constexpr size_t SignedSize = 0x120;

    uint64_t program_id_mask;
    uint64_t program_id_pattern;
    std::array<uint8_t, 0x10> reserved_10;
    std::array<uint8_t, RsaKeySize> modulus;
    std::array<uint8_t, RsaKeySize> signature;
};
static_assert(sizeof(NrrCertification) ==
              NrrCertification::RsaKeySize + NrrCertification::SignedSize);

class NrrHeader {
public:
    static constexpr uint32_t Magic = Common::MakeMagic('N', 'R', 'R', '0');

public:
    bool IsMagicValid() const {
        return m_magic == Magic;
    }

    bool IsProgramIdValid() const {
        return (m_program_id & m_certification.program_id_mask) ==
               m_certification.program_id_pattern;
    }

    NrrKind GetNrrKind() const {
        const NrrKind kind = static_cast<NrrKind>(m_nrr_kind);
        ASSERT(kind < NrrKind::Count);
        return kind;
    }

    uint64_t GetProgramId() const {
        return m_program_id;
    }

    uint32_t GetSize() const {
        return m_size;
    }

    uint32_t GetNumHashes() const {
        return m_num_hashes;
    }

    size_t GetHashesOffset() const {
        return m_hashes_offset;
    }

    uint32_t GetKeyGeneration() const {
        return m_key_generation;
    }

    const uint8_t* GetCertificationSignature() const {
        return m_certification.signature.data();
    }

    const uint8_t* GetCertificationSignedArea() const {
        return reinterpret_cast<const uint8_t*>(std::addressof(m_certification));
    }

    const uint8_t* GetCertificationModulus() const {
        return m_certification.modulus.data();
    }

    const uint8_t* GetSignature() const {
        return m_signature.data();
    }

    size_t GetSignedAreaSize() const {
        return m_size - GetSignedAreaOffset();
    }

    static constexpr size_t GetSignedAreaOffset() {
        return offsetof(NrrHeader, m_program_id);
    }

private:
    uint32_t m_magic;
    uint32_t m_key_generation;
    INSERT_PADDING_BYTES_NOINIT(8);
    NrrCertification m_certification;
    std::array<uint8_t, 0x100> m_signature;
    uint64_t m_program_id;
    uint32_t m_size;
    uint8_t m_nrr_kind; // 7.0.0+
    INSERT_PADDING_BYTES_NOINIT(3);
    uint32_t m_hashes_offset;
    uint32_t m_num_hashes;
    INSERT_PADDING_BYTES_NOINIT(8);
};
static_assert(sizeof(NrrHeader) == 0x350, "NrrHeader has wrong size");

class NroHeader {
public:
    static constexpr uint32_t Magic = Common::MakeMagic('N', 'R', 'O', '0');

public:
    bool IsMagicValid() const {
        return m_magic == Magic;
    }

    uint32_t GetSize() const {
        return m_size;
    }

    uint32_t GetTextOffset() const {
        return m_text_offset;
    }

    uint32_t GetTextSize() const {
        return m_text_size;
    }

    uint32_t GetRoOffset() const {
        return m_ro_offset;
    }

    uint32_t GetRoSize() const {
        return m_ro_size;
    }

    uint32_t GetRwOffset() const {
        return m_rw_offset;
    }

    uint32_t GetRwSize() const {
        return m_rw_size;
    }

    uint32_t GetBssSize() const {
        return m_bss_size;
    }

    const ModuleId* GetModuleId() const {
        return std::addressof(m_module_id);
    }

private:
    uint32_t m_entrypoint_insn;
    uint32_t m_mod_offset;
    INSERT_PADDING_BYTES_NOINIT(0x8);
    uint32_t m_magic;
    INSERT_PADDING_BYTES_NOINIT(0x4);
    uint32_t m_size;
    INSERT_PADDING_BYTES_NOINIT(0x4);
    uint32_t m_text_offset;
    uint32_t m_text_size;
    uint32_t m_ro_offset;
    uint32_t m_ro_size;
    uint32_t m_rw_offset;
    uint32_t m_rw_size;
    uint32_t m_bss_size;
    INSERT_PADDING_BYTES_NOINIT(0x4);
    ModuleId m_module_id;
    INSERT_PADDING_BYTES_NOINIT(0x20);
};
static_assert(sizeof(NroHeader) == 0x80, "NroHeader has wrong size");

} // namespace Service::RO
