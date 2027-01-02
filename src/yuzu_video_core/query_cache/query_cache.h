// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#include <boost/container/small_vector.hpp>

#include "common/alignment.h"
#include "common/asserts.h"
#include "module_common/log.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/scope_exit.h"
#include "video_settings.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/lock_order.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/query_cache/bank_base.h"
#include "yuzu_video_core/query_cache/object_pool.h"
#include "yuzu_video_core/query_cache/pending_payloads.h"
#include "yuzu_video_core/query_cache/query_base.h"
#include "yuzu_video_core/query_cache/query_cache_base.h"
#include "yuzu_video_core/query_cache/query_stream.h"
#include "yuzu_video_core/query_cache/types.h"

namespace VideoCommon {

inline std::pair<uint64_t, uint32_t> CachingIndex(DAddr address) {
    return std::make_pair<uint64_t, uint32_t>(address >> Core::DEVICE_PAGEBITS,
                                    static_cast<uint32_t>(address & Core::DEVICE_PAGEMASK));
}

inline void WriteUnmaskedBytes(uint8_t* dst, const uint8_t* src, uint16_t skip_mask, size_t count) {
    size_t i = 0;
    while (i < count) {
        if ((skip_mask & (1U << i)) != 0) {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < count && (skip_mask & (1U << i)) == 0) {
            ++i;
        }
        std::memcpy(dst + start, src + start, i - start);
    }
}

struct SyncValuesStruct {
    DAddr address;
    uint64_t value;
    uint64_t size;

    static constexpr bool GeneratesBaseBuffer = true;
};

template <typename Traits>
class GuestStreamer : public SimpleStreamer<GuestQuery> {
public:
    using RuntimeType = typename Traits::RuntimeType;

    GuestStreamer(size_t id_, RuntimeType& runtime_)
        : SimpleStreamer<GuestQuery>(id_), runtime{runtime_} {}

    virtual ~GuestStreamer() = default;

    size_t WriteCounter(DAddr address, bool has_timestamp, uint32_t value,
                        std::optional<uint32_t> subreport = std::nullopt) override {
        size_t new_id = BuildQuery(has_timestamp, address, static_cast<uint64_t>(value));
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
            GuestQuery& query = *this->GetQuery(pending_id);
            const QueryBase::ValueRange range = query.HostRange();
            if (range.size == 0 || query.IsAsyncInvalidated() ||
                True(query.flags & QueryFlagBits::IsRewritten) ||
                True(query.flags & QueryFlagBits::IsInvalidated)) {
                continue;
            }
            if constexpr (requires { runtime.IsHostResultUsed(query.guest_address, range.size); }) {
                if (!runtime.IsHostResultUsed(query.guest_address + range.offset, range.size)) {
                    continue;
                }
            }
            query.MarkHostSynced();
            sync_values.emplace_back(SyncValuesStruct{
                .address = query.guest_address + range.offset,
                .value = query.value >> (range.offset * 8),
                .size = range.size});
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

    StubStreamer(size_t id_, RuntimeType& runtime_, uint32_t stub_value_)
        : GuestStreamer<Traits>(id_, runtime_), stub_value{stub_value_} {}

    ~StubStreamer() override = default;

    size_t WriteCounter(DAddr address, bool has_timestamp, [[maybe_unused]] uint32_t value,
                        std::optional<uint32_t> subreport = std::nullopt) override {
        size_t new_id =
            GuestStreamer<Traits>::WriteCounter(address, has_timestamp, stub_value, subreport);
        return new_id;
    }

private:
    uint32_t stub_value;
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
    void ForEachStreamerIn(uint64_t mask, Func&& func) {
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
    uint64_t streamer_mask;
    Common::NamedMutex flush_guard{"query flushes"};
    std::deque<uint64_t> flushes_pending;
    Common::NamedMutex unregister_mutex{"query unregister"};
    ObjectPool<typename QueryCacheBase<Traits>::PendingReport> pending_reports;
    std::vector<QueryCacheBase<Traits>::QueryLocation> pending_unregister;
    /// Reports UnregisterPending took from pending_unregister, kept to reuse its storage.
    std::vector<QueryCacheBase<Traits>::QueryLocation> unregistering;
    // Per-page overflow for queries replaced in cached_queries while still in flight, keyed by
    // page -> (QueryLocation::raw -> QueryLocation) for O(1) insert/erase and page-scoped scans.
    std::unordered_map<uint64_t, boost::unordered_flat_map<uint32_t, QueryCacheBase<Traits>::QueryLocation>>
        page_overflow;
    // Serializes guest RAM writebacks on GPUFencingThread with InvalidateRegion barriers and
    // conflicting fast_payload publications. Never acquired by CounterReport on the normal hot path.
    Common::NamedMutex writeback_mutex{"query writeback"};
    // Active InvalidateRegion barriers waiting for writeback_mutex (closes concurrent-invalidator
    // race without taking writeback_mutex on non-query invalidations).
    std::atomic<uint32_t> pending_invalidate_barriers{};
    // Only the GPU producer reads/writes this flag.
    bool has_unfenced_reports{};
    // Unprotected occlusion results must precede later fast visibility payloads.
    std::atomic<size_t> pending_unprotected_occlusion_reports{};
    std::atomic<size_t> pending_visibility_payloads{};
    std::atomic<size_t> deferred_payloads{};
    PendingPayloads pending_payloads;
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
std::optional<uint32_t> QueryCacheBase<Traits>::PendingPayload(GPUVAddr addr) const {
    const std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(addr);
    return cpu_addr ? impl->pending_payloads.Find(*cpu_addr) : std::nullopt;
}

template <typename Traits>
void QueryCacheBase<Traits>::BindToChannel(int32_t id) {
    VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo>::BindToChannel(id);
    impl->runtime.BindGraphicsState(graphics);
}

template <typename Traits>
void QueryCacheBase<Traits>::EraseChannel(int32_t id) {
    VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo>::EraseChannel(id);
    // The final scheduler flush at shutdown closes the counters, which read the 3D registers.
    impl->runtime.BindGraphicsState(graphics);
}

template <typename Traits>
void QueryCacheBase<Traits>::CounterReport(GPUVAddr addr, QueryType counter_type,
                                           QueryPropertiesFlags flags, uint32_t payload, uint32_t subreport,
                                           uint64_t dependency_tick) {
    const bool has_timestamp = True(flags & QueryPropertiesFlags::HasTimeout);
    const bool is_fence = True(flags & QueryPropertiesFlags::IsAFence);
    size_t streamer_id = static_cast<size_t>(counter_type);
    StreamerInterface* streamer = impl->streamers[streamer_id];
    if (streamer == nullptr) [[unlikely]] {
        // The 32-bit pixel count report starts with the payload the guest sent, and NVIDIA's guest
        // OpenGL driver waits for that value. The other reports start with their count.
        if (counter_type != QueryType::ZPassPixelCount) {
            payload = 1U;
        }
        counter_type = QueryType::Payload;
        streamer_id = static_cast<size_t>(counter_type);
        streamer = impl->streamers[streamer_id];
    }
    std::optional<DAddr> cpu_addr_opt = gpu_memory->GpuToCpuAddress(addr);
    if (!cpu_addr_opt) [[unlikely]] {
        return;
    }
    DAddr cpu_addr = *cpu_addr_opt;
    const uint64_t report_size = has_timestamp ? 16 : 4;
    const bool tracking = coherence_manager && coherence_manager->DependenciesEnabled();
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
    query_location.stream_id.Assign(static_cast<uint32_t>(streamer_id));
    query_location.query_id.Assign(static_cast<uint32_t>(new_query_id));
    uint8_t* pointer = impl->device_memory.template GetPointer<uint8_t>(cpu_addr);
    uint8_t* pointer_timestamp = impl->device_memory.template GetPointer<uint8_t>(cpu_addr + 8);
    // Fast payloads are published even when the report is a fence: waiting for the host GPU
    // here serializes the guest with it. A fence still submits the pending readbacks now, as
    // ordinary fences do, and the slot stays alive until the GPU work submitted with it
    // retires. A payload kept behind a readback needs its own fence: the guest may wait for it
    // without submitting more work.
    if (fast_payload && !behind_readback) {
        const auto publish = [&] {
            if (has_timestamp) {
                uint64_t timestamp = impl->gpu.GetTicks();
                uint64_t value = static_cast<uint64_t>(payload);
                std::memcpy(pointer_timestamp, &timestamp, sizeof(timestamp));
                std::memcpy(pointer, &value, sizeof(value));
            } else {
                std::memcpy(pointer, &payload, sizeof(payload));
            }
            if (tracking) [[unlikely]] {
                coherence_manager->Dependencies().PublishQuery(
                    impl->device_memory.PublishedPhysicalAddress(pointer),
                    has_timestamp ? impl->device_memory.PublishedPhysicalAddress(pointer_timestamp) : 0,
                    has_timestamp, dependency_tick);
            }
        };
        if (pointer != nullptr && (!has_timestamp || pointer_timestamp != nullptr)) [[likely]] {
            impl->rasterizer.DiscardReadbacksForEarlySignal(cpu_addr, report_size);
            if (!coherence_manager ||
                !coherence_manager->AnyQueryActiveAsyncPages(cpu_addr, report_size)) [[likely]] {
                publish();
            } else {
                // One or more async queries are live on the target page(s): publish the new
                // payload and mask overlapping older queries in one atomic transaction under
                // (cache_mutex, writeback_mutex), preserving strict lock order.
                const uint64_t addr_begin = cpu_addr;
                const uint64_t addr_end = addr_begin + report_size;
                const uint64_t first_page =
                    (addr_begin >= 16 ? (addr_begin - 16) : 0) >> Core::DEVICE_PAGEBITS;
                const uint64_t page_end = (addr_end - 1) >> Core::DEVICE_PAGEBITS;
                std::scoped_lock lock(cache_mutex, impl->writeback_mutex);
                uint8_t* const current_ptr = impl->device_memory.template GetPointer<uint8_t>(cpu_addr);
                uint8_t* const current_ts =
                    has_timestamp ? impl->device_memory.template GetPointer<uint8_t>(cpu_addr + 8)
                                  : nullptr;
                if (current_ptr == pointer && (!has_timestamp || current_ts == pointer_timestamp))
                    [[likely]] {
                    // Publish first so any observer seeing updated PendingResults sees the new
                    // bytes already stored in guest RAM.
                    impl->pending_payloads.Invalidate(addr_begin, report_size);
                    publish();
                    const auto mask_if_overlapping = [&](QueryLocation old_loc) {
                        QueryBase* const old_query = impl->ObtainQuery(old_loc);
                        if (old_query == nullptr || old_query == query) {
                            return;
                        }
                        const uint64_t q_begin = old_query->guest_address;
                        const uint64_t q_size = old_query->ReportSize();
                        if (q_begin >= addr_end || addr_begin >= q_begin + q_size) {
                            return;
                        }
                        old_query->MaskOverlappingBytes(addr_begin, report_size);
                        pending_results.MaskBytes(q_begin, old_loc.raw, addr_begin, report_size);
                    };
                    // Older reports overlapping this one start at most 15 bytes before it. A
                    // page with many reports is probed at those offsets instead of scanned.
                    constexpr size_t MaxScannedEntries = 32;
                    const uint64_t probe_begin = addr_begin >= 15 ? addr_begin - 15 : 0;
                    for (uint64_t page = first_page; page <= page_end; ++page) {
                        if (const typename ContentCache::iterator it1 = cached_queries.find(page);
                            it1 != cached_queries.end()) {
                            const ContentPage& contents = it1->second;
                            if (contents.size() <= MaxScannedEntries) {
                                for (const std::pair<const uint32_t, QueryLocation>& entry : contents) {
                                    mask_if_overlapping(entry.second);
                                }
                            } else {
                                const uint64_t page_start = page << Core::DEVICE_PAGEBITS;
                                const uint64_t begin = (std::max)(probe_begin, page_start);
                                const uint64_t end =
                                    (std::min)(addr_end, page_start + Core::DEVICE_PAGESIZE);
                                for (uint64_t probe = begin; probe < end; ++probe) {
                                    const typename ContentPage::const_iterator it =
                                        contents.find(static_cast<uint32_t>(probe - page_start));
                                    if (it != contents.end()) {
                                        mask_if_overlapping(it->second);
                                    }
                                }
                            }
                        }
                        if (const auto oit = impl->page_overflow.find(page);
                            oit != impl->page_overflow.end()) {
                            for (const std::pair<const uint32_t, QueryLocation>& entry : oit->second) {
                                mask_if_overlapping(entry.second);
                            }
                        }
                    }
                }
            }
        }
        impl->rasterizer.SyncOperation(
            [streamer, new_query_id] { streamer->Free(new_query_id); });
        if (is_fence) {
            impl->rasterizer.SignalReference();
        }
        return;
    }
    // An earlier CPU access faults and waits for the write, so the guest signal need not.
    const bool protect = impl->device_memory.ProtectsQueryResults();
    const bool track_unprotected_occlusion =
        !protect && counter_type == QueryType::ZPassPixelCount64;
    const uint64_t result_size = has_timestamp ? 16 : 4;
    if (behind_readback && order_visibility) {
        impl->pending_visibility_payloads.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t payload_ticket{};
    if (track_unprotected_occlusion) {
        impl->pending_unprotected_occlusion_reports.fetch_add(1, std::memory_order_relaxed);
    }
    // Register in cached_queries (and pending_results) before queueing the operation so a
    // concurrent InvalidateRegion / DeviceMemoryManager::Unmap cannot miss this query.
    const auto [cont_addr, base] = CachingIndex(cpu_addr);
    {
        std::scoped_lock lock(cache_mutex);
        // The copy to the host buffers does not follow the order of the reports: an older one
        // still waiting for it leaves the bytes this one also holds.
        const auto replace_in_host = [&](DAddr start) {
            const auto [page, offset] = CachingIndex(start);
            const typename ContentCache::iterator contents = cached_queries.find(page);
            if (contents == cached_queries.end()) {
                return;
            }
            const typename ContentPage::iterator older = contents->second.find(offset);
            if (older == contents->second.end()) {
                return;
            }
            QueryBase* const older_query = impl->ObtainQuery(older->second);
            if (older_query != nullptr && older_query != query &&
                older_query->guest_address == start && !older_query->IsHostSynced()) {
                older_query->MarkHostReplaced(cpu_addr, query->ValueSize());
            }
        };
        if (cpu_addr >= sizeof(uint32_t)) {
            replace_in_host(cpu_addr - sizeof(uint32_t));
        }
        replace_in_host(cpu_addr);
        if (has_timestamp) {
            replace_in_host(cpu_addr + sizeof(uint32_t));
        }
        std::pair<typename ContentCache::iterator, bool> it1 = cached_queries.try_emplace(cont_addr);
        ContentPage& sub_container = it1.first->second;
        typename ContentPage::iterator it_current = sub_container.find(base);
        if (it_current != sub_container.end()) {
            const QueryLocation old_loc = it_current->second;
            if (old_loc.raw != query_location.raw) {
                impl->page_overflow[cont_addr].emplace(old_loc.raw, old_loc);
            }
        }
        sub_container.insert_or_assign(base, query_location);
        // The new report supersedes earlier releases, even when it will be published
        // by a later fence. Register the ticket under the same lock as invalidation.
        if (!coherence_manager || coherence_manager->AnyQueryActiveAsyncPages(cpu_addr, result_size)) {
            impl->pending_payloads.Invalidate(cpu_addr, result_size);
        }
        TrackActiveAsyncPagesLocked(cpu_addr, result_size, 1);
        if (behind_readback) {
            query->flags |= QueryFlagBits::DeferredPayload;
            // Only register a pending-release ticket when CPU overwrites to the semaphore
            // page are synchronously observed; otherwise a direct CPU store could replace
            // the word in guest memory while the ticket stays valid.
            if (protect) {
                payload_ticket = impl->pending_payloads.Add(cpu_addr, payload);
            }
            impl->deferred_payloads.fetch_add(1, std::memory_order_release);
        }
        if (protect) {
            pending_results.Add(cpu_addr, result_size, query_location.raw, behind_readback);
        }
    }
    if (protect) {
        UpdateProtectedResult(cpu_addr, result_size, 1);
        if constexpr (requires { impl->runtime.WaitReportTick(uint64_t{}); }) {
            // The report was visible before its pages counted it. Only now can a CPU read of
            // another result write this one and release them.
            query->MarkPageProtected();
        }
    }
    // Small enough to be kept in the function object: a game can write thousands of reports a frame
    std::function<void()> operation(
        [this, report = impl->pending_reports.Acquire(PendingReport{
                   .streamer = streamer,
                   .query = query,
                   .location = query_location,
                   .cpu_addr = cpu_addr,
                   .pointer = pointer,
                   .pointer_timestamp = pointer_timestamp,
                   .result_size = result_size,
                   .payload_ticket = payload_ticket,
                   .dependency_tick = dependency_tick,
                   .behind_readback = behind_readback,
                   .order_visibility = order_visibility,
                   .protect = protect,
                   .track_unprotected_occlusion = track_unprotected_occlusion,
                   .publication = tracking
                                      ? coherence_manager->Dependencies().BeginHostPublication()
                                      : Coherence::PhysicalDependencyTracker::Publication{},
               })] {
            WriteReport(*report);
            impl->pending_reports.Release(report);
        });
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
}

template <typename Traits>
void QueryCacheBase<Traits>::WriteReport(PendingReport& report) {
    SCOPE_EXIT {
        if (report.behind_readback && report.order_visibility) {
            impl->pending_visibility_payloads.fetch_sub(1, std::memory_order_release);
        }
        if (report.behind_readback) {
            if (report.payload_ticket != 0) {
                impl->pending_payloads.Retire(report.payload_ticket);
            }
            impl->deferred_payloads.fetch_sub(1, std::memory_order_release);
        }
        if (report.track_unprotected_occlusion) {
            impl->pending_unprotected_occlusion_reports.fetch_sub(1, std::memory_order_release);
        }
        if (report.protect && !report.query->IsReadPublished()) {
            {
                // After the write: a CPU read that finds no entry must see the written value
                std::scoped_lock lock(cache_mutex);
                pending_results.Completed(report.cpu_addr, report.location.raw);
            }
            UpdateProtectedResult(report.cpu_addr, report.result_size, -1);
        }
        // An inline fence signal runs this on the GPU thread, concurrently with
        // UnregisterPending on the fencing thread.
        std::scoped_lock unregister_lock(impl->unregister_mutex);
        impl->pending_unregister.push_back(report.location);
    };
    if (report.query->IsAsyncInvalidated() ||
        True(report.query->flags & QueryFlagBits::IsInvalidated)) {
        return;
    }
    if (!report.query->IsFinalValueSynced()) [[unlikely]] {
        ASSERT(false);
        return;
    }
    std::scoped_lock wb_lock(impl->writeback_mutex);
    if (report.query->IsAsyncInvalidated() ||
        True(report.query->flags & QueryFlagBits::IsInvalidated)) {
        return;
    }
    // Always update streamer counter accumulation even if guest publication is masked out.
    if (const uint64_t amend = report.streamer->GetAmendValue(); amend != 0) {
        report.query->value += amend; // The GPU thread may be reading it
    }
    report.streamer->SetAccumulationValue(report.query->value);
    // After the write: a thread that sees the mark must find the value in guest memory
    SCOPE_EXIT {
        report.query->MarkAsyncPublished();
    };
    const bool with_timestamp = True(report.query->flags & QueryFlagBits::HasTimestamp);
    uint16_t skip_mask = report.query->SkipByteMask();
    const uint16_t full_mask = report.query->FullByteMask();
    if ((skip_mask & full_mask) == full_mask) {
        return;
    }
    // Validate each half's physical mapping independently (supports cross-page 16B reports).
    uint8_t* const current_ptr = impl->device_memory.template GetPointer<uint8_t>(report.cpu_addr);
    if (report.pointer == nullptr || current_ptr != report.pointer) [[unlikely]] {
        skip_mask = static_cast<uint16_t>(skip_mask | (with_timestamp ? 0x00FFU : 0x000FU));
    }
    if (with_timestamp) {
        uint8_t* const current_ts = impl->device_memory.template GetPointer<uint8_t>(report.cpu_addr + 8);
        if (report.pointer_timestamp == nullptr || current_ts != report.pointer_timestamp) [[unlikely]] {
            skip_mask = static_cast<uint16_t>(skip_mask | 0xFF00U);
        }
    }
    if ((skip_mask & full_mask) == full_mask) [[unlikely]] {
        return;
    }
    if (skip_mask == 0) [[likely]] {
        if (with_timestamp) {
            uint64_t timestamp = impl->gpu.GetTicks();
            std::memcpy(report.pointer_timestamp, &timestamp, sizeof(timestamp));
            std::memcpy(report.pointer, &report.query->value, sizeof(report.query->value));
        } else {
            uint32_t value = static_cast<uint32_t>(report.query->value);
            std::memcpy(report.pointer, &value, sizeof(value));
        }
    } else if (with_timestamp) {
        if ((skip_mask & 0xFF00U) != 0xFF00U) {
            uint64_t timestamp = impl->gpu.GetTicks();
            WriteUnmaskedBytes(report.pointer_timestamp, reinterpret_cast<const uint8_t*>(&timestamp),
                               static_cast<uint16_t>(skip_mask >> 8), sizeof(timestamp));
        }
        if ((skip_mask & 0x00FFU) != 0x00FFU) {
            WriteUnmaskedBytes(report.pointer, reinterpret_cast<const uint8_t*>(&report.query->value),
                               static_cast<uint16_t>(skip_mask & 0x00FFU), sizeof(report.query->value));
        }
    } else {
        uint32_t value = static_cast<uint32_t>(report.query->value);
        WriteUnmaskedBytes(report.pointer, reinterpret_cast<const uint8_t*>(&value),
                           static_cast<uint16_t>(skip_mask & 0x000FU), sizeof(value));
    }
    if (report.publication) [[unlikely]] {
        coherence_manager->Dependencies().PublishQuery(
            impl->device_memory.PublishedPhysicalAddress(report.pointer),
            with_timestamp ? impl->device_memory.PublishedPhysicalAddress(report.pointer_timestamp) : 0,
            with_timestamp, report.dependency_tick, skip_mask);
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::RearmHeldResultPage([[maybe_unused]] DAddr page) {
#if defined(__APPLE__)
    // A CPU read can reopen an NCE page once its result is written, and only a new read-cached
    // count closes it again: without it a native load would see the previous result
    impl->device_memory.UpdatePagesReadCachedCount(page, Core::DEVICE_PAGESIZE, 1);
    impl->device_memory.UpdatePagesReadCachedCount(page, Core::DEVICE_PAGESIZE, -1);
#endif
}

template <typename Traits>
void QueryCacheBase<Traits>::ReleaseIdleResultPages() {
    constexpr std::chrono::milliseconds idle_time = std::chrono::milliseconds(250);
    std::scoped_lock lock{protected_result_mutex};
    if (idle_result_pages.empty()) {
        return;
    }
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    for (std::unordered_map<uint64_t, std::chrono::steady_clock::time_point>::iterator it = idle_result_pages.begin(); it != idle_result_pages.end();) {
        if (now - it->second < idle_time) {
            ++it;
            continue;
        }
        const uint64_t page = it->first;
        if (coherence_manager) {
            coherence_manager->ClearQueryHeldResultPage(page);
        }
        impl->device_memory.UpdatePagesReadCachedCount(page, Core::DEVICE_PAGESIZE, -1);
        impl->device_memory.UpdatePagesCachedCount(page, Core::DEVICE_PAGESIZE, -1);
        it = idle_result_pages.erase(it);
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::TrackActiveAsyncPagesLocked(DAddr addr, uint64_t size, int32_t delta) {
    const DAddr end = Common::AlignUp(addr + size, Core::DEVICE_PAGESIZE);
    for (DAddr page = Common::AlignDown(addr, Core::DEVICE_PAGESIZE); page < end;
         page += Core::DEVICE_PAGESIZE) {
        if (delta > 0) {
            if (active_async_page_counts[page]++ == 0 && coherence_manager) {
                coherence_manager->SetQueryActiveAsyncPage(page);
            }
            continue;
        }
        const std::unordered_map<uint64_t, uint32_t>::iterator it = active_async_page_counts.find(page);
        ASSERT(it != active_async_page_counts.end());
        if (--it->second == 0) {
            if (coherence_manager) {
                coherence_manager->ClearQueryActiveAsyncPage(page);
            }
            // Retain recurring query page entries up to a bounded cap to avoid per-frame
            // hash-node allocation churn on 0->1 transitions.
            constexpr size_t MaxRetainedZeroPages = 1024;
            if (active_async_page_counts.size() > MaxRetainedZeroPages) {
                active_async_page_counts.erase(it);
            }
        }
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::UpdateProtectedResult(DAddr addr, uint64_t size, int32_t delta) {
    // A CPU access to a neighbouring guest page of the same host page must not open the
    // page before the result is written: the guest-visible signal does not wait for it.
    // A page with pending results stays cached and unreadable by the CPU. It holds one cached
    // and one read-cached count, added before its held bit is set and removed after it is
    // cleared, so a held bit and a count of one mean no other cache tracks it. The page stays
    // held once its last result is written, until ReleaseIdleResultPages finds it unused.
    // A backend that opens its pages at once has no idle page: a CPU read after the write does
    // not fault. It only holds the read-cached count, enough to fault on every access.
    constexpr bool opens_written_pages = requires { requires Traits::OPENS_WRITTEN_RESULT_PAGES; };
    std::scoped_lock lock{protected_result_mutex};
    const DAddr end = Common::AlignUp(addr + size, Core::DEVICE_PAGESIZE);
    for (DAddr page = Common::AlignDown(addr, Core::DEVICE_PAGESIZE); page < end;
         page += Core::DEVICE_PAGESIZE) {
        if (delta > 0) {
            if (protected_result_counts[page]++ == 0) {
                if constexpr (opens_written_pages) {
                    // A CPU access that faults must find the page protected
                    if (coherence_manager) {
                        coherence_manager->SetQueryProtectedResultPage(page);
                    }
                    impl->device_memory.UpdatePagesReadCachedCount(page, Core::DEVICE_PAGESIZE, 1);
                    if (coherence_manager) {
                        coherence_manager->SetQueryHeldResultPage(page);
                    }
                    continue;
                }
                if (idle_result_pages.erase(page) == 0) {
                    // Only cached pages fault: the page may hold nothing else the caches track
                    impl->device_memory.UpdatePagesCachedCount(page, Core::DEVICE_PAGESIZE, 1);
                    impl->device_memory.UpdatePagesReadCachedCount(page, Core::DEVICE_PAGESIZE, 1);
                    if (coherence_manager) {
                        coherence_manager->SetQueryHeldResultPage(page);
                    }
                } else {
                    RearmHeldResultPage(page);
                }
                if (coherence_manager) {
                    coherence_manager->SetQueryProtectedResultPage(page);
                }
            }
            continue;
        }
        const std::unordered_map<uint64_t, uint32_t>::iterator it = protected_result_counts.find(page);
        ASSERT(it != protected_result_counts.end());
        if (--it->second == 0) {
            protected_result_counts.erase(it);
            if (coherence_manager) {
                coherence_manager->ClearQueryProtectedResultPage(page);
            }
            if constexpr (opens_written_pages) {
                if (coherence_manager) {
                    coherence_manager->ClearQueryHeldResultPage(page);
                }
                impl->device_memory.UpdatePagesReadCachedCount(page, Core::DEVICE_PAGESIZE, -1);
                continue;
            }
            idle_result_pages.emplace(page, std::chrono::steady_clock::now());
        }
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::UnregisterPending() {
    {
        std::scoped_lock unregister_lock(impl->unregister_mutex);
        if (impl->pending_unregister.empty()) {
            return;
        }
        impl->unregistering.swap(impl->pending_unregister);
    }
    // The GPU thread needs the lock for each report and condition: let it in between a few queries
    constexpr size_t MaxQueriesPerLock = 8;
    std::unique_lock lock(cache_mutex);
    size_t unregistered = 0;
    for (QueryLocation loc : impl->unregistering) {
        if (unregistered++ == MaxQueriesPerLock) {
            unregistered = 1;
            lock.unlock();
            lock.lock();
        }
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
        if (const auto oit = impl->page_overflow.find(cont_addr);
            oit != impl->page_overflow.end()) {
            oit->second.erase(loc.raw);
            if (oit->second.empty()) {
                impl->page_overflow.erase(oit);
            }
        }
        TrackActiveAsyncPagesLocked(query->guest_address, query->ReportSize(), -1);
        streamer->Free(query_id);
    }
    impl->unregistering.clear();
}

template <typename Traits>
bool QueryCacheBase<Traits>::HasPendingResult(DAddr addr, size_t size) {
    if constexpr (requires { impl->runtime.WaitReportTick(uint64_t{}); }) {
        if (TryWritePendingResults(addr, size)) {
            return false;
        }
    }
    // Not the query flags: the GPU side updates them without cache_mutex
    std::scoped_lock lock(cache_mutex);
    return pending_results.Any(addr, size);
}

template <typename Traits>
bool QueryCacheBase<Traits>::TryWritePendingResults(DAddr addr, size_t size) {
    if constexpr (requires { impl->runtime.WaitReportTick(uint64_t{}); }) {
        struct Result {
            DAddr address;
            uint64_t size;
            QueryLocation location;
        };
        using Results = boost::container::small_vector<Result, 64>;
        if (coherence_manager && coherence_manager->DependenciesEnabled()) {
            return false;
        }
        // Requires cache_mutex
        const auto collect = [this](DAddr begin, uint64_t bytes) {
            Results results;
            pending_results.ForEach(begin, bytes, [&](DAddr address, uint64_t result_size, uint32_t raw) {
                QueryLocation location{};
                location.raw = raw;
                results.push_back(Result{address, result_size, location});
            });
            return results;
        };
        // A payload can be held behind a readback: it waits for its fence
        const auto is_counter = [](const Result& result) {
            return result.location.unpack().first == static_cast<size_t>(QueryType::ZPassPixelCount64);
        };
        uint64_t tick = 0;
        {
            std::scoped_lock lock(cache_mutex);
            const Results results = collect(addr, size);
            if (results.empty()) {
                return true;
            }
            for (const Result& result : results) {
                if (!is_counter(result)) {
                    return false;
                }
                tick = (std::max)(tick, impl->runtime.ReportTick(*impl->ObtainQuery(result.location)));
            }
        }
        if (!impl->runtime.WaitReportTick(tick)) {
            return false;
        }

        const auto is_ready = [&](const Result& result) {
            if (!is_counter(result)) {
                return false;
            }
            // A published report is about to leave the pending results on the fencing thread
            const QueryBase& query = *impl->ObtainQuery(result.location);
            return impl->runtime.ReportTick(query) <= tick && query.IsPageProtected() &&
                   !query.IsAsyncPublished() && !query.IsAsyncInvalidated() &&
                   False(query.flags & QueryFlagBits::IsInvalidated) &&
                   impl->device_memory.template GetPointer<uint8_t>(result.address) != nullptr &&
                   (False(query.flags & QueryFlagBits::HasTimestamp) ||
                    impl->device_memory.template GetPointer<uint8_t>(result.address + 8) != nullptr);
        };
        const auto write = [&](const Result& result) {
            QueryBase* const query = impl->ObtainQuery(result.location);
            uint8_t* const pointer = impl->device_memory.template GetPointer<uint8_t>(result.address);
            const uint64_t value = impl->runtime.ReportValue(*query);
            const uint16_t skip_mask = query->SkipByteMask();
            if (True(query->flags & QueryFlagBits::HasTimestamp)) {
                const uint64_t timestamp = impl->gpu.GetTicks();
                WriteUnmaskedBytes(impl->device_memory.template GetPointer<uint8_t>(result.address + 8),
                                   reinterpret_cast<const uint8_t*>(&timestamp),
                                   static_cast<uint16_t>(skip_mask >> 8), sizeof(timestamp));
                WriteUnmaskedBytes(pointer, reinterpret_cast<const uint8_t*>(&value),
                                   static_cast<uint16_t>(skip_mask & 0x00FFU), sizeof(value));
            } else {
                const uint32_t value_l = static_cast<uint32_t>(value);
                WriteUnmaskedBytes(pointer, reinterpret_cast<const uint8_t*>(&value_l),
                                   static_cast<uint16_t>(skip_mask & 0x000FU), sizeof(value_l));
            }
            // The fence of this report keeps its slot alive but must not write it again
            query->MarkReadPublished();
            pending_results.Completed(result.address, result.location.raw);
        };
        // The same GPU work completed other results: write them too, before the CPU faults on
        // each of them. Once per submission: a later read then only looks at its own results.
        // Results that share bytes are written together, oldest first, or not at
        // all, and only when they start at the same address: no other order is known.
        Results written;
        bool complete = true;
        {
            std::scoped_lock lock(cache_mutex, impl->writeback_mutex);
            const bool writes_all = tick > written_result_tick;
            if (writes_all) {
                written_result_tick = tick;
            }
            // The results that share bytes with those of the read start up to 15 bytes around them
            constexpr uint64_t margin = 2 * sizeof(uint64_t);
            const DAddr begin = addr >= margin ? addr - margin : 0;
            const Results results = writes_all ? collect(0, (std::numeric_limits<uint64_t>::max)())
                                               : collect(begin, addr + size + margin - begin);
            for (size_t first = 0; first < results.size();) {
                DAddr group_end = results[first].address + results[first].size;
                bool ready = is_ready(results[first]);
                size_t last = first + 1;
                for (; last < results.size() && results[last].address < group_end; ++last) {
                    group_end = (std::max)(group_end, results[last].address + results[last].size);
                    ready = ready && results[last].address == results[first].address &&
                            is_ready(results[last]);
                }
                const bool is_read = results[first].address < addr + size && addr < group_end;
                if (ready && (writes_all || is_read)) {
                    for (size_t i = first; i < last; ++i) {
                        write(results[i]);
                        written.push_back(results[i]);
                    }
                } else if (is_read) {
                    complete = false;
                }
                first = last;
            }
        }
        for (const Result& result : written) {
            UpdateProtectedResult(result.address, result.size, -1);
        }
        return complete;
    } else {
        return false;
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::HostSyncedResults(DAddr addr, size_t size,
                                               std::vector<std::pair<DAddr, uint64_t>>& ranges) {
    IterateCache<false>(addr, size, [&](QueryLocation location) {
        const auto [streamer_id, query_id] = location.unpack();
        StreamerInterface* streamer = impl->streamers[streamer_id];
        if (!streamer) [[unlikely]] {
            return;
        }
        const QueryBase* query = streamer->GetQuery(query_id);
        constexpr QueryFlagBits skipped = QueryFlagBits::IsRewritten | QueryFlagBits::IsInvalidated;
        if (!query->IsHostSynced() || query->IsAsyncInvalidated() || True(query->flags & skipped)) {
            return;
        }
        const QueryBase::ValueRange range = query->HostRange();
        const DAddr begin = query->guest_address + range.offset;
        if (range.size != 0 && begin < addr + size && addr < begin + range.size) {
            ranges.emplace_back(begin, range.size);
        }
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
        const DAddr cpu_addr = *cpu_addr_opt;
        const auto find_query = [this](DAddr query_addr) -> QueryBase* {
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
            if (const std::optional<DAddr> second_word = gpu_memory->GpuToCpuAddress(address + sizeof(uint32_t))) {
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

    const auto lookup_one = [&](GPUVAddr first) {
        std::scoped_lock lock(cache_mutex);
        return gen_lookup(first);
    };
    const auto lookup_both = [&](GPUVAddr first) {
        std::scoped_lock lock(cache_mutex);
        const VideoCommon::LookupData object_1 = gen_lookup(first);
        return std::pair{object_1, gen_lookup(first + 16)};
    };

    const VideoCommon::IR::Predicate& predicate = graphics->predicate;
    const GPUVAddr address = predicate.address;
    using Mode = VideoCommon::IR::Predicate::Mode;
    switch (predicate.mode) {
    case Mode::Disabled:
    case Mode::Never:
        impl->runtime.EndHostConditionalRendering();
        return false;
    case Mode::Conditional: {
        VideoCommon::LookupData object_1{lookup_one(address)};
        return impl->runtime.HostConditionalRenderingCompareValue(object_1, qc_dirty);
    }
    case Mode::IfEqual: {
        const auto [object_1, object_2] = lookup_both(address);
        return impl->runtime.HostConditionalRenderingCompareValues(object_1, object_2, qc_dirty,
                                                                   true);
    }
    case Mode::IfNotEqual: {
        const auto [object_1, object_2] = lookup_both(address);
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

    uint64_t mask{};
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
    uint64_t ran_mask = ~mask;
    while (mask) {
        impl->ForEachStreamerIn(mask, [&mask, &ran_mask](StreamerInterface* streamer) {
            uint64_t dep_mask = streamer->GetDependentMask();
            if ((dep_mask & ~ran_mask) != 0) {
                return;
            }
            uint64_t index = streamer->GetId();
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
void QueryCacheBase<Traits>::PopAsyncFlushes() {
    uint64_t mask;
    {
        std::scoped_lock lk(impl->flush_guard);
        mask = impl->flushes_pending.front();
        impl->flushes_pending.pop_front();
    }
    if (mask == 0) {
        return;
    }
    uint64_t ran_mask = ~mask;
    while (mask) {
        impl->ForEachStreamerIn(mask, [&mask, &ran_mask](StreamerInterface* streamer) {
            uint64_t dep_mask = streamer->GetDependenceMask();
            if ((dep_mask & ~ran_mask) != 0) {
                return;
            }
            uint64_t index = streamer->GetId();
            ran_mask |= (1ULL << index);
            mask &= ~(1ULL << index);
            streamer->PopUnsyncedQueries();
        });
    }
}

// Invalidation & Cache Iteration

template <typename Traits>
template <bool remove_from_cache, typename Func>
void QueryCacheBase<Traits>::IterateCache(DAddr addr, std::size_t size, Func&& func) {
    if (size == 0) {
        return;
    }
    static constexpr bool RETURNS_BOOL =
        std::is_same_v<std::invoke_result_t<Func, QueryLocation>, bool>;
    const uint64_t addr_begin = addr;
    const uint64_t addr_end = addr_begin + size;
    const uint64_t first_page =
        (addr_begin >= 16 ? (addr_begin - 16) : 0) >> Core::DEVICE_PAGEBITS;
    const uint64_t page_end = (addr_end - 1) >> Core::DEVICE_PAGEBITS;
    std::scoped_lock lock(cache_mutex);
    for (uint64_t page = first_page; page <= page_end; ++page) {
        if (const typename ContentCache::iterator it = cached_queries.find(page);
            it != cached_queries.end()) {
            const uint64_t page_start = page << Core::DEVICE_PAGEBITS;
            ContentPage& contents = it->second;
            for (typename ContentPage::iterator qit = contents.begin(); qit != contents.end();) {
                const uint64_t cache_begin = page_start + qit->first;
                if (cache_begin >= addr_end || cache_begin + 16 <= addr_begin) {
                    ++qit;
                    continue;
                }
                QueryBase* const query_base = impl->ObtainQuery(qit->second);
                const uint64_t query_size = query_base != nullptr ? query_base->ReportSize() : 4ULL;
                if (cache_begin + query_size <= addr_begin) {
                    ++qit;
                    continue;
                }
                const QueryLocation loc = qit->second;
                if constexpr (remove_from_cache) {
                    qit = contents.erase(qit);
                } else {
                    ++qit;
                }
                if constexpr (RETURNS_BOOL) {
                    if (func(loc)) {
                        return;
                    }
                } else {
                    func(loc);
                }
            }
        }
        if (const auto oit = impl->page_overflow.find(page); oit != impl->page_overflow.end()) {
            auto& overflow = oit->second;
            for (auto qit = overflow.begin(); qit != overflow.end();) {
                const QueryLocation loc = qit->second;
                QueryBase* const query_base = impl->ObtainQuery(loc);
                if (query_base == nullptr) {
                    qit = overflow.erase(qit);
                    continue;
                }
                const uint64_t q_begin = query_base->guest_address;
                const uint64_t q_size = query_base->ReportSize();
                if (q_begin >= addr_end || addr_begin >= q_begin + q_size) {
                    ++qit;
                    continue;
                }
                if constexpr (remove_from_cache) {
                    qit = overflow.erase(qit);
                } else {
                    ++qit;
                }
                if constexpr (RETURNS_BOOL) {
                    if (func(loc)) {
                        if (overflow.empty()) {
                            impl->page_overflow.erase(oit);
                        }
                        return;
                    }
                } else {
                    func(loc);
                }
            }
            if (overflow.empty()) {
                impl->page_overflow.erase(oit);
            }
        }
    }
}

template <typename Traits>
bool QueryCacheBase<Traits>::TryWriteResults(DAddr addr, std::size_t size) {
    if (size == 0) {
        return true;
    }
    // Collect active overlapping reports under cache_mutex. If two live reports overlap each
    // other, fall back to ordered fence retirement (RequestGuestHostSync) so an older report
    // in page_overflow can never semi-flush over a newer one, unless the newest one holds a
    // known value that replaces the others.
    struct PendingEntry {
        QueryLocation loc;
        uint64_t begin;
        uint64_t end;
        bool is_newest; ///< Last report written at its start address
    };
    boost::container::small_vector<PendingEntry, 4> entries;
    const uint64_t addr_begin = addr;
    const uint64_t addr_end = addr_begin + size;
    const uint64_t first_page =
        (addr_begin >= 16 ? (addr_begin - 16) : 0) >> Core::DEVICE_PAGEBITS;
    const uint64_t page_end = (addr_end - 1) >> Core::DEVICE_PAGEBITS;
    std::scoped_lock lock(cache_mutex);
    const auto consider = [&](QueryLocation loc, bool is_newest) {
        QueryBase* const query_base = impl->ObtainQuery(loc);
        if (query_base == nullptr || query_base->IsAsyncInvalidated() ||
            query_base->IsAsyncPublished() || query_base->IsFullyMasked() ||
            True(query_base->flags & QueryFlagBits::IsInvalidated)) {
            return;
        }
        const uint64_t q_begin = query_base->guest_address;
        const uint64_t q_end = q_begin + query_base->ReportSize();
        if (q_begin >= addr_end || addr_begin >= q_end) {
            return;
        }
        entries.push_back(PendingEntry{loc, q_begin, q_end, is_newest});
    };
    for (uint64_t page = first_page; page <= page_end; ++page) {
        if (const typename ContentCache::iterator it = cached_queries.find(page);
            it != cached_queries.end()) {
            const uint64_t page_start = page << Core::DEVICE_PAGEBITS;
            for (const std::pair<const uint32_t, QueryLocation>& entry : it->second) {
                const uint64_t cache_begin = page_start + entry.first;
                if (cache_begin >= addr_end || cache_begin + 16 <= addr_begin) {
                    continue;
                }
                consider(entry.second, true);
            }
        }
        if (const auto oit = impl->page_overflow.find(page); oit != impl->page_overflow.end()) {
            for (const std::pair<const uint32_t, QueryLocation>& entry : oit->second) {
                consider(entry.second, false);
            }
        }
    }
    if (entries.size() > 1) {
        for (const PendingEntry& entry : entries) {
            if (entry.is_newest && ReplaceOlderResults(entry.loc, entries, addr, size)) {
                return true;
            }
        }
        for (size_t i = 0; i < entries.size(); ++i) {
            for (size_t j = i + 1; j < entries.size(); ++j) {
                if (entries[i].begin < entries[j].end && entries[j].begin < entries[i].end) {
                    return false;
                }
            }
        }
    }
    bool awaits_gpu = false;
    for (const PendingEntry& entry : entries) {
        awaits_gpu |= SemiFlushQueryDirty(entry.loc);
    }
    return !awaits_gpu;
}

template <typename Traits>
template <typename Entries>
bool QueryCacheBase<Traits>::ReplaceOlderResults(QueryLocation newest, const Entries& entries,
                                                 DAddr addr, size_t size) {
    const QueryBase* const newest_query = impl->ObtainQuery(newest);
    if (!newest_query->HoldsKnownValue(addr, size)) {
        return false;
    }
    for (const typename Entries::value_type& entry : entries) {
        if (!newest_query->ReplacesValueOf(*impl->ObtainQuery(entry.loc))) {
            return false;
        }
    }
    {
        // The fencing thread still retires the older reports: it must not write their values
        // over the newest one.
        std::scoped_lock wb_lock(impl->writeback_mutex);
        for (const typename Entries::value_type& entry : entries) {
            if (entry.loc.raw != newest.raw) {
                impl->ObtainQuery(entry.loc)->MaskOverlappingBytes(newest_query->guest_address,
                                                                  newest_query->ValueSize());
            }
        }
    }
    return !SemiFlushQueryDirty(newest);
}

template <typename Traits>
bool QueryCacheBase<Traits>::IsRegionGpuModified(DAddr addr, size_t size) {
    bool result = false;
    IterateCache<false>(addr, size, [this, &result](QueryLocation location) {
        result |= IsQueryDirty(location);
        return result;
    });
    return result;
}

template <typename Traits>
void QueryCacheBase<Traits>::InvalidateRegion(DAddr addr, std::size_t size,
                                               bool deferred_payloads_only) {
    // A partial store cancels the comparison, but subsequent stores must still mask
    // individual bytes until the fence retires. Do not use the ticket list as this probe.
    if (deferred_payloads_only && impl->deferred_payloads.load(std::memory_order_acquire) == 0) {
        return;
    }
    // Every report stays tracked here until its writeback is done and it is unregistered.
    if (size == 0 || !coherence_manager ||
        !coherence_manager->AnyQueryActiveAsyncPages(addr, size)) [[likely]] {
        return;
    }
    bool invalidated_any = false;
    const uint64_t addr_begin = addr;
    const uint64_t addr_end = addr_begin + size;
    // Include the previous page when addr_begin lies in its first 12 bytes, so a 16-byte
    // timestamp report crossing the page boundary is still covered.
    const uint64_t first_page =
        (addr_begin >= 16 ? (addr_begin - 16) : 0) >> Core::DEVICE_PAGEBITS;
    const uint64_t page_end = (addr_end - 1) >> Core::DEVICE_PAGEBITS;
    {
        std::scoped_lock lock(cache_mutex);
        impl->pending_payloads.Invalidate(addr, size);
        const auto apply_invalidation = [&](QueryLocation loc) -> bool {
            QueryBase* const query_base = impl->ObtainQuery(loc);
            if (query_base == nullptr) {
                return true;
            }
            if (deferred_payloads_only && !True(query_base->flags & QueryFlagBits::DeferredPayload)) {
                return false;
            }
            const uint64_t q_begin = query_base->guest_address;
            const uint64_t q_size = query_base->ReportSize();
            if (q_begin >= addr_end || addr_begin >= q_begin + q_size) {
                return false;
            }
            invalidated_any = true;
            const bool full_cover = addr_begin <= q_begin && addr_end >= q_begin + q_size;
            if (full_cover) {
                InvalidateQuery(loc);
                return true;
            }
            // Partial write (e.g. overwriting only a 16-byte report's timestamp): mask just
            // the overwritten bytes and preserve unaffected value bytes.
            if (query_base->MaskOverlappingBytes(addr_begin, size)) {
                InvalidateQuery(loc);
                return true;
            }
            pending_results.MaskBytes(q_begin, loc.raw, addr_begin, size);
            return false;
        };
        for (uint64_t page = first_page; page <= page_end; ++page) {
            if (const typename ContentCache::iterator it = cached_queries.find(page);
                it != cached_queries.end()) {
                const uint64_t page_start = page << Core::DEVICE_PAGEBITS;
                ContentPage& contents = it->second;
                for (typename ContentPage::iterator qit = contents.begin();
                     qit != contents.end();) {
                    const uint64_t cache_begin = page_start + qit->first;
                    if (cache_begin >= addr_end || cache_begin + 16 <= addr_begin) {
                        ++qit;
                        continue;
                    }
                    if (apply_invalidation(qit->second)) {
                        qit = contents.erase(qit);
                    } else {
                        ++qit;
                    }
                }
            }
            if (const auto oit = impl->page_overflow.find(page);
                oit != impl->page_overflow.end()) {
                auto& overflow = oit->second;
                for (auto qit = overflow.begin(); qit != overflow.end();) {
                    if (apply_invalidation(qit->second)) {
                        qit = overflow.erase(qit);
                    } else {
                        ++qit;
                    }
                }
                if (overflow.empty()) {
                    impl->page_overflow.erase(oit);
                }
            }
        }
        if (invalidated_any) {
            // Publish barrier presence before releasing cache_mutex so any concurrent invalidator
            // on the same region also waits for the in-flight writeback to drain.
            impl->pending_invalidate_barriers.fetch_add(1, std::memory_order_acq_rel);
        }
    }
    if (invalidated_any) {
        {
            std::scoped_lock wb_lock(impl->writeback_mutex);
        }
        impl->pending_invalidate_barriers.fetch_sub(1, std::memory_order_release);
    } else if (impl->pending_invalidate_barriers.load(std::memory_order_acquire) != 0) {
        std::scoped_lock wb_lock(impl->writeback_mutex);
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::InvalidateQuery(QueryCacheBase<Traits>::QueryLocation location) {
    QueryBase* query_base = impl->ObtainQuery(location);
    if (!query_base) {
        return;
    }
    query_base->MarkAsyncInvalidated();
    pending_results.Cancel(query_base->guest_address, location.raw);
}

template <typename Traits>
bool QueryCacheBase<Traits>::IsQueryDirty(QueryCacheBase<Traits>::QueryLocation location) {
    QueryBase* query_base = impl->ObtainQuery(location);
    if (!query_base) {
        return false;
    }
    // A report whose bytes were all overwritten by newer ones writes nothing back.
    return True(query_base->flags & QueryFlagBits::IsHostManaged) &&
           False(query_base->flags & QueryFlagBits::IsGuestSynced) &&
           !query_base->IsAsyncInvalidated() && !query_base->IsFullyMasked();
}

template <typename Traits>
bool QueryCacheBase<Traits>::SemiFlushQueryDirty(QueryCacheBase<Traits>::QueryLocation location) {
    QueryBase* query_base = impl->ObtainQuery(location);
    if (!query_base) {
        return false;
    }
    std::scoped_lock wb_lock(impl->writeback_mutex);
    if (query_base->IsAsyncInvalidated() || query_base->IsAsyncPublished() ||
        query_base->IsFullyMasked() || True(query_base->flags & QueryFlagBits::IsInvalidated)) {
        return false;
    }
    if (query_base->IsFinalValueSynced() &&
        False(query_base->flags & QueryFlagBits::IsGuestSynced)) {
        const uint16_t skip_mask = query_base->SkipByteMask();
        const bool with_timestamp = True(query_base->flags & QueryFlagBits::HasTimestamp);
        const uint16_t value_mask = with_timestamp ? 0x00FFU : 0x000FU;
        if ((skip_mask & value_mask) == value_mask) {
            return false;
        }
        uint8_t* ptr = impl->device_memory.template GetPointer<uint8_t>(query_base->guest_address);
        if (ptr == nullptr) [[unlikely]] {
            return false;
        }
        if (with_timestamp) {
            if ((skip_mask & 0x00FFU) == 0) [[likely]] {
                std::memcpy(ptr, &query_base->value, sizeof(query_base->value));
            } else {
                WriteUnmaskedBytes(ptr, reinterpret_cast<const uint8_t*>(&query_base->value),
                                   static_cast<uint16_t>(skip_mask & 0x00FFU), sizeof(query_base->value));
            }
            return false;
        }
        uint32_t value_l = static_cast<uint32_t>(query_base->value);
        if ((skip_mask & 0x000FU) == 0) [[likely]] {
            std::memcpy(ptr, &value_l, sizeof(value_l));
        } else {
            WriteUnmaskedBytes(ptr, reinterpret_cast<const uint8_t*>(&value_l),
                               static_cast<uint16_t>(skip_mask & 0x000FU), sizeof(value_l));
        }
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
