// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "common/literals.h"

namespace VideoCommon {

using namespace Common::Literals;

/// Levels of video memory use at which the caches free more and more. The buffer cache, the
/// texture cache and the pipelines built ahead of time all read them from here, so that they
/// agree on what "nearly full" means.
struct MemoryBudget {
    /// The least a cache keeps for itself, whatever the size of the device
    struct Floor {
        int64_t expected;
        int64_t critical;
    };

    /// Part of the budget the levels are taken from
    static constexpr int64_t Target = 4_GiB;

    uint64_t minimum;   ///< Below this nothing is evicted
    uint64_t expected;  ///< From here, what was not used lately goes, written back if needed
    uint64_t critical;  ///< From here, even what is costly to load goes
    uint64_t emergency; ///< From here, nothing is kept for being costly to load

    [[nodiscard]] static constexpr MemoryBudget From(uint64_t device_memory, Floor floor) noexcept {
        const int64_t budget = static_cast<int64_t>(device_memory);
        const int64_t target = std::min(budget, Target);
        const int64_t expected = std::min(budget - 6 * target / 10, budget - int64_t{1_GiB});
        const int64_t critical = std::min(budget - Vacancy(budget), budget - int64_t{512_MiB});
        MemoryBudget levels{};
        levels.minimum = static_cast<uint64_t>((budget - target) / 2);
        levels.expected = static_cast<uint64_t>(std::max(expected, floor.expected));
        levels.critical = static_cast<uint64_t>(std::max(critical, floor.critical));
        levels.emergency = std::max(
            levels.critical,
            static_cast<uint64_t>(std::max<int64_t>(budget - int64_t{256_MiB}, 0)));
        return levels;
    }

    /// Single working-set cap for devices whose memory budget comes from a recommended working set
    /// (Metal). Keeping one rule ensures buffer cache, texture cache and background pipeline
    /// warmup share the same limit and unified memory is not counted twice.
    [[nodiscard]] static constexpr uint64_t UnifiedDeviceLimit(uint64_t working_set,
                                                               uint64_t resolution_scale,
                                                               bool aggressive,
                                                               bool unified) noexcept {
        const uint64_t scale = std::max<uint64_t>(1, resolution_scale);
        const uint64_t mode_cap = aggressive ? (8_GiB + scale * 1_GiB)
                                             : (3_GiB + 512_MiB + scale * 1_GiB);
        const uint64_t cap = unified ? std::min(working_set / 2, mode_cap) : mode_cap;
        return std::min(working_set, std::max<uint64_t>(cap, 2_GiB));
    }

    /// Work done ahead of time stops here, a little before the caches evict what is in use
    [[nodiscard]] static constexpr bool HoldsBackSpeculation(uint64_t usage,
                                                             uint64_t device_memory) noexcept {
        if (device_memory == 0) {
            return false; // Unknown
        }
        const int64_t budget = static_cast<int64_t>(device_memory);
        const int64_t margin = std::min<int64_t>(budget / 16, 256_MiB);
        return static_cast<int64_t>(usage) >= budget - Vacancy(budget) - margin;
    }

private:
    [[nodiscard]] static constexpr int64_t Vacancy(int64_t budget) noexcept {
        return 2 * std::min(budget, Target) / 10;
    }
};

/// Single accounting of video memory used, shared by the texture cache, the buffer cache and
/// background pipeline warmup.
///
/// Rule:
/// - When the host driver reports memory usage (VK_EXT_memory_budget or Metal
///   currentAllocatedSize), that total is the single source of truth: it already counts buffers,
///   textures and pipelines once, and on shared-memory chips never double-counts RAM and VRAM.
///   Within a frame, deferred eviction bytes freed by the texture cache are kept pending until the
///   next frame's driver sample so the buffer cache and warmup see the updated figure right away.
/// - When the host driver cannot report usage, usage is the sum of tracked texture bytes and
///   tracked buffer bytes, each counted once.
class MemoryUsageAccount {
public:
    void Configure(uint64_t device_limit_bytes, bool driver_reports) noexcept {
        device_limit.store(device_limit_bytes, std::memory_order_relaxed);
        driver_reports_usage.store(driver_reports, std::memory_order_relaxed);
        driver_usage.store(0, std::memory_order_relaxed);
        pending_evicted_bytes.store(0, std::memory_order_relaxed);
        texture_bytes.store(0, std::memory_order_relaxed);
        buffer_bytes.store(0, std::memory_order_relaxed);
    }

    [[nodiscard]] uint64_t DeviceLimit() const noexcept {
        return device_limit.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool DriverReportsUsage() const noexcept {
        return driver_reports_usage.load(std::memory_order_relaxed);
    }

    [[nodiscard]] uint64_t RawDriverUsage() const noexcept {
        return driver_usage.load(std::memory_order_relaxed);
    }

    /// Starts a new frame's driver measurement after retired resources have been reclaimed.
    uint64_t BeginFrameDriverUsage(uint64_t driver_usage_bytes) noexcept {
        driver_usage.store(driver_usage_bytes, std::memory_order_relaxed);
        pending_evicted_bytes.store(0, std::memory_order_relaxed);
        return driver_usage_bytes;
    }

    /// Updates the raw driver total while preserving same-frame deferred eviction credits.
    uint64_t RecordDriverUsage(uint64_t driver_usage_bytes) noexcept {
        driver_usage.store(driver_usage_bytes, std::memory_order_relaxed);
        const uint64_t pending = pending_evicted_bytes.load(std::memory_order_relaxed);
        return driver_usage_bytes > pending ? driver_usage_bytes - pending : 0;
    }

    /// Reconciles an eviction pass with a fresh driver sample so immediate frees are not
    /// subtracted twice while deferred frees remain visible to consumers running later this frame.
    uint64_t FinishEvictionPass(uint64_t driver_before, uint64_t driver_after,
                                uint64_t evicted_bytes) noexcept {
        const uint64_t driver_drop = driver_before > driver_after ? driver_before - driver_after : 0;
        const uint64_t still_pending =
            evicted_bytes > driver_drop ? evicted_bytes - driver_drop : 0;
        driver_usage.store(driver_after, std::memory_order_relaxed);
        const uint64_t pending =
            pending_evicted_bytes.fetch_add(still_pending, std::memory_order_relaxed) +
            still_pending;
        return driver_after > pending ? driver_after - pending : 0;
    }

    uint64_t SetTextureBytes(uint64_t bytes) noexcept {
        texture_bytes.store(bytes, std::memory_order_relaxed);
        return CurrentUsage();
    }

    uint64_t SetBufferBytes(uint64_t bytes) noexcept {
        buffer_bytes.store(bytes, std::memory_order_relaxed);
        return CurrentUsage();
    }

    [[nodiscard]] uint64_t CurrentUsage() const noexcept {
        if (driver_reports_usage.load(std::memory_order_relaxed)) {
            const uint64_t raw = driver_usage.load(std::memory_order_relaxed);
            const uint64_t pending = pending_evicted_bytes.load(std::memory_order_relaxed);
            return raw > pending ? raw - pending : 0;
        }
        return texture_bytes.load(std::memory_order_relaxed) +
               buffer_bytes.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool HoldsBackSpeculation() const noexcept {
        return MemoryBudget::HoldsBackSpeculation(CurrentUsage(), DeviceLimit());
    }

private:
    std::atomic<uint64_t> device_limit{0};
    std::atomic<bool> driver_reports_usage{false};
    std::atomic<uint64_t> driver_usage{0};
    std::atomic<uint64_t> pending_evicted_bytes{0};
    std::atomic<uint64_t> texture_bytes{0};
    std::atomic<uint64_t> buffer_bytes{0};
};

/// Counts GC evictions that are followed by a re-upload of the same guest region.
/// Allocates lazily on the first eviction so cache hits and non-evicting runs pay nothing.
class EvictionReuploadCounter {
public:
    static constexpr size_t RingCapacity = 1024;

    struct Stats {
        uint64_t evictions{};
        uint64_t evicted_bytes{};
        uint64_t reuploads{};
        uint64_t reuploaded_bytes{};
    };

    [[nodiscard]] bool HasEvictions() const noexcept {
        return active_entries != 0;
    }

    void RecordEviction(uint64_t addr, uint64_t size) noexcept {
        if (size == 0) {
            return;
        }
        ++stats.evictions;
        stats.evicted_bytes += size;
        if (ring.empty()) {
            ring.resize(RingCapacity);
        }
        Entry& slot = ring[next_slot];
        if (slot.size == 0) {
            ++active_entries;
        }
        slot.addr = addr;
        slot.size = size;
        next_slot = (next_slot + 1) % RingCapacity;
    }

    bool NoteExactUpload(uint64_t addr, uint64_t size) noexcept {
        if (active_entries == 0 || size == 0) {
            return false;
        }
        for (Entry& entry : ring) {
            if (entry.size == size && entry.addr == addr) {
                entry.size = 0;
                --active_entries;
                ++stats.reuploads;
                stats.reuploaded_bytes += size;
                return true;
            }
        }
        return false;
    }

    bool NoteRangeUpload(uint64_t addr, uint64_t size) noexcept {
        if (active_entries == 0 || size == 0) {
            return false;
        }
        const uint64_t end = addr + size;
        bool matched = false;
        for (Entry& entry : ring) {
            if (entry.size == 0) {
                continue;
            }
            const uint64_t entry_end = entry.addr + entry.size;
            if (entry.addr < end && addr < entry_end) {
                entry.size = 0;
                --active_entries;
                matched = true;
            }
        }
        if (matched) {
            ++stats.reuploads;
            stats.reuploaded_bytes += size;
        }
        return matched;
    }

    [[nodiscard]] Stats GetStats() const noexcept {
        return stats;
    }

    void Reset() noexcept {
        stats = {};
        ring.clear();
        next_slot = 0;
        active_entries = 0;
    }

private:
    struct Entry {
        uint64_t addr{};
        uint64_t size{};
    };

    Stats stats{};
    std::vector<Entry> ring;
    size_t next_slot{};
    size_t active_entries{};
};

} // namespace VideoCommon
