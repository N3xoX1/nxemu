// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstring>
#include <optional>

#include "common/literals.h"
#include <array>
#include <cstdint>
#include "core/file_sys/fssystem/fs_i_storage.h"
#include "core/file_sys/fssystem/fssystem_bucket_tree.h"

namespace FileSys {

using namespace Common::Literals;

class AesCtrCounterExtendedStorage : public IReadOnlyStorage {
    YUZU_NON_COPYABLE(AesCtrCounterExtendedStorage);
    YUZU_NON_MOVEABLE(AesCtrCounterExtendedStorage);

public:
    static constexpr size_t BlockSize = 0x10;
    static constexpr size_t KeySize = 0x10;
    static constexpr size_t IvSize = 0x10;
    static constexpr size_t NodeSize = 16_KiB;

    class IDecryptor {
    public:
        virtual ~IDecryptor() {}
        virtual void Decrypt(uint8_t* buf, size_t buf_size, const std::array<uint8_t, KeySize>& key,
                             const std::array<uint8_t, IvSize>& iv) = 0;
    };

    struct Entry {
        std::array<uint8_t, sizeof(int64_t)> offset;
        std::array<uint8_t, 3> reserved;
        int32_t generation;

        void SetOffset(int64_t value) {
            std::memcpy(this->offset.data(), std::addressof(value), sizeof(int64_t));
        }

        int64_t GetOffset() const {
            int64_t value;
            std::memcpy(std::addressof(value), this->offset.data(), sizeof(int64_t));
            return value;
        }
    };
    static_assert(sizeof(Entry) == 0x10);
    static_assert(alignof(Entry) == 4);
    static_assert(std::is_trivial_v<Entry>);

public:
    static constexpr int64_t QueryHeaderStorageSize() {
        return BucketTree::QueryHeaderStorageSize();
    }

    static constexpr int64_t QueryNodeStorageSize(int32_t entry_count) {
        return BucketTree::QueryNodeStorageSize(NodeSize, sizeof(Entry), entry_count);
    }

    static constexpr int64_t QueryEntryStorageSize(int32_t entry_count) {
        return BucketTree::QueryEntryStorageSize(NodeSize, sizeof(Entry), entry_count);
    }

    static Result CreateSoftwareDecryptor(std::unique_ptr<IDecryptor>* out);

public:
    AesCtrCounterExtendedStorage()
        : m_table(), m_data_storage(), m_secure_value(), m_counter_offset(), m_decryptor() {}
    virtual ~AesCtrCounterExtendedStorage() {
        this->Finalize();
    }

    Result Initialize(const void* key, size_t key_size, uint32_t secure_value, int64_t counter_offset,
                      VirtualFile data_storage, VirtualFile node_storage, VirtualFile entry_storage,
                      int32_t entry_count, std::unique_ptr<IDecryptor>&& decryptor);
    void Finalize();

    bool IsInitialized() const {
        return m_table.IsInitialized();
    }

    virtual size_t Read(uint8_t* buffer, size_t size, size_t offset) const override;

    virtual size_t GetSize() const override {
        BucketTree::Offsets offsets;
        ASSERT(R_SUCCEEDED(m_table.GetOffsets(std::addressof(offsets))));

        return offsets.end_offset;
    }

    Result GetEntryList(Entry* out_entries, int32_t* out_entry_count, int32_t entry_count, int64_t offset,
                        int64_t size);

private:
    Result Initialize(const void* key, size_t key_size, uint32_t secure_value, VirtualFile data_storage,
                      VirtualFile table_storage);

private:
    mutable BucketTree m_table;
    VirtualFile m_data_storage;
    std::array<uint8_t, KeySize> m_key;
    uint32_t m_secure_value;
    int64_t m_counter_offset;
    std::unique_ptr<IDecryptor> m_decryptor;
};

} // namespace FileSys
