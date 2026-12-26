// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <cstring>

#include "core/file_sys/fssystem/fssystem_bucket_tree.h"

namespace FileSys::impl {

class SafeValue {
public:
    static int64_t GetInt64(const void* ptr) {
        int64_t value;
        std::memcpy(std::addressof(value), ptr, sizeof(int64_t));
        return value;
    }

    static int64_t GetInt64(const int64_t* ptr) {
        return GetInt64(static_cast<const void*>(ptr));
    }

    static int64_t GetInt64(const int64_t& v) {
        return GetInt64(std::addressof(v));
    }

    static void SetInt64(void* dst, const void* src) {
        std::memcpy(dst, src, sizeof(int64_t));
    }

    static void SetInt64(void* dst, const int64_t* src) {
        return SetInt64(dst, static_cast<const void*>(src));
    }

    static void SetInt64(void* dst, const int64_t& v) {
        return SetInt64(dst, std::addressof(v));
    }
};

template <typename IteratorType>
struct BucketTreeNode {
    using Header = BucketTree::NodeHeader;

    Header header;

    int32_t GetCount() const {
        return this->header.count;
    }

    void* GetArray() {
        return std::addressof(this->header) + 1;
    }
    template <typename T>
    T* GetArray() {
        return reinterpret_cast<T*>(this->GetArray());
    }
    const void* GetArray() const {
        return std::addressof(this->header) + 1;
    }
    template <typename T>
    const T* GetArray() const {
        return reinterpret_cast<const T*>(this->GetArray());
    }

    int64_t GetBeginOffset() const {
        return *this->GetArray<int64_t>();
    }
    int64_t GetEndOffset() const {
        return this->header.offset;
    }

    IteratorType GetBegin() {
        return IteratorType(this->GetArray<int64_t>());
    }
    IteratorType GetEnd() {
        return IteratorType(this->GetArray<int64_t>()) + this->header.count;
    }
    IteratorType GetBegin() const {
        return IteratorType(this->GetArray<int64_t>());
    }
    IteratorType GetEnd() const {
        return IteratorType(this->GetArray<int64_t>()) + this->header.count;
    }

    IteratorType GetBegin(size_t entry_size) {
        return IteratorType(this->GetArray(), entry_size);
    }
    IteratorType GetEnd(size_t entry_size) {
        return IteratorType(this->GetArray(), entry_size) + this->header.count;
    }
    IteratorType GetBegin(size_t entry_size) const {
        return IteratorType(this->GetArray(), entry_size);
    }
    IteratorType GetEnd(size_t entry_size) const {
        return IteratorType(this->GetArray(), entry_size) + this->header.count;
    }
};

constexpr inline int64_t GetBucketTreeEntryOffset(int64_t entry_set_offset, size_t entry_size,
                                              int32_t entry_index) {
    return entry_set_offset + sizeof(BucketTree::NodeHeader) +
           entry_index * static_cast<int64_t>(entry_size);
}

constexpr inline int64_t GetBucketTreeEntryOffset(int32_t entry_set_index, size_t node_size,
                                              size_t entry_size, int32_t entry_index) {
    return GetBucketTreeEntryOffset(entry_set_index * static_cast<int64_t>(node_size), entry_size,
                                    entry_index);
}

} // namespace FileSys::impl
