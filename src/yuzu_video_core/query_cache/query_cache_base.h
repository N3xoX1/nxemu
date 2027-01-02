// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>

#include <boost/unordered/unordered_flat_map.hpp>

#include "common/asserts.h"
#include "common/bit_field.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/lock_order.h"
#include "yuzu_video_core/query_cache/pending_results.h"
#include "yuzu_video_core/query_cache/query_base.h"
#include "yuzu_video_core/query_cache/types.h"
#include "yuzu_video_core/recursive_mutex.h"

namespace VideoCore {
class RasterizerInterface;
}

namespace Tegra {
class GPU;
}

namespace VideoCommon {

class StreamerInterface;

struct LookupData {
    DAddr address;
    QueryBase* found_query;
};

template <typename Traits>
class QueryCacheBase : public VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo> {
    using RuntimeType = typename Traits::RuntimeType;

public:
    union QueryLocation {
        BitField<27, 5, uint32_t> stream_id;
        BitField<0, 27, uint32_t> query_id;
        uint32_t raw;

        std::pair<size_t, size_t> unpack() const {
            return {static_cast<size_t>(stream_id.Value()), static_cast<size_t>(query_id.Value())};
        }
    };

    /// A report that guest memory does not hold yet
    struct PendingReport {
        StreamerInterface* streamer{};
        QueryBase* query{};
        QueryLocation location{};
        DAddr cpu_addr{};
        uint8_t* pointer{};
        uint8_t* pointer_timestamp{};
        uint64_t result_size{};
        uint64_t payload_ticket{};
        uint64_t dependency_tick{};
        bool behind_readback{};
        bool order_visibility{};
        bool protect{};
        bool track_unprotected_occlusion{};
        Coherence::PhysicalDependencyTracker::Publication publication;
    };

    explicit QueryCacheBase(Tegra::GPU& gpu, VideoCore::RasterizerInterface& rasterizer_,
                            Tegra::MaxwellDeviceMemoryManager& device_memory_,
                            RuntimeType& runtime_);

    ~QueryCacheBase();

    void InvalidateRegion(DAddr addr, std::size_t size, bool deferred_payloads_only = false);

    void FlushRegion(DAddr addr, std::size_t size) {
        if (!TryWriteResults(addr, size)) {
            RequestGuestHostSync();
        }
    }

    bool TryWriteResults(DAddr addr, std::size_t size);

    void SetCoherenceManager(Coherence::Manager* manager) noexcept {
        coherence_manager = manager;
    }

    /// Lock-free: true when the region may hold a result that stays unreadable by the CPU
    /// until it is written.
    [[nodiscard]] bool AwaitsProtectedResult(DAddr addr, size_t size) const noexcept {
        return coherence_manager != nullptr &&
               coherence_manager->AnyQueryProtectedResultPages(addr, size);
    }

    /// Lock-free: true when the page is kept cached for query results, pending or not.
    [[nodiscard]] bool HoldsResultPage(DAddr page) const noexcept {
        return coherence_manager != nullptr && coherence_manager->IsQueryHeldResultPage(page);
    }

    /// Releases the pages no result used for a while
    void ReleaseIdleResultPages();

    /// Return true when a CPU region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(DAddr addr, size_t size);

    void CounterEnable(QueryType counter_type, bool is_enabled);

    void CounterReset(QueryType counter_type);

    void CounterClose(QueryType counter_type);

    void CounterReport(GPUVAddr addr, QueryType counter_type, QueryPropertiesFlags flags,
                       uint32_t payload, uint32_t subreport, uint64_t dependency_tick);

    /// Returns the last payload reported at the address, when guest memory does not hold it yet
    [[nodiscard]] std::optional<uint32_t> PendingPayload(GPUVAddr addr) const;

    void NotifyWFI();

    /// Return true when a result in the region is not written to guest memory yet.
    bool HasPendingResult(DAddr addr, size_t size);

    /// Append the ranges of pending results in a region that the GPU already copied into
    /// the buffer cache.
    void HostSyncedResults(DAddr addr, size_t size, std::vector<std::pair<DAddr, uint64_t>>& ranges);

    bool AccelerateHostConditionalRendering();

    // Async downloads
    void PrepareAsyncFlushes() {
        NotifyWFI();
    }

    void CommitAsyncFlushes();

    bool HasUncommittedFlushes() const;
    bool HasUnfencedReports() const;

    void PopAsyncFlushes();

    void NotifySegment(bool resume);

    void NotifyRenderPass(bool begin);

    void BindToChannel(int32_t id) override;

    /// Also unbinds the runtime from the erased channel's 3D engine, which is destroyed next.
    void EraseChannel(int32_t id) override;

protected:
    template <bool remove_from_cache, typename Func>
    void IterateCache(DAddr addr, std::size_t size, Func&& func);

    // Without a node to allocate per report: games can make thousands each frame
    using ContentPage = boost::unordered_flat_map<uint32_t, QueryLocation>;
    using ContentCache = std::unordered_map<uint64_t, ContentPage>;

    void InvalidateQuery(QueryLocation location);
    void TrackActiveAsyncPagesLocked(DAddr addr, uint64_t size, int32_t delta);
    bool IsQueryDirty(QueryLocation location);
    bool SemiFlushQueryDirty(QueryLocation location);
    /// Writes the newest report when its value is known and it replaces every other entry.
    /// Requires cache_mutex.
    template <typename Entries>
    bool ReplaceOlderResults(QueryLocation newest, const Entries& entries, DAddr addr, size_t size);
    void RequestGuestHostSync();
    void UnregisterPending();
    /// Waits for the submitted GPU work of the pending results in a region and writes every result
    /// it completed, without a new fence. Returns false when some of the region must wait for
    /// their fence.
    bool TryWritePendingResults(DAddr addr, size_t size);
    void UpdateProtectedResult(DAddr addr, uint64_t size, int32_t delta);
    /// Writes the value of a report to guest memory, once the GPU reached its fence
    void WriteReport(PendingReport& report);
    /// Closes a held page again where a CPU read could have opened it
    void RearmHeldResultPage(DAddr page);

    ContentCache cached_queries;
    // Taken for short times from the GPU and fencing threads: spinning costs less than sleeping
    Common::RecursiveMutex cache_mutex{"query cache"};

    PendingResults pending_results;
    /// Last submission whose results a CPU read wrote. Requires cache_mutex.
    uint64_t written_result_tick{};

    Coherence::Manager* coherence_manager = nullptr;

    /// Counts of live async query reports per 4 KiB page (lock-free bitmap lives in Coherence::Manager).
    std::unordered_map<uint64_t, uint32_t> active_async_page_counts;

    /// Counts of protected/held query result pages (lock-free bitmaps live in Coherence::Manager).
    std::unordered_map<uint64_t, uint32_t> protected_result_counts;
    std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> idle_result_pages;
    Common::NamedMutex protected_result_mutex{"query protected results"};

    struct QueryCacheBaseImpl;
    friend struct QueryCacheBaseImpl;
    friend RuntimeType;

    std::unique_ptr<QueryCacheBaseImpl> impl;
};

} // namespace VideoCommon
