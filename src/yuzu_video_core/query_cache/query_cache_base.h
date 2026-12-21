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

#include "common/asserts.h"
#include "common/bit_field.h"
#include "yuzu_common/common_types.h"
#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/query_cache/pending_results.h"
#include "yuzu_video_core/query_cache/query_base.h"
#include "yuzu_video_core/query_cache/types.h"

namespace VideoCore {
class RasterizerInterface;
}

namespace Tegra {
class GPU;
}

namespace VideoCommon {

struct LookupData {
    VAddr address;
    QueryBase* found_query;
};

template <typename Traits>
class QueryCacheBase : public VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo> {
    using RuntimeType = typename Traits::RuntimeType;

public:
    union QueryLocation {
        BitField<27, 5, u32> stream_id;
        BitField<0, 27, u32> query_id;
        u32 raw;

        std::pair<size_t, size_t> unpack() const {
            return {static_cast<size_t>(stream_id.Value()), static_cast<size_t>(query_id.Value())};
        }
    };

    explicit QueryCacheBase(Tegra::GPU& gpu, VideoCore::RasterizerInterface& rasterizer_,
                            Tegra::MaxwellDeviceMemoryManager& device_memory_,
                            RuntimeType& runtime_);

    ~QueryCacheBase();

    void InvalidateRegion(VAddr addr, std::size_t size);

    void FlushRegion(VAddr addr, std::size_t size) {
        if (!TryWriteResults(addr, size)) {
            RequestGuestHostSync();
        }
    }

    bool TryWriteResults(VAddr addr, std::size_t size);

    static u64 BuildMask(std::span<const QueryType> types) {
        u64 mask = 0;
        for (QueryType query_type : types) {
            mask |= 1ULL << (static_cast<u64>(query_type));
        }
        return mask;
    }

    void SetCoherenceManager(Coherence::Manager* manager) noexcept {
        coherence_manager = manager;
    }

    /// Lock-free: true when the region may hold a result that stays unreadable by the CPU
    /// until it is written.
    [[nodiscard]] bool AwaitsProtectedResult(VAddr addr, size_t size) const noexcept {
        return coherence_manager != nullptr &&
               coherence_manager->AnyQueryProtectedResultPages(addr, size);
    }

    /// Lock-free: true when the page is kept cached for query results, pending or not.
    [[nodiscard]] bool HoldsResultPage(VAddr page) const noexcept {
        return coherence_manager != nullptr && coherence_manager->IsQueryHeldResultPage(page);
    }

    /// Releases the pages no result used for a while
    void ReleaseIdleResultPages();

    /// Return true when a CPU region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(VAddr addr, size_t size);

    void CounterEnable(QueryType counter_type, bool is_enabled);

    void CounterReset(QueryType counter_type);

    void CounterClose(QueryType counter_type);

    void CounterReport(GPUVAddr addr, QueryType counter_type, QueryPropertiesFlags flags,
                       u32 payload, u32 subreport, u64 dependency_tick);

    void NotifyWFI();

    /// Return true when a result in the region is not written to guest memory yet.
    bool HasPendingResult(VAddr addr, size_t size);

    /// Append the ranges of pending results in a region that the GPU already copied into
    /// the buffer cache.
    void HostSyncedResults(VAddr addr, size_t size, std::vector<std::pair<VAddr, u64>>& ranges);

    bool AccelerateHostConditionalRendering();

    // Async downloads
    void PrepareAsyncFlushes() {
        NotifyWFI();
    }

    void CommitAsyncFlushes();

    bool HasUncommittedFlushes() const;
    bool HasUnfencedReports() const;

    bool ShouldWaitAsyncFlushes();

    void PopAsyncFlushes();

    void NotifySegment(bool resume);

    void NotifyRenderPass(bool begin);

    void BindToChannel(s32 id) override;

    /// Also unbinds the runtime from the erased channel's 3D engine, which is destroyed next.
    void EraseChannel(s32 id) override;

protected:
    template <bool remove_from_cache, typename Func>
    void IterateCache(VAddr addr, std::size_t size, Func&& func);

    using ContentPage = std::unordered_map<u32, QueryLocation>;
    using ContentCache = std::unordered_map<u64, ContentPage>;

    void InvalidateQuery(QueryLocation location);
    void TrackActiveAsyncPagesLocked(VAddr addr, u64 size, s32 delta);
    bool IsQueryDirty(QueryLocation location);
    bool SemiFlushQueryDirty(QueryLocation location);
    /// Writes the newest report when its value is known and it replaces every other entry.
    /// Requires cache_mutex.
    template <typename Entries>
    bool ReplaceOlderResults(QueryLocation newest, const Entries& entries, VAddr addr, size_t size);
    void RequestGuestHostSync();
    void UnregisterPending();
    void UpdateProtectedResult(VAddr addr, u64 size, s32 delta);
    /// Closes a held page again where a CPU read could have opened it
    void RearmHeldResultPage(VAddr page);

    ContentCache cached_queries;
    std::mutex cache_mutex;

    PendingResults pending_results;

    Coherence::Manager* coherence_manager = nullptr;

    /// Counts of live async query reports per 4 KiB page (lock-free bitmap lives in Coherence::Manager).
    std::unordered_map<u64, u32> active_async_page_counts;

    /// Counts of protected/held query result pages (lock-free bitmaps live in Coherence::Manager).
    std::unordered_map<u64, u32> protected_result_counts;
    std::unordered_map<u64, std::chrono::steady_clock::time_point> idle_result_pages;
    std::mutex protected_result_mutex;

    struct QueryCacheBaseImpl;
    friend struct QueryCacheBaseImpl;
    friend RuntimeType;

    std::unique_ptr<QueryCacheBaseImpl> impl;
};

} // namespace VideoCommon
