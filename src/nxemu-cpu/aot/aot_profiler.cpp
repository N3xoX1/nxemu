// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "aot_profiler.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace NxCpu::Aot {

CallTargets IndexCallTargets(const uint8_t* text, size_t bytes) {
    auto bits = std::make_shared<std::vector<uint64_t>>((bytes / 4 + 63) / 64);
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

HotFunctionProfiler::HotFunctionProfiler(uint32_t hot_threshold, size_t max_tracked, uint32_t chain_threshold,
                                         uint32_t late_threshold)
    : m_hot_threshold(std::max<uint32_t>(1, hot_threshold)), m_chain_threshold(std::clamp(chain_threshold, 1u, m_hot_threshold)), m_max_tracked(max_tracked),
      m_late_threshold(late_threshold ? std::max(late_threshold, m_hot_threshold) : 0) {}

// A long load can saturate the profile before gameplay starts. Count repeated
// misses in a bounded filter and replace only a less popular cold PC. Never
// evict a queued, failed or published translation. Limit work per admission.
bool HotFunctionProfiler::Shard::AdmitLate(uint64_t pc, uint32_t threshold) {
    auto& candidate = candidates[((pc >> 2) * 0x9E3779B97F4A7C15ull >> 53) & 31];
    if (candidate.pc != pc) candidate = {pc, 0};
    if (++candidate.hits < threshold) return false;
    candidate = {};
    for (size_t n = 0; n < 16; ++n) {
        if (cursor >= map.bucket_count()) cursor = 0;
        const auto bucket = cursor++;
        const auto it = map.begin(bucket);
        if (it == map.end(bucket) || it->second.state != FuncState::Cold || it->second.hits >= threshold)
            continue;
        const auto victim = it->first;
        map.erase(victim);
        return true;
    }
    return false;
}

void HotFunctionProfiler::RegisterModule(uint64_t base_addr, uint64_t size, const AotModuleKey& key, CallTargets targets) {
    if (size == 0) return;
    const uint64_t end = (base_addr > (std::numeric_limits<uint64_t>::max)() - size)
                             ? (std::numeric_limits<uint64_t>::max)()
                             : base_addr + size;
    std::lock_guard lock(m_mod_mutex);
    auto it = std::remove_if(m_modules.begin(), m_modules.end(), [&](const RegisteredModule& m) {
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

bool HotFunctionProfiler::OverlapsModule(uint64_t address, uint64_t size) const {
    if (!size) return false;
    std::lock_guard lock(m_mod_mutex);
    return std::any_of(m_modules.begin(), m_modules.end(), [&](const RegisteredModule& m) {
        return address >= m.base_addr ? address - m.base_addr < m.size : m.base_addr - address < size;
    });
}

void HotFunctionProfiler::UnregisterModule(uint64_t base_addr) {
    std::lock_guard lock(m_mod_mutex);
    auto it = std::remove_if(m_modules.begin(), m_modules.end(),
                             [&](const RegisteredModule& m) { return m.base_addr == base_addr; });
    m_modules.erase(it, m_modules.end());
}

std::optional<HotFunctionJob> HotFunctionProfiler::ResolveAddress(uint64_t guest_pc) const {
    std::lock_guard lock(m_mod_mutex);
    if (m_modules.empty()) return std::nullopt;
    auto it = std::upper_bound(m_modules.begin(), m_modules.end(), guest_pc,
                               [](uint64_t pc, const RegisteredModule& m) { return pc < m.base_addr; });
    if (it == m_modules.begin()) return std::nullopt;
    --it;
    if (guest_pc >= it->base_addr && guest_pc - it->base_addr < it->size) {
        return HotFunctionJob{guest_pc, it->base_addr, guest_pc - it->base_addr, it->key, it->size, it->targets};
    }
    return std::nullopt;
}

std::optional<HotFunctionJob> HotFunctionProfiler::RecordCall(uint64_t guest_pc, bool from_compiled) {
    // A transfer from code already known to be hot merits earlier compilation.
    const auto threshold = from_compiled ? m_chain_threshold : m_hot_threshold;
    m_calls_recorded.fetch_add(1, std::memory_order_relaxed);
    Shard& sh = m_shards[ShardIndex(guest_pc)];
    bool promoted = false;
    {
        std::lock_guard lock(sh.mutex);
        auto it = sh.map.find(guest_pc);
        if (it == sh.map.end()) {
            Entry e{1, FuncState::Cold};
            const auto capacity = m_max_tracked / kNumShards;
            if (sh.map.size() >= capacity) {
                if (!m_late_threshold || !capacity || sh.map.size() > capacity ||
                    !sh.AdmitLate(guest_pc, m_late_threshold)) return std::nullopt;
                e.hits = m_late_threshold;
            }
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
    auto job = ResolveAddress(guest_pc);
    if (!job) {
        // Not inside a registered executable module; mark failed so we don't keep retrying.
        std::lock_guard lock(sh.mutex);
        if (auto it = sh.map.find(guest_pc); it != sh.map.end()) {
            it->second.state = FuncState::Failed;
        }
        return std::nullopt;
    }
    m_promoted.fetch_add(1, std::memory_order_relaxed);
    return job;
}

void HotFunctionProfiler::MarkCompiled(uint64_t guest_pc) {
    Shard& sh = m_shards[ShardIndex(guest_pc)];
    std::lock_guard lock(sh.mutex);
    Entry& e = sh.map[guest_pc];
    if (e.state != FuncState::Compiled) {
        e.state = FuncState::Compiled;
        m_compiled.fetch_add(1, std::memory_order_relaxed);
    }
}

void HotFunctionProfiler::Retry(uint64_t guest_pc) {
    Shard& sh = m_shards[ShardIndex(guest_pc)];
    std::lock_guard lock(sh.mutex);
    auto it = sh.map.find(guest_pc);
    if (it != sh.map.end() && it->second.state == FuncState::Queued)
        it->second = Entry{m_hot_threshold - 1, FuncState::Cold};
}

void HotFunctionProfiler::Forget(uint64_t guest_pc) {
    Shard& sh = m_shards[ShardIndex(guest_pc)];
    std::lock_guard lock(sh.mutex);
    sh.map.erase(guest_pc);
}

void HotFunctionProfiler::MarkFailed(uint64_t guest_pc) {
    Shard& sh = m_shards[ShardIndex(guest_pc)];
    std::lock_guard lock(sh.mutex);
    Entry& e = sh.map[guest_pc];
    if (e.state != FuncState::Failed) {
        e.state = FuncState::Failed;
        m_failed.fetch_add(1, std::memory_order_relaxed);
    }
}

size_t HotFunctionProfiler::InvalidateRange(uint64_t guest_addr, uint64_t size) {
    if (size == 0) return 0;
    const uint64_t end = (guest_addr > (std::numeric_limits<uint64_t>::max)() - size)
                             ? (std::numeric_limits<uint64_t>::max)()
                             : guest_addr + size;
    size_t removed = 0;
    for (Shard& sh : m_shards) {
        std::lock_guard lock(sh.mutex);
        for (auto& c : sh.candidates) {
            if (c.pc >= guest_addr && c.pc < end) c = {};
        }
        for (auto it = sh.map.begin(); it != sh.map.end();) {
            if (it->first >= guest_addr && it->first < end) {
                it = sh.map.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
    }
    return removed;
}

void HotFunctionProfiler::ResetTracking() {
    for (Shard& sh : m_shards) {
        std::lock_guard lock(sh.mutex);
        sh.map.clear();
        sh.candidates = {};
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
