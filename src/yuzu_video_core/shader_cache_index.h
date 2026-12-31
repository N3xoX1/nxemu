// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cassert>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include <cstdint>
#include "yuzu_video_core/address_types.h"

namespace VideoCommon {

struct ShaderInfo {
    uint64_t unique_hash{};
    size_t size_bytes{};
    std::shared_ptr<const std::vector<uint64_t>> code;
    // Vertex B keeps the declared attribute types. Other stages mask nothing.
    uint64_t vertex_input_type_mask{~0ULL};
    bool writes_memory{};
};

// ShaderCache holds lookup_mutex for Find, invalidation_mutex for Invalidate
// and HasPending, and both for Insert and RemovePending. Rehashing a node-based
// unordered_map preserves the pointers held by page lists and shader stages.
class ShaderCacheIndex {
    static constexpr unsigned PageBits = 14;

    struct Entry {
        DAddr start{};
        std::shared_ptr<const ShaderInfo> info;

        DAddr End() const noexcept {
            return start + info->size_bytes;
        }
    };

public:
    const ShaderInfo* Find(DAddr addr) const {
        const std::unordered_map<DAddr, Entry>::const_iterator it = shaders.find(addr);
        return it == shaders.end() ? nullptr : it->second.info.get();
    }

    // Taken under the lookup lock. The draw shares the shader, which stays valid
    // even after an invalidation removes its address from the index.
    std::shared_ptr<const ShaderInfo> Snapshot(DAddr addr) const {
        const std::unordered_map<DAddr, Entry>::const_iterator it = shaders.find(addr);
        return it == shaders.end() ? nullptr : it->second.info;
    }

    std::pair<const ShaderInfo*, bool> Insert(DAddr addr, ShaderInfo info) {
        const auto [it, inserted] = shaders.try_emplace(addr);
        Entry& entry = it->second;
        if (inserted) {
            entry.start = addr;
            entry.info = std::make_shared<const ShaderInfo>(std::move(info));
        }
        if (inserted && entry.info->size_bytes != 0) {
            for (uint64_t page = addr >> PageBits; page <= (entry.End() - 1) >> PageBits; ++page) {
                pages[page].push_back(&entry);
            }
        }
        return {entry.info.get(), inserted};
    }

    template <class Unmark>
    void Invalidate(DAddr addr, size_t size, Unmark unmark) {
        if (!size) {
            return;
        }
        const DAddr end = addr + size;
        for (uint64_t page = addr >> PageBits; page <= (end - 1) >> PageBits; ++page) {
            const std::unordered_map<uint64_t, std::vector<const Entry*>>::iterator it = pages.find(page);
            if (it == pages.end()) {
                continue;
            }
            std::vector<const Entry*>& entries = it->second;
            for (size_t i = 0; i < entries.size();) {
                const Entry* entry = entries[i];
                if (addr >= entry->End() || entry->start >= end) {
                    ++i;
                    continue;
                }
                // Detach from every page now. Even overlapping invalidations
                // can only unmark and enqueue this shader once before sync.
                pending.push_back(entry->start);
                unmark(entry->start, entry->info->size_bytes);
                for (uint64_t p = entry->start >> PageBits; p <= (entry->End() - 1) >> PageBits; ++p) {
                    if (p == page) {
                        continue;
                    }
                    std::vector<const Entry*>& others = pages.at(p);
                    const std::vector<const Entry*>::iterator pos = std::find(others.begin(), others.end(), entry);
                    assert(pos != others.end());
                    *pos = others.back();
                    others.pop_back();
                    if (others.empty()) pages.erase(p);
                }
                entries[i] = entries.back();
                entries.pop_back();
            }
            if (entries.empty()) pages.erase(it);
        }
    }

    bool HasPending() const noexcept {
        return !pending.empty();
    }

    // Returns the removed shaders, for the caller to free outside its lock.
    std::vector<std::shared_ptr<const ShaderInfo>> RemovePending() {
        std::vector<std::shared_ptr<const ShaderInfo>> removed;
        removed.reserve(pending.size());
        for (const DAddr addr : pending) {
            const std::unordered_map<DAddr, Entry>::iterator it = shaders.find(addr);
            assert(it != shaders.end());
            removed.push_back(std::move(it->second.info));
            shaders.erase(it);
        }
        pending.clear();
        return removed;
    }

private:
    std::unordered_map<DAddr, Entry> shaders;
    std::unordered_map<uint64_t, std::vector<const Entry*>> pages;
    std::vector<DAddr> pending;
};

} // namespace VideoCommon
