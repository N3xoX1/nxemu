// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <optional>

#include "core/file_sys/fssystem/fs_i_storage.h"
#include "core/file_sys/fssystem/fs_types.h"

namespace FileSys {

class IntegrityVerificationStorage : public IReadOnlyStorage {
    YUZU_NON_COPYABLE(IntegrityVerificationStorage);
    YUZU_NON_MOVEABLE(IntegrityVerificationStorage);

public:
    static constexpr int64_t HashSize = 256 / 8;

    struct BlockHash {
        std::array<uint8_t, HashSize> hash;
    };
    static_assert(std::is_trivial_v<BlockHash>);

public:
    IntegrityVerificationStorage()
        : m_verification_block_size(0), m_verification_block_order(0),
          m_upper_layer_verification_block_size(0), m_upper_layer_verification_block_order(0) {}
    virtual ~IntegrityVerificationStorage() override {
        this->Finalize();
    }

    void Initialize(VirtualFile hs, VirtualFile ds, int64_t verif_block_size,
                    int64_t upper_layer_verif_block_size, bool is_real_data);
    void Finalize();

    virtual size_t Read(uint8_t* buffer, size_t size, size_t offset) const override;
    virtual size_t GetSize() const override;

    int64_t GetBlockSize() const {
        return m_verification_block_size;
    }

private:
    static void SetValidationBit(BlockHash* hash) {
        ASSERT(hash != nullptr);
        hash->hash[HashSize - 1] |= 0x80;
    }

    static bool IsValidationBit(const BlockHash* hash) {
        ASSERT(hash != nullptr);
        return (hash->hash[HashSize - 1] & 0x80) != 0;
    }

private:
    VirtualFile m_hash_storage;
    VirtualFile m_data_storage;
    int64_t m_verification_block_size;
    int64_t m_verification_block_order;
    int64_t m_upper_layer_verification_block_size;
    int64_t m_upper_layer_verification_block_order;
    bool m_is_real_data;
};

} // namespace FileSys
