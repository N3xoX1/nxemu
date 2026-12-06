// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "yuzu_common/alignment.h"
#include "yuzu_common/yuzu_assert.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/scope_exit.h"
#include "yuzu_common/settings.h"
#include "video_settings.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/query_cache/bank_base.h"
#include "yuzu_video_core/query_cache/query_base.h"
#include "yuzu_video_core/query_cache/query_cache_base.h"
#include "yuzu_video_core/query_cache/query_stream.h"
#include "yuzu_video_core/query_cache/types.h"

namespace VideoCommon {

using Maxwell = Tegra::Engines::Maxwell3D;

inline std::pair<u64, u32> CachingIndex(VAddr address) {
    return std::make_pair<u64, u32>(address >> Core::DEVICE_PAGEBITS,
                                    static_cast<u32>(address & Core::DEVICE_PAGEMASK));
}

struct SyncValuesStruct {
    VAddr address;
    u64 value;
    u64 size;

    static constexpr bool GeneratesBaseBuffer = true;
};

template <typename Traits>
class GuestStreamer : public SimpleStreamer<GuestQuery> {
public:
    using RuntimeType = typename Traits::RuntimeType;

    GuestStreamer(size_t id_, RuntimeType& runtime_)
        : SimpleStreamer<GuestQuery>(id_), runtime{runtime_} {}

    virtual ~GuestStreamer() = default;

    size_t WriteCounter(VAddr address, bool has_timestamp, u32 value,
                        std::optional<u32> subreport = std::nullopt) override {
        size_t new_id = BuildQuery(has_timestamp, address, static_cast<u64>(value));
        pending_sync.push_back(new_id);
        return new_id;
    }

    bool HasPendingSync() const override {
        return !pending_sync.empty();
    }

    void SyncWrites() override {
        if (pending_sync.empty()) {
            return;
        }
        std::vector<SyncValuesStruct> sync_values;
        sync_values.reserve(pending_sync.size());
        for (size_t pending_id : pending_sync) {
            GuestQuery& query = slot_queries[pending_id];
            if (True(query.flags & QueryFlagBits::IsRewritten) ||
                True(query.flags & QueryFlagBits::IsInvalidated)) {
                continue;
            }
            query.flags |= QueryFlagBits::IsHostSynced;
            sync_values.emplace_back(SyncValuesStruct{
                .address = query.guest_address,
                .value = query.value,
                .size = static_cast<u64>(True(query.flags & QueryFlagBits::HasTimestamp) ? 8 : 4)});
        }
        pending_sync.clear();
        if (sync_values.size() > 0) {
            runtime.template SyncValues<SyncValuesStruct>(sync_values);
        }
    }

private:
    RuntimeType& runtime;
    std::deque<size_t> pending_sync;
};

template <typename Traits>
class StubStreamer : public GuestStreamer<Traits> {
public:
    using RuntimeType = typename Traits::RuntimeType;

    StubStreamer(size_t id_, RuntimeType& runtime_, u32 stub_value_)
        : GuestStreamer<Traits>(id_, runtime_), stub_value{stub_value_} {}

    ~StubStreamer() override = default;

    size_t WriteCounter(VAddr address, bool has_timestamp, [[maybe_unused]] u32 value,
                        std::optional<u32> subreport = std::nullopt) override {
        size_t new_id =
            GuestStreamer<Traits>::WriteCounter(address, has_timestamp, stub_value, subreport);
        return new_id;
    }

private:
    u32 stub_value;
};

template <typename Traits>
struct QueryCacheBase<Traits>::QueryCacheBaseImpl {
    using RuntimeType = typename Traits::RuntimeType;

    QueryCacheBaseImpl(QueryCacheBase<Traits>* owner_, VideoCore::RasterizerInterface& rasterizer_,
                       Tegra::MaxwellDeviceMemoryManager& device_memory_, RuntimeType& runtime_,
                       Tegra::GPU& gpu_)
        : owner{owner_}, rasterizer{rasterizer_},
          device_memory{device_memory_}, runtime{runtime_}, gpu{gpu_} {
        streamer_mask = 0;
        for (size_t i = 0; i < static_cast<size_t>(QueryType::MaxQueryTypes); i++) {
            streamers[i] = runtime.GetStreamerInterface(static_cast<QueryType>(i));
            if (streamers[i]) {
                streamer_mask |= 1ULL << streamers[i]->GetId();
            }
        }
    }

    template <typename Func>
    void ForEachStreamerIn(u64 mask, Func&& func) {
        static constexpr bool RETURNS_BOOL =
            std::is_same_v<std::invoke_result<Func, StreamerInterface*>, bool>;
        while (mask != 0) {
            size_t position = std::countr_zero(mask);
            mask &= ~(1ULL << position);
            if constexpr (RETURNS_BOOL) {
                if (func(streamers[position])) {
                    return;
                }
            } else {
                func(streamers[position]);
            }
        }
    }

    template <typename Func>
    void ForEachStreamer(Func&& func) {
        ForEachStreamerIn(streamer_mask, func);
    }

    QueryBase* ObtainQuery(QueryCacheBase<Traits>::QueryLocation location) {
        size_t which_stream = location.stream_id.Value();
        StreamerInterface* streamer = streamers[which_stream];
        if (!streamer) {
            return nullptr;
        }
        return streamer->GetQuery(location.query_id.Value());
    }

    QueryCacheBase<Traits>* owner;
    VideoCore::RasterizerInterface& rasterizer;
    Tegra::MaxwellDeviceMemoryManager& device_memory;
    RuntimeType& runtime;
    Tegra::GPU& gpu;
    std::array<StreamerInterface*, static_cast<size_t>(QueryType::MaxQueryTypes)> streamers;
    u64 streamer_mask;
    std::mutex flush_guard;
    std::deque<u64> flushes_pending;
    std::vector<QueryCacheBase<Traits>::QueryLocation> pending_unregister;
    // Payloads kept behind a readback and not published yet
    std::atomic<size_t> payloads_behind_readback{};
    // Only the GPU producer reads/writes this flag.
    bool has_unfenced_reports{};
    // Unprotected occlusion results must precede later fast visibility payloads.
    std::atomic<size_t> pending_unprotected_occlusion_reports{};
    std::atomic<size_t> pending_visibility_payloads{};
};

template <typename Traits>
QueryCacheBase<Traits>::QueryCacheBase(Tegra::GPU& gpu_,
                                       VideoCore::RasterizerInterface& rasterizer_,
                                       Tegra::MaxwellDeviceMemoryManager& device_memory_,
                                       RuntimeType& runtime_)
    : cached_queries{} {
    impl = std::make_unique<QueryCacheBase<Traits>::QueryCacheBaseImpl>(
        this, rasterizer_, device_memory_, runtime_, gpu_);
}

template <typename Traits>
QueryCacheBase<Traits>::~QueryCacheBase() = default;

template <typename Traits>
void QueryCacheBase<Traits>::CounterEnable(QueryType counter_type, bool is_enabled) {
    size_t index = static_cast<size_t>(counter_type);
    StreamerInterface* streamer = impl->streamers[index];
    if (!streamer) [[unlikely]] {
        UNREACHABLE();
        return;
    }
    if (is_enabled) {
        streamer->StartCounter();
    } else {
        streamer->PauseCounter();
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::CounterClose(QueryType counter_type) {
    size_t index = static_cast<size_t>(counter_type);
    StreamerInterface* streamer = impl->streamers[index];
    if (!streamer) [[unlikely]] {
        UNREACHABLE();
        return;
    }
    streamer->CloseCounter();
}

template <typename Traits>
void QueryCacheBase<Traits>::CounterReset(QueryType counter_type) {
    size_t index = static_cast<size_t>(counter_type);
    StreamerInterface* streamer = impl->streamers[index];
    if (!streamer) [[unlikely]] {
        UNIMPLEMENTED();
        return;
    }
    streamer->ResetCounter();
}

template <typename Traits>
void QueryCacheBase<Traits>::BindToChannel(s32 id) {
    VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo>::BindToChannel(id);
    impl->runtime.Bind3DEngine(maxwell3d);
}

template <typename Traits>
void QueryCacheBase<Traits>::EraseChannel(s32 id) {
    VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo>::EraseChannel(id);
    // The final scheduler flush at shutdown closes the counters, which read the 3D registers.
    impl->runtime.Bind3DEngine(maxwell3d);
}

template <typename Traits>
void QueryCacheBase<Traits>::CounterReport(GPUVAddr addr, QueryType counter_type,
                                           QueryPropertiesFlags flags, u32 payload, u32 subreport) {
    const bool has_timestamp = True(flags & QueryPropertiesFlags::HasTimeout);
    const bool is_fence = True(flags & QueryPropertiesFlags::IsAFence);
    size_t streamer_id = static_cast<size_t>(counter_type);
    StreamerInterface* streamer = impl->streamers[streamer_id];
    if (streamer == nullptr) [[unlikely]] {
        counter_type = QueryType::Payload;
        payload = 1U;
        streamer_id = static_cast<size_t>(counter_type);
        streamer = impl->streamers[streamer_id];
    }
    std::optional<DAddr> cpu_addr_opt = gpu_memory->GpuToCpuAddress(addr);
    if (!cpu_addr_opt) [[unlikely]] {
        return;
    }
    DAddr cpu_addr = *cpu_addr_opt;
    const u64 report_size = has_timestamp ? 16 : 4;
    impl->device_memory.PrepareEngineWrite(cpu_addr, report_size);
    // Fast readback publishes payloads at submission, like ordinary fences, unless a readback
    // the CPU could read before its publication keeps them behind it. Commit before this
    // report exists: the fence also prepares the pending queries.
    const bool fast_payload = !Settings::IsGpuReadbackExact() && counter_type == QueryType::Payload;
    const bool order_visibility = fast_payload &&
        (impl->pending_visibility_payloads.load(std::memory_order_acquire) != 0 ||
         impl->pending_unprotected_occlusion_reports.load(std::memory_order_acquire) != 0);
    const bool behind_readback = fast_payload &&
        (!impl->rasterizer.CommitReadbacksForEarlySignal() || order_visibility);
    impl->device_memory.InvalidateNativeReadRegion(cpu_addr, report_size);
    impl->device_memory.RegisterFlushCacheRegion(cpu_addr, report_size, CacheType::QueryCache);
    const size_t new_query_id = streamer->WriteCounter(cpu_addr, has_timestamp, payload, subreport);
    QueryBase* query = streamer->GetQuery(new_query_id);
    if (is_fence) {
        query->flags |= QueryFlagBits::IsFence;
    }
    QueryLocation query_location{};
    query_location.stream_id.Assign(static_cast<u32>(streamer_id));
    query_location.query_id.Assign(static_cast<u32>(new_query_id));
    u8* pointer = impl->device_memory.template GetPointer<u8>(cpu_addr);
    u8* pointer_timestamp = impl->device_memory.template GetPointer<u8>(cpu_addr + 8);
    std::function<void()> operation([this, streamer, query_base = query, query_location,
                                     pointer, pointer_timestamp] {
        if (True(query_base->flags & QueryFlagBits::IsInvalidated)) {
            impl->pending_unregister.push_back(query_location);
            return;
        }
        if (False(query_base->flags & QueryFlagBits::IsFinalValueSynced)) [[unlikely]] {
            ASSERT(false);
            return;
        }
        query_base->value += streamer->GetAmendValue();
        streamer->SetAccumulationValue(query_base->value);
        const bool with_timestamp = True(query_base->flags & QueryFlagBits::HasTimestamp);
        if (pointer == nullptr || (with_timestamp && pointer_timestamp == nullptr)) [[unlikely]] {
            // The guest memory was unmapped before the report, as on exit
        } else if (with_timestamp) {
            u64 timestamp = impl->gpu.GetTicks();
            std::memcpy(pointer_timestamp, &timestamp, sizeof(timestamp));
            std::memcpy(pointer, &query_base->value, sizeof(query_base->value));
        } else {
            u32 value = static_cast<u32>(query_base->value);
            std::memcpy(pointer, &value, sizeof(value));
        }
        impl->pending_unregister.push_back(query_location);
    });
    // Fast payloads are published even when the report is a fence: waiting for the host GPU
    // here serializes the guest with it. A fence still submits the pending readbacks now, as
    // ordinary fences do, and the slot stays alive until the GPU work submitted with it
    // retires. A payload kept behind a readback needs its own fence: the guest may wait for it
    // without submitting more work.
    if (fast_payload && !behind_readback) {
        const auto publish = [&] {
            if (pointer == nullptr || (has_timestamp && pointer_timestamp == nullptr))
                [[unlikely]] {
                return;
            }
            if (has_timestamp) {
                u64 timestamp = impl->gpu.GetTicks();
                u64 value = static_cast<u64>(payload);
                std::memcpy(pointer_timestamp, &timestamp, sizeof(timestamp));
                std::memcpy(pointer, &value, sizeof(value));
            } else {
                std::memcpy(pointer, &payload, sizeof(payload));
            }
        };
        if (impl->payloads_behind_readback.load(std::memory_order_acquire) == 0) {
            publish();
        } else {
            // An older payload kept behind a readback must not overwrite this one
            const auto [cont_addr, base] = CachingIndex(cpu_addr);
            std::scoped_lock lock(cache_mutex);
            if (const typename ContentCache::iterator it1 = cached_queries.find(cont_addr); it1 != cached_queries.end()) {
                if (const typename ContentPage::iterator it = it1->second.find(base); it != it1->second.end()) {
                    MarkRewritten(it->second, query, cpu_addr);
                }
            }
            publish();
        }
        impl->rasterizer.SyncOperation(
            [streamer, new_query_id] { streamer->Free(new_query_id); });
        if (is_fence) {
            impl->rasterizer.SignalReference();
        }
        return;
    }
    if (behind_readback) {
        // A later payload to this address may have been published already: semaphores only
        // move forward.
        impl->payloads_behind_readback.fetch_add(1, std::memory_order_relaxed);
        if (order_visibility) {
            impl->pending_visibility_payloads.fetch_add(1, std::memory_order_relaxed);
        }
        operation = [this, op = std::move(operation), query_base = query, query_location,
                     order_visibility] {
            {
                std::scoped_lock lock(cache_mutex);
                if (True(query_base->flags & QueryFlagBits::IsRewritten)) {
                    impl->pending_unregister.push_back(query_location);
                } else {
                    op();
                }
            }
            impl->payloads_behind_readback.fetch_sub(1, std::memory_order_release);
            if (order_visibility) {
                impl->pending_visibility_payloads.fetch_sub(1, std::memory_order_release);
            }
        };
    }
    // An earlier CPU access faults and waits for the write, so the guest signal need not.
    // Wrapped last: a rewritten held payload skips its write but must still release the page.
    const bool protect = impl->device_memory.ProtectsQueryResults();
    if (!protect && counter_type == QueryType::ZPassPixelCount64) {
        impl->pending_unprotected_occlusion_reports.fetch_add(1, std::memory_order_relaxed);
        operation = [this, op = std::move(operation)] {
            SCOPE_EXIT {
                impl->pending_unprotected_occlusion_reports.fetch_sub(1, std::memory_order_release);
            };
            op();
        };
    }
    if (protect) {
        const u64 result_size = has_timestamp ? 16 : 4;
        {
            std::scoped_lock lock(cache_mutex);
            pending_results.Add(cpu_addr, result_size, query_location.raw, behind_readback);
        }
        UpdateProtectedResult(cpu_addr, result_size, 1);
        operation = [this, op = std::move(operation), cpu_addr, result_size, query_location] {
            op();
            {
                // After the write: a CPU read that finds no entry must see the written value
                std::scoped_lock lock(cache_mutex);
                pending_results.Completed(cpu_addr, query_location.raw);
            }
            UpdateProtectedResult(cpu_addr, result_size, -1);
        };
    }
    if (is_fence && !protect) {
        impl->rasterizer.SignalFence(std::move(operation));
    } else {
        impl->rasterizer.SyncOperation(std::move(operation));
        // A CPU read of a protected result submits its own fence.
        if (!protect) {
            impl->has_unfenced_reports = true;
        }
        if (is_fence || behind_readback) {
            impl->rasterizer.SignalReference();
        }
    }
    auto [cont_addr, base] = CachingIndex(cpu_addr);
    {
        std::scoped_lock lock(cache_mutex);
        std::pair<typename ContentCache::iterator, bool> it1 = cached_queries.try_emplace(cont_addr);
        ContentPage& sub_container = it1.first->second;
        typename ContentPage::iterator it_current = sub_container.find(base);
        if (it_current == sub_container.end()) {
            sub_container.insert_or_assign(base, query_location);
            return;
        }
        MarkRewritten(it_current->second, query, cpu_addr);
        sub_container.insert_or_assign(base, query_location);
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::RearmHeldResultPage([[maybe_unused]] VAddr page) {
#if defined(__APPLE__)
    // A CPU read can reopen an NCE page once its result is written, and only a new read-cached
    // count closes it again: without it a native load would see the previous result
    using PageBits = decltype(held_result_pages);
    impl->device_memory.UpdatePagesReadCachedCount(page, PageBits::PAGE_SIZE, 1);
    impl->device_memory.UpdatePagesReadCachedCount(page, PageBits::PAGE_SIZE, -1);
#endif
}

template <typename Traits>
void QueryCacheBase<Traits>::ReleaseIdleResultPages() {
    using PageBits = decltype(held_result_pages);
    constexpr std::chrono::milliseconds idle_time = std::chrono::milliseconds(250);
    std::scoped_lock lock{protected_result_mutex};
    if (idle_result_pages.empty()) {
        return;
    }
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    for (std::unordered_map<u64, std::chrono::steady_clock::time_point>::iterator it = idle_result_pages.begin(); it != idle_result_pages.end();) {
        if (now - it->second < idle_time) {
            ++it;
            continue;
        }
        const u64 page = it->first;
        held_result_pages.Clear(page, PageBits::PAGE_SIZE);
        impl->device_memory.UpdatePagesReadCachedCount(page, PageBits::PAGE_SIZE, -1);
        impl->device_memory.UpdatePagesCachedCount(page, PageBits::PAGE_SIZE, -1);
        it = idle_result_pages.erase(it);
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::MarkRewritten(QueryLocation old_location, const QueryBase* new_query,
                                           DAddr address) {
    QueryBase* const old_query = impl->ObtainQuery(old_location);
    // A cache entry can outlive its query: the slot may now hold the new query, or another
    // query at a different address
    if (old_query == nullptr || old_query == new_query || old_query->guest_address != address) {
        return;
    }
    old_query->flags |= QueryFlagBits::IsRewritten;
    pending_results.Replaced(address, old_location.raw);
}

template <typename Traits>
void QueryCacheBase<Traits>::UpdateProtectedResult(VAddr addr, u64 size, s32 delta) {
    // A CPU access to a neighbouring guest page of the same host page must not open the
    // page before the result is written: the guest-visible signal does not wait for it.
    using PageBits = decltype(protected_result_pages);
    // A page with pending results stays cached and unreadable by the CPU. It holds one cached
    // and one read-cached count, added before its held bit is set and removed after it is
    // cleared, so a held bit and a count of one mean no other cache tracks it. The page stays
    // held once its last result is written, until ReleaseIdleResultPages finds it unused.
    std::scoped_lock lock{protected_result_mutex};
    const VAddr end = Common::AlignUp(addr + size, PageBits::PAGE_SIZE);
    for (VAddr page = Common::AlignDown(addr, PageBits::PAGE_SIZE); page < end;
         page += PageBits::PAGE_SIZE) {
        if (delta > 0) {
            if (protected_result_counts[page]++ == 0) {
                if (idle_result_pages.erase(page) == 0) {
                    // Only cached pages fault: the page may hold nothing else the caches track
                    impl->device_memory.UpdatePagesCachedCount(page, PageBits::PAGE_SIZE, 1);
                    impl->device_memory.UpdatePagesReadCachedCount(page, PageBits::PAGE_SIZE, 1);
                    held_result_pages.Set(page, PageBits::PAGE_SIZE);
                } else {
                    RearmHeldResultPage(page);
                }
                protected_result_pages.Set(page, PageBits::PAGE_SIZE);
            }
            continue;
        }
        const std::unordered_map<u64, u32>::iterator it = protected_result_counts.find(page);
        ASSERT(it != protected_result_counts.end());
        if (--it->second == 0) {
            protected_result_counts.erase(it);
            protected_result_pages.Clear(page, PageBits::PAGE_SIZE);
            idle_result_pages.emplace(page, std::chrono::steady_clock::now());
        }
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::UnregisterPending() {
    std::scoped_lock lock(cache_mutex);
    for (QueryLocation loc : impl->pending_unregister) {
        const auto [streamer_id, query_id] = loc.unpack();
        StreamerInterface* streamer = impl->streamers[streamer_id];
        if (!streamer) [[unlikely]] {
            continue;
        }
        QueryBase* query = streamer->GetQuery(query_id);
        auto [cont_addr, base] = CachingIndex(query->guest_address);
        typename ContentCache::iterator it1 = cached_queries.find(cont_addr);
        if (it1 != cached_queries.end()) {
            typename ContentPage::iterator it2 = it1->second.find(base);
            if (it2 != it1->second.end()) {
                if (it2->second.raw == loc.raw) {
                    it1->second.erase(it2);
                }
            }
        }
        streamer->Free(query_id);
    }
    impl->pending_unregister.clear();
}

template <typename Traits>
bool QueryCacheBase<Traits>::HasPendingResult(VAddr addr, size_t size) {
    // Not the query flags: the GPU side updates them without cache_mutex
    std::scoped_lock lock(cache_mutex);
    return pending_results.Any(addr, size);
}

template <typename Traits>
void QueryCacheBase<Traits>::HostSyncedResults(VAddr addr, size_t size,
                                               std::vector<std::pair<VAddr, u64>>& ranges) {
    IterateCache<false>(addr, size, [&](QueryLocation location) {
        const auto [streamer_id, query_id] = location.unpack();
        StreamerInterface* streamer = impl->streamers[streamer_id];
        if (!streamer) [[unlikely]] {
            return;
        }
        const QueryBase* query = streamer->GetQuery(query_id);
        constexpr QueryFlagBits skipped = QueryFlagBits::IsRewritten | QueryFlagBits::IsInvalidated;
        if (query->guest_address >= addr + size || query->guest_address + sizeof(u32) <= addr) {
            return;
        }
        if (False(query->flags & QueryFlagBits::IsHostSynced) || True(query->flags & skipped)) {
            return;
        }
        // The host sync copies the 64-bit value
        ranges.emplace_back(query->guest_address, sizeof(u64));
    });
}

template <typename Traits>
void QueryCacheBase<Traits>::NotifyWFI() {
    bool should_sync = false;
    impl->ForEachStreamer(
        [&should_sync](StreamerInterface* streamer) { should_sync |= streamer->HasPendingSync(); });
    if (!should_sync) {
        return;
    }

    impl->ForEachStreamer([](StreamerInterface* streamer) { streamer->PresyncWrites(); });
    impl->runtime.Barriers(true);
    impl->ForEachStreamer([](StreamerInterface* streamer) { streamer->SyncWrites(); });
    impl->runtime.Barriers(false);
}

template <typename Traits>
void QueryCacheBase<Traits>::NotifySegment(bool resume) {
    if (resume) {
        impl->runtime.ResumeHostConditionalRendering();
    } else {
        CounterClose(VideoCommon::QueryType::ZPassPixelCount64);
        CounterClose(VideoCommon::QueryType::StreamingByteCount);
        impl->runtime.PauseHostConditionalRendering();
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::NotifyRenderPass(bool begin) {
    StreamerInterface* streamer = impl->streamers[static_cast<size_t>(QueryType::ZPassPixelCount64)];
    if (streamer) {
        streamer->NotifyRenderPass(begin);
    }
    if constexpr (requires { impl->runtime.NotifyHostConditionalRenderPass(begin); }) {
        impl->runtime.NotifyHostConditionalRenderPass(begin);
    }
}

template <typename Traits>
bool QueryCacheBase<Traits>::AccelerateHostConditionalRendering() {
    bool qc_dirty = false;
    const auto gen_lookup = [this, &qc_dirty](GPUVAddr address) -> VideoCommon::LookupData {
        std::optional<DAddr> cpu_addr_opt = gpu_memory->GpuToCpuAddress(address);
        if (!cpu_addr_opt) [[unlikely]] {
            return VideoCommon::LookupData{
                .address = 0,
                .found_query = nullptr,
            };
        }
        const VAddr cpu_addr = *cpu_addr_opt;
        std::scoped_lock lock(cache_mutex);
        const auto find_query = [this](VAddr query_addr) -> QueryBase* {
            const typename ContentCache::iterator page = cached_queries.find(query_addr >> Core::DEVICE_PAGEBITS);
            if (page == cached_queries.end()) {
                return nullptr;
            }
            const typename ContentPage::iterator entry = page->second.find(query_addr & Core::DEVICE_PAGEMASK);
            return entry == page->second.end() ? nullptr : impl->ObtainQuery(entry->second);
        };

        QueryBase* query = find_query(cpu_addr);
        if (!query) {
            // The report can start at the second word of the comparison value.
            // Translate it independently in case it lies on another GPU page.
            if (const std::optional<DAddr> second_word = gpu_memory->GpuToCpuAddress(address + sizeof(u32))) {
                query = find_query(*second_word);
            }
        }
        if (!query) {
            return VideoCommon::LookupData{.address = cpu_addr, .found_query = nullptr};
        }
        qc_dirty |= True(query->flags & QueryFlagBits::IsHostManaged) &&
                    False(query->flags & QueryFlagBits::IsGuestSynced);
        return VideoCommon::LookupData{
            .address = cpu_addr,
            .found_query = query,
        };
    };

    Tegra::Engines::Maxwell3D::Regs& regs = maxwell3d->regs;
    if (regs.render_enable_override != Maxwell::Regs::RenderEnable::Override::UseRenderEnable) {
        impl->runtime.EndHostConditionalRendering();
        return false;
    }
    const ComparisonMode mode = static_cast<ComparisonMode>(regs.render_enable.mode);
    const GPUVAddr address = regs.render_enable.Address();
    switch (mode) {
    case ComparisonMode::True:
        impl->runtime.EndHostConditionalRendering();
        return false;
    case ComparisonMode::False:
        impl->runtime.EndHostConditionalRendering();
        return false;
    case ComparisonMode::Conditional: {
        VideoCommon::LookupData object_1{gen_lookup(address)};
        return impl->runtime.HostConditionalRenderingCompareValue(object_1, qc_dirty);
    }
    case ComparisonMode::IfEqual: {
        VideoCommon::LookupData object_1{gen_lookup(address)};
        VideoCommon::LookupData object_2{gen_lookup(address + 16)};
        return impl->runtime.HostConditionalRenderingCompareValues(object_1, object_2, qc_dirty,
                                                                   true);
    }
    case ComparisonMode::IfNotEqual: {
        VideoCommon::LookupData object_1{gen_lookup(address)};
        VideoCommon::LookupData object_2{gen_lookup(address + 16)};
        return impl->runtime.HostConditionalRenderingCompareValues(object_1, object_2, qc_dirty,
                                                                   false);
    }
    default:
        return false;
    }
}

// Async downloads
template <typename Traits>
void QueryCacheBase<Traits>::CommitAsyncFlushes() {
    // Make sure to have the results synced in Host.
    NotifyWFI();
    impl->has_unfenced_reports = false;

    u64 mask{};
    {
        std::scoped_lock lk(impl->flush_guard);
        impl->ForEachStreamer([&mask](StreamerInterface* streamer) {
            bool local_result = streamer->HasUnsyncedQueries();
            if (local_result) {
                mask |= 1ULL << streamer->GetId();
            }
        });
        impl->flushes_pending.push_back(mask);
    }
    std::function<void()> func([this] { UnregisterPending(); });
    impl->rasterizer.SyncOperation(std::move(func));
    if (mask == 0) {
        return;
    }
    u64 ran_mask = ~mask;
    while (mask) {
        impl->ForEachStreamerIn(mask, [&mask, &ran_mask](StreamerInterface* streamer) {
            u64 dep_mask = streamer->GetDependentMask();
            if ((dep_mask & ~ran_mask) != 0) {
                return;
            }
            u64 index = streamer->GetId();
            ran_mask |= (1ULL << index);
            mask &= ~(1ULL << index);
            streamer->PushUnsyncedQueries();
        });
    }
}

template <typename Traits>
bool QueryCacheBase<Traits>::HasUncommittedFlushes() const {
    bool result = false;
    impl->ForEachStreamer([&result](StreamerInterface* streamer) {
        result |= streamer->HasUnsyncedQueries();
        return result;
    });
    return result;
}

template <typename Traits>
bool QueryCacheBase<Traits>::HasUnfencedReports() const {
    return impl->has_unfenced_reports;
}

template <typename Traits>
bool QueryCacheBase<Traits>::ShouldWaitAsyncFlushes() {
    std::scoped_lock lk(impl->flush_guard);
    return !impl->flushes_pending.empty() && impl->flushes_pending.front() != 0ULL;
}

template <typename Traits>
void QueryCacheBase<Traits>::PopAsyncFlushes() {
    u64 mask;
    {
        std::scoped_lock lk(impl->flush_guard);
        mask = impl->flushes_pending.front();
        impl->flushes_pending.pop_front();
    }
    if (mask == 0) {
        return;
    }
    u64 ran_mask = ~mask;
    while (mask) {
        impl->ForEachStreamerIn(mask, [&mask, &ran_mask](StreamerInterface* streamer) {
            u64 dep_mask = streamer->GetDependenceMask();
            if ((dep_mask & ~ran_mask) != 0) {
                return;
            }
            u64 index = streamer->GetId();
            ran_mask |= (1ULL << index);
            mask &= ~(1ULL << index);
            streamer->PopUnsyncedQueries();
        });
    }
}

// Invalidation

template <typename Traits>
void QueryCacheBase<Traits>::InvalidateQuery(QueryCacheBase<Traits>::QueryLocation location) {
    QueryBase* query_base = impl->ObtainQuery(location);
    if (!query_base) {
        return;
    }
    query_base->flags |= QueryFlagBits::IsInvalidated;
    pending_results.Replaced(query_base->guest_address, location.raw);
}

template <typename Traits>
bool QueryCacheBase<Traits>::IsQueryDirty(QueryCacheBase<Traits>::QueryLocation location) {
    QueryBase* query_base = impl->ObtainQuery(location);
    if (!query_base) {
        return false;
    }
    return True(query_base->flags & QueryFlagBits::IsHostManaged) &&
           False(query_base->flags & QueryFlagBits::IsGuestSynced);
}

template <typename Traits>
bool QueryCacheBase<Traits>::SemiFlushQueryDirty(QueryCacheBase<Traits>::QueryLocation location) {
    QueryBase* query_base = impl->ObtainQuery(location);
    if (!query_base) {
        return false;
    }
    if (True(query_base->flags & QueryFlagBits::IsFinalValueSynced) &&
        False(query_base->flags & QueryFlagBits::IsGuestSynced)) {
        u8* ptr = impl->device_memory.template GetPointer<u8>(query_base->guest_address);
        if (True(query_base->flags & QueryFlagBits::HasTimestamp)) {
            std::memcpy(ptr, &query_base->value, sizeof(query_base->value));
            return false;
        }
        u32 value_l = static_cast<u32>(query_base->value);
        std::memcpy(ptr, &value_l, sizeof(value_l));
        return false;
    }
    return True(query_base->flags & QueryFlagBits::IsHostManaged) &&
           False(query_base->flags & QueryFlagBits::IsGuestSynced);
}

template <typename Traits>
void QueryCacheBase<Traits>::RequestGuestHostSync() {
    impl->rasterizer.ReleaseFences();
}

} // namespace VideoCommon
