// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <utility>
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

    /// Evicting what the GPU wrote needs a copy, and only the last level is worth stopping the GPU
    /// thread for it: below, the copy waits for its turn in the queue. One that does not fit in the
    /// queue has no such turn, so it stops the thread one level earlier.
    [[nodiscard]] constexpr bool MayWaitForReadback(uint64_t usage,
                                                    bool fits_in_queue) const noexcept {
        return usage >= (fits_in_queue ? emergency : critical);
    }

    /// Cap for a card with its own memory. A large card gives the caches half of what it has free
    /// for us: a fixed cap made them evict, then upload again, with most of the card empty.
    [[nodiscard]] static constexpr uint64_t DiscreteDeviceLimit(uint64_t device_memory,
                                                                uint64_t resolution_scale,
                                                                bool aggressive) noexcept {
        const uint64_t available = device_memory - std::min<uint64_t>(device_memory / 8, 1_GiB);
        if (aggressive) {
            return available;
        }
        const uint64_t cap = 6_GiB + 1_GiB * resolution_scale;
        return std::min(available, std::max(cap, available / 2));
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

    /// A game can fill its budget for a whole session, and a pipeline takes little of it. So one
    /// build still goes in after this long: the warmup slows down, but always ends.
    static constexpr std::chrono::milliseconds SpeculationMaxWait{2000};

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
///   What was evicted stays in that total until the GPU is done with it. The caches leave it out,
///   or they would evict again for the same excess on each of these frames.
/// - When the host driver cannot report usage, usage is the sum of tracked texture bytes and
///   tracked buffer bytes, each counted once.
class MemoryUsageAccount {
public:
    void Configure(uint64_t device_limit_bytes, bool driver_reports) noexcept {
        device_limit.store(device_limit_bytes, std::memory_order_relaxed);
        driver_reports_usage.store(driver_reports, std::memory_order_relaxed);
        driver_usage.store(0, std::memory_order_relaxed);
        pending_evicted_bytes.store(0, std::memory_order_relaxed);
        evicted_by_frame = {};
        texture_bytes.store(0, std::memory_order_relaxed);
        buffer_bytes.store(0, std::memory_order_relaxed);
    }

    /// The limit moved: other programs took or gave back memory
    void SetDeviceLimit(uint64_t bytes) noexcept {
        device_limit.store(bytes, std::memory_order_relaxed);
    }

    [[nodiscard]] uint64_t DeviceLimit() const noexcept {
        return device_limit.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool DriverReportsUsage() const noexcept {
        return driver_reports_usage.load(std::memory_order_relaxed);
    }

    // The driver total is only recorded on the GPU thread

    /// Starts a frame, once the retired resources the GPU is done with were freed.
    uint64_t BeginFrameDriverUsage(uint64_t driver_usage_bytes) noexcept {
        RecordDriverUsage(driver_usage_bytes);
        // Allocations can hide a drop of the total: a credit does not outlive its resources
        frame = (frame + 1) % MaxPendingFrames;
        TakeCredit(evicted_by_frame[frame], evicted_by_frame[frame]);
        return CurrentUsage();
    }

    /// Updates the driver total. A drop means that evicted resources were freed.
    uint64_t RecordDriverUsage(uint64_t driver_usage_bytes) noexcept {
        const uint64_t previous =
            driver_usage.exchange(driver_usage_bytes, std::memory_order_relaxed);
        SettleOldest(previous > driver_usage_bytes ? previous - driver_usage_bytes : 0);
        return CurrentUsage();
    }

    /// Takes in an eviction pass, with the driver total after it. Part of what it evicted can be
    /// free already, the rest comes later.
    uint64_t FinishEvictionPass(uint64_t driver_after, uint64_t evicted_bytes) noexcept {
        const uint64_t before = driver_usage.exchange(driver_after, std::memory_order_relaxed);
        const uint64_t drop = before > driver_after ? before - driver_after : 0;
        const uint64_t freed = std::min(drop, evicted_bytes);
        SettleOldest(drop - freed);
        evicted_by_frame[frame] += evicted_bytes - freed;
        pending_evicted_bytes.fetch_add(evicted_bytes - freed, std::memory_order_relaxed);
        return CurrentUsage();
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

    /// The same for a driver total just read. Any thread: it is not recorded, and what the GPU
    /// still holds counts.
    [[nodiscard]] bool HoldsBackSpeculation(uint64_t driver_usage_bytes) const noexcept {
        return MemoryBudget::HoldsBackSpeculation(driver_usage_bytes, DeviceLimit());
    }

private:
    /// Frames a retired resource can wait for the GPU, as in the destruction queues
    static constexpr size_t MaxPendingFrames = 8;

    void TakeCredit(uint64_t& credit, uint64_t bytes) noexcept {
        credit -= bytes;
        pending_evicted_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    }

    void SettleOldest(uint64_t freed_bytes) noexcept {
        for (size_t age = MaxPendingFrames; age-- > 0 && freed_bytes != 0;) {
            uint64_t& credit = evicted_by_frame[(frame + MaxPendingFrames - age) % MaxPendingFrames];
            const uint64_t bytes = std::min(credit, freed_bytes);
            TakeCredit(credit, bytes);
            freed_bytes -= bytes;
        }
    }

    std::atomic<uint64_t> device_limit{0};
    std::atomic<bool> driver_reports_usage{false};
    std::atomic<uint64_t> driver_usage{0};
    std::atomic<uint64_t> pending_evicted_bytes{0};
    std::atomic<uint64_t> texture_bytes{0};
    std::atomic<uint64_t> buffer_bytes{0};
    std::array<uint64_t, MaxPendingFrames> evicted_by_frame{};
    size_t frame{0};
};

/// The system asked for memory back: a cache frees what was not used in the last frames.
class MemoryTrim {
public:
    /// Starting again takes in what went unused since.
    void Start(uint64_t frame_tick) noexcept {
        if (frame_tick <= RecentFrames) {
            return;
        }
        last_tick = frame_tick - RecentFrames;
        passes_left = MaxPasses;
        idle_passes = 0;
    }

    [[nodiscard]] bool IsActive() const noexcept {
        return passes_left != 0;
    }

    /// What was last used at this tick or before goes
    [[nodiscard]] uint64_t LastTick() const noexcept {
        return last_tick;
    }

    void AddBytes(uint64_t bytes) noexcept {
        trimmed_bytes += bytes;
    }

    /// Ends the pass of a frame. An idle one found nothing left to free. Returns true once the
    /// trim is over: a pass can start in the middle of the list, so it takes two idle ones.
    [[nodiscard]] bool EndPass(bool is_idle) noexcept {
        idle_passes = is_idle ? idle_passes + 1 : 0;
        --passes_left;
        return passes_left == 0 || idle_passes == 2;
    }

    /// Returns the bytes freed since the start
    uint64_t Stop() noexcept {
        passes_left = 0;
        return std::exchange(trimmed_bytes, 0);
    }

private:
    static constexpr uint64_t RecentFrames = 10;
    /// Something the caches can not free must not keep them busy
    static constexpr uint32_t MaxPasses = 600;

    uint64_t last_tick{0};
    uint64_t trimmed_bytes{0};
    uint32_t passes_left{0};
    uint32_t idle_passes{0};
};

/// NXEMU_MEMORY_PROFILE=1 logs what the caches hold, evict and load again.
[[nodiscard]] inline bool IsMemoryProfileEnabled() noexcept {
    static const bool enabled = [] {
        const char* const value = std::getenv("NXEMU_MEMORY_PROFILE");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

/// Counts GC evictions that are followed by a re-upload of the same guest region. Each upload
/// looks for its eviction, so the caches only record evictions for the memory profile.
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
