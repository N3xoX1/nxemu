// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "common/alignment.h"
#include "common/asserts.h"
#include "module_common/log.h"
#include "yuzu_video_core/memory_budget.h"
#include <cstdint>

namespace VideoCommon {

/// For pools only one thread uses.
struct NullMutex {
    void lock() noexcept {}
    void unlock() noexcept {}
};

/// Host visible buffers that move data between guest memory and GPU resources: a ring for small
/// uploads, and power of two buckets for the rest. Decides what is reused, when it is freed and
/// how much is held. The backend only allocates and frees.
///
/// Traits:
///   Buffer, Ref, Usage, Scheduler, Mutex
///   TICK_MARGIN          submissions that may start between a request and the recording of the
///                        commands that use it
///   IDLE_FRAMES          frames a free buffer stays cached without being requested
///   LARGE_IDLE_FRAMES    same, for buffers above LARGE_BUFFER_BYTES
///   MAX_FREES_PER_FRAME
///
/// Backend, given as Derived:
///   Buffer Allocate(size_t bytes, Usage, std::span<uint8_t>& mapped)   empty when out of memory
///   void OnFree(Buffer&)                                          before the buffer is destroyed
///   Ref MakeRef(const Buffer&, size_t offset, std::span<uint8_t>, Usage, uint32_t log2_level, uint64_t index)
///   void ThrowOutOfMemory(size_t bytes, Usage)
///   bool SharesSystemMemory()                                     only for IsOverBudget
template <typename Derived, typename Traits>
class StagingBufferPool {
public:
    using Buffer = typename Traits::Buffer;
    using Ref = typename Traits::Ref;
    using Usage = typename Traits::Usage;
    using Scheduler = typename Traits::Scheduler;
    using Mutex = typename Traits::Mutex;

    /// Number of independently fenced regions the stream buffer is split into.
    static constexpr size_t NUM_SYNCS = 16;

    StagingBufferPool(const StagingBufferPool&) = delete;
    StagingBufferPool& operator=(const StagingBufferPool&) = delete;

    /// Borrows at least size bytes. A deferred buffer must be given back with FreeDeferred or
    /// FreeCompleted, the others come back by themselves once the GPU is done with them.
    [[nodiscard]] Ref Request(size_t size, Usage usage, bool deferred = false);

    /// Frees a deferred buffer that commands up to the current tick may still use.
    void FreeDeferred(const Ref& ref);

    /// Frees a deferred buffer for immediate reuse. The GPU must have completed every command
    /// that uses it, and the CPU must be done reading it.
    void FreeCompleted(const Ref& ref);

    void TickFrame();

    /// Waits for the GPU and frees every buffer it is done with (out of memory).
    void ReleaseMemory();

    /// Waits for the GPU in the middle of a draw: the buffers it was handed stay its own.
    void FinishMidDraw();

    /// Android ends the process before an allocation fails when the GPU shares system memory.
    [[nodiscard]] bool IsOverBudget() const;

    /// Every command that uses a handed out buffer must be recorded.
    void SubmitAndRelease();

protected:
    /// The stream buffer must stay valid and mapped for as long as the pool.
    explicit StagingBufferPool(Scheduler& scheduler_) : scheduler{scheduler_} {}
    ~StagingBufferPool() = default;

    void SetStreamBuffer(Buffer&& buffer, std::span<uint8_t> mapped, size_t size) {
        stream_buffer = std::move(buffer);
        stream_pointer = mapped;
        stream_buffer_size = size;
        region_size = size / NUM_SYNCS;
    }

    [[nodiscard]] const Buffer& GetStream() const noexcept {
        return stream_buffer;
    }

private:
    struct Entry {
        Buffer buffer;
        std::span<uint8_t> mapped_span;
        Usage usage;
        uint32_t log2_level;
        uint64_t index;
        uint64_t tick;
        uint64_t frame;
        bool deferred;
    };

    struct Level {
        std::vector<Entry> entries;
        /// Entries before this index were in use while the GPU had completed scan_tick
        size_t scan_index = 0;
        uint64_t scan_tick = 0;
    };

    /// Maximum alignment a consumer of the stream buffer needs, on every backend
    static constexpr size_t STREAM_ALIGNMENT = 256;
    /// Oversized temporary buffers should not stay resident as long as the small buffers that are
    /// routinely reused every few frames.
    static constexpr size_t LARGE_BUFFER_BYTES = size_t{64} << 20;
    static constexpr size_t MAX_SUBMISSION_BYTES = size_t{128} << 20;
    static constexpr size_t MAX_HELD_BYTES = size_t{256} << 20;

    static constexpr size_t NUM_LEVELS = sizeof(size_t) * CHAR_BIT;
    using Cache = std::array<Level, NUM_LEVELS>;

    [[nodiscard]] Derived& Backend() noexcept {
        return static_cast<Derived&>(*this);
    }
    [[nodiscard]] const Derived& Backend() const noexcept {
        return static_cast<const Derived&>(*this);
    }

    /// Last submission that may use a buffer handed out now
    [[nodiscard]] uint64_t HandOutTick() const noexcept {
        return scheduler.CurrentTick() + Traits::TICK_MARGIN;
    }

    [[nodiscard]] bool IsIdle(const Entry& entry) const noexcept {
        return !entry.deferred && scheduler.IsFree(entry.tick);
    }

    [[nodiscard]] size_t Region(size_t position) const noexcept {
        return position / region_size;
    }

    [[nodiscard]] bool AreRegionsActive(size_t begin, size_t end) const {
        const uint64_t gpu_tick = scheduler.GetMasterSemaphore().KnownGpuTick();
        for (size_t region = begin; region < end; ++region) {
            if (gpu_tick < sync_ticks[region]) {
                return true;
            }
        }
        return false;
    }

    Ref GetStreamBuffer(size_t size) {
        // Regions up to the one holding free_iterator were checked when it advanced. At the start
        // of the buffer nothing has been checked yet.
        const size_t first_unchecked_region = free_iterator == 0 ? 0 : Region(free_iterator) + 1;
        const size_t tail_region_end = std::min(Region(iterator + size) + 1, NUM_SYNCS);
        const size_t head_region_end = Region(size) + 1;
        const bool wraps = iterator + size >= stream_buffer_size;
        const auto is_active = [&] {
            return AreRegionsActive(first_unchecked_region, tail_region_end) ||
                   (wraps && AreRegionsActive(0, head_region_end));
        };
        // Nothing is changed before both ends are known to be free
        if (is_active()) {
            scheduler.GetMasterSemaphore().Refresh();
            if (is_active()) {
                // Avoid waiting for the previous usages to be free
                return GetStagingBuffer(size, Usage::Upload, false);
            }
        }
        const uint64_t tick = HandOutTick();
        std::fill(sync_ticks.begin() + Region(used_iterator),
                  sync_ticks.begin() + Region(iterator), tick);
        used_iterator = iterator;
        if (wraps) {
            std::fill(sync_ticks.begin() + Region(used_iterator), sync_ticks.end(), tick);
            used_iterator = 0;
            iterator = 0;
            free_iterator = size;
        } else {
            free_iterator = std::max(free_iterator, iterator + size);
        }
        const size_t offset = iterator;
        iterator = Common::AlignUp(iterator + size, STREAM_ALIGNMENT);
        return Backend().MakeRef(stream_buffer, offset, stream_pointer.subspan(offset, size),
                                 Usage::Upload, 0, 0);
    }

    Ref GetStagingBuffer(size_t size, Usage usage, bool deferred) {
        const uint32_t log2 = static_cast<uint32_t>(std::bit_width(std::max<size_t>(size, 1) - 1));
        Entry* entry = FindFree(log2, usage);
        if (entry == nullptr) {
            entry = &Create(size, log2, usage);
        }
        ASSERT(!entry->deferred);
        entry->tick = deferred ? std::numeric_limits<uint64_t>::max() : HandOutTick();
        entry->frame = frame;
        entry->deferred = deferred;
        CountHandOut(entry->log2_level);
        return Backend().MakeRef(entry->buffer, 0, entry->mapped_span, entry->usage,
                                 entry->log2_level, entry->index);
    }

    Entry* FindFree(size_t log2, Usage usage) {
        Cache& cache = GetCache(usage);
        uint64_t gpu_tick = scheduler.GetMasterSemaphore().KnownGpuTick();
        // Reuse the oldest buffers first, so that the ones beyond what is used at once go idle.
        // A buffer in use only becomes free once the GPU completes more work, so the search
        // resumes after the buffers found in use until then.
        const auto find_in_level = [&](Level& level) -> Entry* {
            if (level.scan_tick != gpu_tick) {
                level.scan_index = 0;
                level.scan_tick = gpu_tick;
            }
            for (; level.scan_index < level.entries.size(); ++level.scan_index) {
                if (IsIdle(level.entries[level.scan_index])) {
                    return &level.entries[level.scan_index++];
                }
            }
            return nullptr;
        };
        // A free buffer of the next size is reused rather than allocating another one.
        const bool has_next_level = log2 + 1 < NUM_LEVELS;
        const auto find = [&]() -> Entry* {
            Entry* const entry = find_in_level(cache[log2]);
            return entry == nullptr && has_next_level ? find_in_level(cache[log2 + 1]) : entry;
        };
        Entry* entry = find();
        if (entry == nullptr && (!cache[log2].entries.empty() ||
                                 (has_next_level && !cache[log2 + 1].entries.empty()))) {
            // Ask the GPU how far it is before allocating another host visible buffer.
            scheduler.GetMasterSemaphore().Refresh();
            const uint64_t refreshed_tick = scheduler.GetMasterSemaphore().KnownGpuTick();
            if (refreshed_tick != gpu_tick) {
                gpu_tick = refreshed_tick;
                entry = find();
            }
        }
        return entry;
    }

    Entry& Create(size_t size, uint32_t log2, Usage usage) {
        const size_t bytes = size_t{1} << log2;
        std::span<uint8_t> mapped;
        Buffer buffer = Backend().Allocate(bytes, usage, mapped);
        if (!buffer) {
            // No memory left for it (Lichii #262: an 8 GB laptop and a 128 MiB upload). Free the
            // idle buffers and try again, then wait for the GPU so the ones it was still reading
            // are idle too.
            FreeIdleBuffers();
            buffer = Backend().Allocate(bytes, usage, mapped);
            if (!buffer) {
                WaitAndFreeIdleBuffers();
                buffer = Backend().Allocate(bytes, usage, mapped);
            }
            if (!buffer) {
                Backend().ThrowOutOfMemory(size, usage);
            }
            static uint32_t logged{};
            if (logged++ < 32) {
                LOG_WARNING(HW_GPU,
                            "Out of memory for a {} byte staging buffer; freed idle staging buffers",
                            size);
            }
        }
        held_bytes += bytes;
        return GetCache(usage)[log2].entries.emplace_back(Entry{
            .buffer = std::move(buffer),
            .mapped_span = mapped,
            .usage = usage,
            .log2_level = log2,
            .index = unique_ids++,
            .tick = 0,
            .frame = frame,
            .deferred = false,
        });
    }

    /// Returns the position of the buffer in its level.
    size_t ReleaseDeferred(const Ref& ref, uint64_t tick) {
        std::vector<Entry>& entries = GetCache(ref.usage)[ref.log2_level].entries;
        size_t position = 0;
        while (position < entries.size() && entries[position].index != ref.index) {
            ++position;
        }
        ASSERT(position < entries.size());
        Entry& entry = entries[position];
        ASSERT(entry.deferred);
        entry.tick = tick;
        entry.frame = frame;
        entry.deferred = false;
        return position;
    }

    void CountHandOut(uint32_t log2) {
        const uint64_t current_tick = scheduler.CurrentTick();
        if (submission_tick != current_tick) {
            submission_tick = current_tick;
            submission_bytes = 0;
        }
        submission_bytes += size_t{1} << log2;
    }

    /// Asks should_free once for each entry, in order.
    template <typename Func>
    void FreeEntries(Level& level, Func&& should_free) {
        std::erase_if(level.entries, [&](Entry& entry) {
            if (!should_free(entry)) {
                return false;
            }
            held_bytes -= size_t{1} << entry.log2_level;
            Backend().OnFree(entry.buffer);
            return true;
        });
        level.scan_index = 0;
    }

    void FreeIdleBuffers() {
        ForEachLevel([this](Level& level) {
            FreeEntries(level, [this](const Entry& entry) { return IsIdle(entry); });
        });
        held_after_release = std::min(held_after_release, held_bytes);
    }

    /// Buffers handed out in the current tick may feed commands not recorded yet (the caller's
    /// input while it asks for its output): they move to the tick after Finish, so they are
    /// neither freed nor handed out again.
    void WaitForGpu() {
        const uint64_t current_tick = scheduler.CurrentTick();
        scheduler.Finish();
        const uint64_t next_tick = HandOutTick();
        ForEachLevel([current_tick, next_tick](Level& level) {
            for (Entry& entry : level.entries) {
                if (!entry.deferred && entry.tick >= current_tick) {
                    entry.tick = next_tick;
                }
            }
        });
        for (uint64_t& sync_tick : sync_ticks) {
            if (sync_tick >= current_tick) {
                sync_tick = next_tick;
            }
        }
    }

    void WaitAndFreeIdleBuffers() {
        // The buffers the GPU was still reading are idle too after the wait
        WaitForGpu();
        FreeIdleBuffers();
    }

    [[nodiscard]] Cache& GetCache(Usage usage) noexcept {
        switch (usage) {
        case Usage::Upload:
        case Usage::Stream:
            return upload_cache;
        case Usage::Download:
            return download_cache;
        default:
            return device_local_cache;
        }
    }

    template <typename Func>
    void ForEachLevel(Func&& func) {
        for (Cache* const cache : {&device_local_cache, &upload_cache, &download_cache}) {
            for (Level& level : *cache) {
                if (!level.entries.empty()) {
                    func(level);
                }
            }
        }
    }

    void LogMemory() const {
        if (!VideoCommon::IsMemoryProfileEnabled() || frame % 300 != 0) {
            return;
        }
        const auto held_mib = [](const Cache& cache) {
            size_t bytes = 0;
            for (const Level& level : cache) {
                for (const Entry& entry : level.entries) {
                    bytes += size_t{1} << entry.log2_level;
                }
            }
            return bytes >> 20;
        };
        LOG_INFO(HW_GPU,
                 "Staging memory: stream_mib={} upload_mib={} download_mib={} device_local_mib={}",
                 stream_buffer_size >> 20, held_mib(upload_cache), held_mib(download_cache),
                 held_mib(device_local_cache));
    }

    Scheduler& scheduler;

    Buffer stream_buffer{};
    std::span<uint8_t> stream_pointer;
    size_t stream_buffer_size = 0;
    size_t region_size = 0;

    size_t iterator = 0;
    size_t used_iterator = 0;
    size_t free_iterator = 0;
    std::array<uint64_t, NUM_SYNCS> sync_ticks{};

    Cache device_local_cache;
    Cache upload_cache;
    Cache download_cache;

    uint64_t frame = 0;
    uint64_t submission_tick = 0;
    size_t submission_bytes = 0;
    size_t held_bytes = 0;
    size_t held_after_release = 0;
    uint64_t unique_ids = 0;
    [[no_unique_address]] mutable Mutex mutex;
};

// Out of the class, so that extern template keeps them in the backend that knows its scheduler.

template <typename Derived, typename Traits>
typename Traits::Ref StagingBufferPool<Derived, Traits>::Request(size_t size, Usage usage,
                                                                  bool deferred) {
    std::scoped_lock lock{mutex};
    if (!deferred && usage == Usage::Upload && size <= region_size) {
        return GetStreamBuffer(size);
    }
    return GetStagingBuffer(size, usage, deferred);
}

template <typename Derived, typename Traits>
void StagingBufferPool<Derived, Traits>::FreeDeferred(const Ref& ref) {
    std::scoped_lock lock{mutex};
    ReleaseDeferred(ref, HandOutTick());
}

template <typename Derived, typename Traits>
void StagingBufferPool<Derived, Traits>::FreeCompleted(const Ref& ref) {
    std::scoped_lock lock{mutex};
    Level& level = GetCache(ref.usage)[ref.log2_level];
    // Free right now: let the next request find it without waiting for another GPU tick.
    level.scan_index = std::min(level.scan_index, ReleaseDeferred(ref, 0));
}

template <typename Derived, typename Traits>
void StagingBufferPool<Derived, Traits>::TickFrame() {
    std::scoped_lock lock{mutex};
    ++frame;
    size_t frees_left = Traits::MAX_FREES_PER_FRAME;
    ForEachLevel([this, &frees_left](Level& level) {
        FreeEntries(level, [this, &frees_left](const Entry& entry) {
            const uint64_t idle_frames = (size_t{1} << entry.log2_level) > LARGE_BUFFER_BYTES
                                        ? Traits::LARGE_IDLE_FRAMES
                                        : Traits::IDLE_FRAMES;
            if (frees_left == 0 || frame - entry.frame < idle_frames || !IsIdle(entry)) {
                return false;
            }
            --frees_left;
            return true;
        });
    });
    held_after_release = std::min(held_after_release, held_bytes);
    LogMemory();
}

template <typename Derived, typename Traits>
void StagingBufferPool<Derived, Traits>::ReleaseMemory() {
    std::scoped_lock lock{mutex};
    WaitAndFreeIdleBuffers();
}

template <typename Derived, typename Traits>
void StagingBufferPool<Derived, Traits>::FinishMidDraw() {
    std::scoped_lock lock{mutex};
    WaitForGpu();
}

template <typename Derived, typename Traits>
bool StagingBufferPool<Derived, Traits>::IsOverBudget() const {
    if (!Backend().SharesSystemMemory()) {
        return false;
    }
    std::scoped_lock lock{mutex};
    const bool is_submission_over_budget = submission_tick == scheduler.CurrentTick() &&
                                           submission_bytes >= MAX_SUBMISSION_BYTES;
    // What the last release could not free (deferred buffers) must not trigger it at every draw.
    const size_t held_limit =
        std::max(MAX_HELD_BYTES, held_after_release + MAX_SUBMISSION_BYTES);
    return is_submission_over_budget || held_bytes > held_limit;
}

template <typename Derived, typename Traits>
void StagingBufferPool<Derived, Traits>::SubmitAndRelease() {
    std::scoped_lock lock{mutex};
    const uint64_t submitted_tick = scheduler.Flush();
    if (held_bytes > MAX_HELD_BYTES) {
        FreeIdleBuffers();
    }
    if (held_bytes > MAX_HELD_BYTES) {
        scheduler.Wait(submitted_tick);
        FreeIdleBuffers();
    }
    held_after_release = held_bytes;
}

} // namespace VideoCommon
