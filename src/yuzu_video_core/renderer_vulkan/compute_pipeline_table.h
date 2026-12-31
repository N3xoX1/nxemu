// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstring>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <utility>

#include "common/cityhash.h"
#include <cstdint>

namespace Vulkan {

struct ComputePipelineCacheKey {
    uint64_t unique_hash;
    uint32_t shared_memory_size;
    std::array<uint32_t, 3> workgroup_size;
    std::array<uint32_t, 8> cbuf_sizes;
    uint32_t texture_table_size;
    uint32_t reserved;

    size_t Hash() const noexcept {
        return static_cast<size_t>(Common::CityHash64(reinterpret_cast<const char*>(this), sizeof *this));
    }

    bool operator==(const ComputePipelineCacheKey& rhs) const noexcept {
        return std::memcmp(&rhs, this, sizeof *this) == 0;
    }

    bool operator!=(const ComputePipelineCacheKey& rhs) const noexcept {
        return !operator==(rhs);
    }
};
static_assert(std::has_unique_object_representations_v<ComputePipelineCacheKey>);
static_assert(std::is_trivially_copyable_v<ComputePipelineCacheKey>);
static_assert(std::is_trivially_constructible_v<ComputePipelineCacheKey>);

} // namespace Vulkan

namespace std {

template <>
struct hash<Vulkan::ComputePipelineCacheKey> {
    size_t operator()(const Vulkan::ComputePipelineCacheKey& k) const noexcept {
        return k.Hash();
    }
};

} // namespace std

namespace Vulkan {

// Short dispatch sequences often alternate several compute shaders. Keep a
// direct-mapped index of stable map nodes. The complete key is always compared
// and the caller still runs synthetic validation and recipe recording.
template <class Pipeline, class Key = ComputePipelineCacheKey>
class ComputePipelineTable {
    using Value = std::unique_ptr<Pipeline>;
    using Map = std::unordered_map<Key, Value>;

public:
    typename Map::const_iterator begin() const { return entries.begin(); }
    typename Map::const_iterator end() const { return entries.end(); }

    // A cached build failure has a slot holding a null pipeline.
    const Value* Find(const Key& key) {
        const typename Map::value_type*& hit = recent[Bucket(key)];
        if (hit && hit->first == key) {
            return &hit->second;
        }
        const typename Map::const_iterator it = entries.find(key);
        if (it == entries.end()) {
            return nullptr;
        }
        hit = &*it;
        return &it->second;
    }

    std::pair<Value&, bool> Insert(const Key& key, Value value = {}) {
        auto [it, inserted] = entries.try_emplace(key, std::move(value));
        return {it->second, inserted};
    }

    Value Retire(const Key& key) {
        recent[Bucket(key)] = nullptr;
        typename Map::node_type node = entries.extract(key);
        return node.empty() ? Value{} : std::move(node.mapped());
    }

private:
    static constexpr size_t Slots = 512;

    static size_t Bucket(const Key& key) noexcept {
        return (key.unique_hash ^ key.workgroup_size[0] ^ key.shared_memory_size ^
                key.cbuf_sizes[0]) & (Slots - 1);
    }

    Map entries;
    std::array<const typename Map::value_type*, Slots> recent{};
};

} // namespace Vulkan
