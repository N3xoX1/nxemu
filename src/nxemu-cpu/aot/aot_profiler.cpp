// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "aot_profiler.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace NxCpu::Aot {

CallTargets IndexCallTargets(const uint8_t* text, size_t bytes) {
    std::shared_ptr<std::vector<uint64_t>> bits = std::make_shared<std::vector<uint64_t>>((bytes / 4 + 63) / 64);
    for (size_t i = 0; i < bytes / 4; ++i) {
        uint32_t insn;
        std::memcpy(&insn, text + 4 * i, 4);
        if ((insn >> 26) != 0x25) continue;  // BL imm26
        const int32_t delta = static_cast<int32_t>(insn << 6) >> 6;
        const size_t target = i + delta;
        if (target < bytes / 4) (*bits)[target / 64] |= uint64_t{1} << (target % 64);
    }
    return bits;
}

HotFunctionProfiler::HotFunctionProfiler(uint32_t hot_threshold, size_t max_tracked, uint32_t chain_threshold)
    : m_hot_threshold(std::max<uint32_t>(1, hot_threshold)), m_chain_threshold(std::clamp(chain_threshold, 1u, m_hot_threshold)),
      m_shard_capacity(std::max<size_t>(1, max_tracked / kNumShards)) {}

// The cursor goes round the table. A cold PC it passes loses half its calls, so those called least leave first.
bool HotFunctionProfiler::Shard::EvictCold() {
    std::optional<uint64_t> last;
    for (size_t n = 0; n < kMaxProbes; ++n) {
        if (cursor >= map.bucket_count()) cursor = 0;
        const size_t bucket = cursor++;
        for (std::unordered_map<uint64_t, Entry>::local_iterator it = map.begin(bucket); it != map.end(bucket); ++it) {
            if (it->second.state != FuncState::Cold) continue;
            last = it->first;
            if (it->second.hits <= 1) {
                map.erase(*last);
                return true;
            }
            it->second.hits /= 2;
        }
    }
    return last && map.erase(*last) != 0;
}

bool HotFunctionProfiler::Shard::Fail(uint64_t pc, size_t capacity) {
    if (failed.contains(pc)) return false;
    if (failed.size() >= capacity) failed.erase(failed.begin());
    failed.insert(pc);
    return true;
}

void HotFunctionProfiler::RegisterModule(uint64_t base_addr, uint64_t size, const AotModuleKey& key, CallTargets targets) {
    if (size == 0) return;
    const uint64_t end = (base_addr > (std::numeric_limits<uint64_t>::max)() - size)
                             ? (std::numeric_limits<uint64_t>::max)()
                             : base_addr + size;
    std::lock_guard lock(m_mod_mutex);
    std::vector<RegisteredModule>::iterator it = std::remove_if(m_modules.begin(), m_modules.end(), [&](const RegisteredModule& m) {
        const uint64_t m_end = (m.base_addr > (std::numeric_limits<uint64_t>::max)() - m.size)
                                   ? (std::numeric_limits<uint64_t>::max)()
                                   : m.base_addr + m.size;
        return m.base_addr < end && base_addr < m_end;
    });
    m_modules.erase(it, m_modules.end());
    m_modules.push_back(RegisteredModule{base_addr, size, key, std::move(targets)});
    std::sort(m_modules.begin(), m_modules.end(),
              [](const RegisteredModule& a, const RegisteredModule& b) { return a.base_addr < b.base_addr; });
}

void HotFunctionProfiler::UnregisterModule(uint64_t base_addr) {
    std::lock_guard lock(m_mod_mutex);
    std::vector<RegisteredModule>::iterator it = std::remove_if(m_modules.begin(), m_modules.end(),
                             [&](const RegisteredModule& m) { return m.base_addr == base_addr; });
    m_modules.erase(it, m_modules.end());
}

std::optional<HotFunctionJob> HotFunctionProfiler::ResolveAddress(uint64_t guest_pc) const {
    std::lock_guard lock(m_mod_mutex);
    if (m_modules.empty()) return std::nullopt;
    std::vector<RegisteredModule>::const_iterator it = std::upper_bound(m_modules.begin(), m_modules.end(), guest_pc,
                               [](uint64_t pc, const RegisteredModule& m) { return pc < m.base_addr; });
    if (it == m_modules.begin()) return std::nullopt;
    --it;
    if (guest_pc >= it->base_addr && guest_pc - it->base_addr < it->size) {
        return HotFunctionJob{guest_pc, it->base_addr, guest_pc - it->base_addr, it->key, it->size, it->targets};
    }
    return std::nullopt;
}

std::vector<RegisteredModule> HotFunctionProfiler::Modules() const {
    std::lock_guard lock(m_mod_mutex);
    return m_modules;
}

std::optional<HotFunctionJob> HotFunctionProfiler::RecordCall(uint64_t guest_pc, bool from_compiled) {
    // A transfer from code already known to be hot merits earlier compilation.
    const uint32_t threshold = from_compiled ? m_chain_threshold : m_hot_threshold;
    m_calls_recorded.fetch_add(1, std::memory_order_relaxed);
    Shard& sh = m_shards[ShardIndex(guest_pc)];
    bool promoted = false;
    {
        std::lock_guard lock(sh.mutex);
        std::unordered_map<uint64_t, Entry>::iterator it = sh.map.find(guest_pc);
        if (it == sh.map.end()) {
            if (sh.failed.contains(guest_pc)) return std::nullopt;
            if (sh.map.size() >= m_shard_capacity && !sh.EvictCold()) return std::nullopt;
            Entry e{1, FuncState::Cold};
            if (e.hits >= threshold) {
                e.state = FuncState::Queued;
                promoted = true;
            }
            sh.map.emplace(guest_pc, e);
        } else {
            Entry& e = it->second;
            if (e.state != FuncState::Cold) {
                return std::nullopt;
            }
            if (++e.hits >= threshold) {
                e.state = FuncState::Queued;
                promoted = true;
            }
        }
    }
    if (!promoted) {
        return std::nullopt;
    }
    std::optional<HotFunctionJob> job = ResolveAddress(guest_pc);
    if (!job) {
        // Not inside a registered executable module; mark failed so we don't keep retrying.
        std::lock_guard lock(sh.mutex);
        if (sh.map.erase(guest_pc) != 0) sh.Fail(guest_pc, m_shard_capacity);
        return std::nullopt;
    }
    m_promoted.fetch_add(1, std::memory_order_relaxed);
    return job;
}

void HotFunctionProfiler::MarkCompiled(uint64_t guest_pc) {
    Shard& sh = m_shards[ShardIndex(guest_pc)];
    std::lock_guard lock(sh.mutex);
    sh.Forget(guest_pc);
    m_compiled.fetch_add(1, std::memory_order_relaxed);
}

void HotFunctionProfiler::Retry(uint64_t guest_pc) {
    Shard& sh = m_shards[ShardIndex(guest_pc)];
    std::lock_guard lock(sh.mutex);
    std::unordered_map<uint64_t, Entry>::iterator it = sh.map.find(guest_pc);
    if (it != sh.map.end() && it->second.state == FuncState::Queued)
        it->second = Entry{m_hot_threshold - 1, FuncState::Cold};
}

void HotFunctionProfiler::Forget(uint64_t guest_pc) {
    Shard& sh = m_shards[ShardIndex(guest_pc)];
    std::lock_guard lock(sh.mutex);
    sh.Forget(guest_pc);
}

void HotFunctionProfiler::MarkFailed(uint64_t guest_pc) {
    Shard& sh = m_shards[ShardIndex(guest_pc)];
    std::lock_guard lock(sh.mutex);
    sh.map.erase(guest_pc);
    if (sh.Fail(guest_pc, m_shard_capacity)) m_failed.fetch_add(1, std::memory_order_relaxed);
}

size_t HotFunctionProfiler::InvalidateRange(uint64_t guest_addr, uint64_t size) {
    if (size == 0) return 0;
    const uint64_t end = (guest_addr > (std::numeric_limits<uint64_t>::max)() - size)
                             ? (std::numeric_limits<uint64_t>::max)()
                             : guest_addr + size;
    size_t removed = 0;
    // Small ranges (e.g. 64-byte IC IVAU cache-line invalidations) only touch a handful of
    // 4-byte aligned A64 PCs: probe those PCs directly instead of scanning every shard map.
    if (size <= 1024) {
        const uint64_t first_pc = (guest_addr + 3ull) & ~3ull;
        uint64_t shard_mask = 0;
        for (uint64_t pc = first_pc; pc < end; pc += 4) {
            shard_mask |= uint64_t{1} << ShardIndex(pc);
            if (pc > (std::numeric_limits<uint64_t>::max)() - 4) break;
        }
        for (size_t s = 0; s < kNumShards; ++s) {
            if ((shard_mask & (uint64_t{1} << s)) == 0) continue;
            Shard& sh = m_shards[s];
            std::lock_guard lock(sh.mutex);
            for (uint64_t pc = first_pc; pc < end; pc += 4) {
                if (ShardIndex(pc) == s) removed += sh.Forget(pc);
                if (pc > (std::numeric_limits<uint64_t>::max)() - 4) break;
            }
        }
        return removed;
    }
    for (Shard& sh : m_shards) {
        std::lock_guard lock(sh.mutex);
        removed += std::erase_if(sh.map, [&](const auto& e) { return e.first >= guest_addr && e.first < end; });
        removed += std::erase_if(sh.failed, [&](uint64_t pc) { return pc >= guest_addr && pc < end; });
    }
    return removed;
}

void HotFunctionProfiler::ResetTracking() {
    for (Shard& sh : m_shards) {
        std::lock_guard lock(sh.mutex);
        sh.map.clear();
        sh.failed.clear();
        sh.cursor = 0;
    }
    m_calls_recorded.store(0, std::memory_order_relaxed);
    m_promoted.store(0, std::memory_order_relaxed);
    m_compiled.store(0, std::memory_order_relaxed);
    m_failed.store(0, std::memory_order_relaxed);
}

void HotFunctionProfiler::Clear() {
    {
        std::lock_guard lock(m_mod_mutex);
        m_modules.clear();
    }
    ResetTracking();
}

ProfilerStats HotFunctionProfiler::GetStats() const {
    uint64_t tracked = 0;
    for (const Shard& sh : m_shards) {
        std::lock_guard lock(sh.mutex);
        tracked += sh.map.size();
    }
    return ProfilerStats{
        m_calls_recorded.load(std::memory_order_relaxed),
        tracked,
        m_promoted.load(std::memory_order_relaxed),
        m_compiled.load(std::memory_order_relaxed),
        m_failed.load(std::memory_order_relaxed),
    };
}

}  // namespace NxCpu::Aot
