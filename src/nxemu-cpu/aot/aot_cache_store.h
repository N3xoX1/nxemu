// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// T7.1: Thread-safe persistent AOT code cache store with RAM LRU cap,
// atomic disk persistence, and guest code-range invalidation.
#pragma once

#include "aot_cache_format.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace NxCpu::Aot {

struct AotStoreStats {
    size_t resident_entries = 0;
    size_t resident_bytes = 0;
    size_t max_ram_bytes = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t evictions = 0;
    uint64_t invalidations = 0;
};

class AotCacheStore {
public:
    AotCacheStore(std::filesystem::path cache_dir, AotCacheConfig config, size_t max_ram_bytes = 256ull << 20);

    // Streams valid entries in file order. The visitor runs without holding the store lock.
    bool ReadModule(const AotModuleKey& key, const std::function<void(AotEntry&&)>& visit,
                    LoadModuleStats* stats = nullptr) const;

    // Loads a module's persistent cache file from disk into the RAM LRU store.
    // Returns false if the file does not exist or fails header/config/key validation.
    bool LoadModule(const AotModuleKey& key, LoadModuleStats* stats = nullptr);

    // Atomically persists all currently resident entries for `key` to disk.
    bool SaveModule(const AotModuleKey& key) const;

    // Inserts or replaces a compiled entry (respecting the RAM LRU cap).
    void Put(const AotModuleKey& key, AotEntry entry);
    void PutShared(const AotModuleKey& key, std::shared_ptr<const AotEntry> entry);

    // Looks up an entry by (module key, module_offset) and refreshes its LRU position.
    std::shared_ptr<const AotEntry> Get(const AotModuleKey& key, uint64_t module_offset);

    // Invalidates any cached entries for `key` whose guest_ranges overlap [module_offset, module_offset + size).
    size_t InvalidateRange(const AotModuleKey& key, uint64_t module_offset, uint64_t size);

    // Remove one already identified function without rescanning every guest range.
    void Erase(const AotModuleKey& key, uint64_t module_offset);

    // Drops all resident entries for a module (or all modules).
    void ClearModule(const AotModuleKey& key);
    void ClearAll();

    AotStoreStats GetStats() const;
    std::filesystem::path ModulePath(const AotModuleKey& key) const;
    // The module's recipe: shared by every code generator and ABI
    std::filesystem::path RecipePath(const AotModuleKey& key) const;
    // Calls visit for each resident entry of the module, with the store lock held
    void ForEachEntry(const AotModuleKey& key, const std::function<void(const AotEntry&)>& visit) const;

private:
    struct EntryKey {
        AotModuleKey mod;
        uint64_t offset = 0;
        bool operator==(const EntryKey& o) const { return offset == o.offset && mod == o.mod; }
    };
    struct EntryKeyHash {
        size_t operator()(const EntryKey& k) const noexcept {
            const uint64_t h1 = HashBytes64(k.mod.build_id.data(), k.mod.build_id.size(), k.mod.nso_hash);
            return static_cast<size_t>(h1 ^ (k.offset * 0x9E3779B97F4A7C15ull));
        }
    };
    struct LruNode {
        EntryKey key;
        std::shared_ptr<const AotEntry> entry;
        size_t bytes = 0;
    };

    void EvictIfNeededLocked();

    std::filesystem::path m_cache_dir;
    AotCacheConfig m_config;
    size_t m_max_ram_bytes;

    mutable std::mutex m_mutex;
    std::list<LruNode> m_lru;  // front = most recently used, back = least recently used
    std::unordered_map<EntryKey, std::list<LruNode>::iterator, EntryKeyHash> m_index;
    size_t m_resident_bytes = 0;
    uint64_t m_hits = 0;
    uint64_t m_misses = 0;
    uint64_t m_evictions = 0;
    uint64_t m_invalidations = 0;
};

}  // namespace NxCpu::Aot
