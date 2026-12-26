// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <mutex>

#include "core/file_sys/errors.h"
#include "core/file_sys/fssystem/fs_i_storage.h"
#include "core/file_sys/vfs/vfs.h"

namespace FileSys {

class HierarchicalSha256Storage : public IReadOnlyStorage {
    YUZU_NON_COPYABLE(HierarchicalSha256Storage);
    YUZU_NON_MOVEABLE(HierarchicalSha256Storage);

public:
    static constexpr int32_t LayerCount = 3;
    static constexpr size_t HashSize = 256 / 8;

public:
    HierarchicalSha256Storage() : m_mutex() {}

    Result Initialize(VirtualFile* base_storages, int32_t layer_count, size_t htbs, void* hash_buf,
                      size_t hash_buf_size);

    virtual size_t GetSize() const override {
        return m_base_storage->GetSize();
    }

    virtual size_t Read(uint8_t* buffer, size_t length, size_t offset) const override;

private:
    VirtualFile m_base_storage;
    int64_t m_base_storage_size;
    char* m_hash_buffer;
    size_t m_hash_buffer_size;
    int32_t m_hash_target_block_size;
    int32_t m_log_size_ratio;
    std::mutex m_mutex;
};

} // namespace FileSys
