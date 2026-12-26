// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>

#include "common/alignment.h"
#include "core/file_sys/fssystem/fssystem_integrity_verification_storage.h"

namespace FileSys {

constexpr inline uint32_t ILog2(uint32_t val) {
    ASSERT(val > 0);
    return static_cast<uint32_t>((sizeof(uint32_t) * 8) - 1 - std::countl_zero<uint32_t>(val));
}

void IntegrityVerificationStorage::Initialize(VirtualFile hs, VirtualFile ds, int64_t verif_block_size,
                                              int64_t upper_layer_verif_block_size, bool is_real_data) {
    // Validate preconditions.
    ASSERT(verif_block_size >= HashSize);

    // Set storages.
    m_hash_storage = hs;
    m_data_storage = ds;

    // Set verification block sizes.
    m_verification_block_size = verif_block_size;
    m_verification_block_order = ILog2(static_cast<uint32_t>(verif_block_size));
    ASSERT(m_verification_block_size == 1ll << m_verification_block_order);

    // Set upper layer block sizes.
    upper_layer_verif_block_size = std::max(upper_layer_verif_block_size, HashSize);
    m_upper_layer_verification_block_size = upper_layer_verif_block_size;
    m_upper_layer_verification_block_order = ILog2(static_cast<uint32_t>(upper_layer_verif_block_size));
    ASSERT(m_upper_layer_verification_block_size == 1ll << m_upper_layer_verification_block_order);

    // Validate sizes.
    {
        int64_t hash_size = m_hash_storage->GetSize();
        int64_t data_size = m_data_storage->GetSize();
        ASSERT(((hash_size / HashSize) * m_verification_block_size) >= data_size);
    }

    // Set data.
    m_is_real_data = is_real_data;
}

void IntegrityVerificationStorage::Finalize() {
    m_hash_storage = VirtualFile();
    m_data_storage = VirtualFile();
}

size_t IntegrityVerificationStorage::Read(uint8_t* buffer, size_t size, size_t offset) const {
    // Succeed if zero size.
    if (size == 0) {
        return size;
    }

    // Validate arguments.
    ASSERT(buffer != nullptr);

    // Validate the offset.
    int64_t data_size = m_data_storage->GetSize();
    ASSERT(offset <= static_cast<size_t>(data_size));

    // Validate the access range.
    ASSERT(R_SUCCEEDED(IStorage::CheckAccessRange(
        offset, size, Common::AlignUp(data_size, static_cast<size_t>(m_verification_block_size)))));

    // Determine the read extents.
    size_t read_size = size;
    if (static_cast<int64_t>(offset + read_size) > data_size) {
        // Determine the padding sizes.
        int64_t padding_offset = data_size - offset;
        size_t padding_size = static_cast<size_t>(
            m_verification_block_size - (padding_offset & (m_verification_block_size - 1)));
        ASSERT(static_cast<int64_t>(padding_size) < m_verification_block_size);

        // Clear the padding.
        std::memset(static_cast<uint8_t*>(buffer) + padding_offset, 0, padding_size);

        // Set the new in-bounds size.
        read_size = static_cast<size_t>(data_size - offset);
    }

    // Perform the read.
    return m_data_storage->Read(buffer, read_size, offset);
}

size_t IntegrityVerificationStorage::GetSize() const {
    return m_data_storage->GetSize();
}

} // namespace FileSys
