// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "common/alignment.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/query_cache/query_cache.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/renderer_metal/mtl_query_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"

namespace Metal {

using VideoCommon::QueryFlagBits;
using VideoCommon::QueryType;

namespace {

constexpr uint32_t VISIBILITY_SLOTS = 16384;

struct HostSyncValues {
    DAddr address;
    size_t size;
    size_t offset;

    static constexpr bool GeneratesBaseBuffer = false;
};

class MetalOcclusionQuery : public VideoCommon::QueryBase {
public:
    MetalOcclusionQuery()
        : VideoCommon::QueryBase(0, QueryFlagBits::IsHostManaged | QueryFlagBits::IsOrphan, 0) {}

    MetalOcclusionQuery(bool has_timestamp, DAddr address, uint64_t first_slot_, uint64_t end_slot_,
                        uint64_t query_tick_)
        : VideoCommon::QueryBase(address, QueryFlagBits::IsHostManaged, 0),
          first_slot{first_slot_}, end_slot{end_slot_}, query_tick{query_tick_} {
        if (has_timestamp) {
            flags |= QueryFlagBits::HasTimestamp;
        }
    }

    uint64_t first_slot{};
    uint64_t end_slot{};
    uint64_t query_tick{};
};

class SamplesStreamer : public VideoCommon::SimpleStreamer<MetalOcclusionQuery> {
public:
    explicit SamplesStreamer(size_t id_, QueryCacheRuntime& runtime_,
                             VideoCore::RasterizerInterface* rasterizer_,
                             BufferCache& buffer_cache_, const Device& device_,
                             Scheduler& scheduler_)
        : SimpleStreamer(id_), runtime{runtime_}, rasterizer{rasterizer_},
          buffer_cache{buffer_cache_}, device{device_}, scheduler{scheduler_} {}

    ~SamplesStreamer() override {
        if (visibility_buffer) {
            scheduler.KeepAlive(visibility_buffer.get(), visibility_buffer.get());
        }
    }

    void StartCounter() override {
        zpass_enabled = true;
        if (!occlusion_used) {
            occlusion_used = true;
            EnsureVisibilityBuffer();
        }
    }

    void PauseCounter() override {
        zpass_enabled = false;
    }

    void CloseCounter() override {
        zpass_enabled = false;
    }

    void ResetCounter() override {
        visibility_first = visibility_next;
        visibility_current = ~0ull;
    }

    [[nodiscard]] bool IsZPassEnabled() const noexcept {
        return zpass_enabled;
    }

    [[nodiscard]] MTL::Buffer* VisibilityBuffer() const noexcept {
        return visibility_buffer.get();
    }

    void BeginPassVisibility(RenderPassState& pass) {
        if (!occlusion_used) {
            return;
        }
        EnsureVisibilityBuffer();
        pass.visibility_buffer = visibility_buffer.get();
    }

    void PrepareCountingSlot() {
        const uint64_t pass = scheduler.PassSerial();
        if (visibility_current != ~0ull && visibility_current_pass == pass) {
            return;
        }
        const uint64_t slot = visibility_next;
        if (slot < VISIBILITY_SLOTS) {
            return;
        }
        const uint32_t index = static_cast<uint32_t>(slot % VISIBILITY_SLOTS);
        if (HasPendingSlotAtOrBefore(slot - VISIBILITY_SLOTS)) {
            rasterizer->ReleaseFences(true);
        }
        const uint64_t slot_tick = visibility_slot_tick[index];
        if (!scheduler.IsFree(slot_tick)) {
            scheduler.Wait(slot_tick);
        }
    }

    [[nodiscard]] uint32_t CountingSlot() {
        const uint64_t pass = scheduler.PassSerial();
        if (visibility_current != ~0ull && visibility_current_pass == pass) {
            return static_cast<uint32_t>(visibility_current % VISIBILITY_SLOTS);
        }
        const uint64_t slot = visibility_next++;
        const uint32_t index = static_cast<uint32_t>(slot % VISIBILITY_SLOTS);
        if (slot >= VISIBILITY_SLOTS) {
            if (HasPendingSlotAtOrBefore(slot - VISIBILITY_SLOTS)) {
                rasterizer->ReleaseFences(true);
            }
            const uint64_t slot_tick = visibility_slot_tick[index];
            if (!scheduler.IsFree(slot_tick)) {
                scheduler.Wait(slot_tick);
            }
        }
        visibility_slot_tick[index] = scheduler.CurrentTick();
        static_cast<uint64_t*>(visibility_buffer->contents())[index] = 0;
        visibility_current = slot;
        visibility_current_pass = pass;
        return index;
    }

    /// Sum of a range whose GPU work is done, empty once the ring reused one of its slots.
    [[nodiscard]] std::optional<uint64_t> CompletedSum(uint64_t first, uint64_t end) const noexcept {
        if (!visibility_buffer || end < first || visibility_next - first > VISIBILITY_SLOTS) {
            return std::nullopt;
        }
        return SumSlots(first, end);
    }

    [[nodiscard]] uint64_t ReportValue(const MetalOcclusionQuery& query) const noexcept {
        if (query.IsFinalValueSynced() || !visibility_buffer || query.end_slot <= query.first_slot) {
            return query.value;
        }
        return SumSlots(query.first_slot, query.end_slot);
    }

    void NoteVisibilitySlotTick(uint32_t slot, uint64_t tick) {
        if (slot < visibility_slot_tick.size()) {
            visibility_slot_tick[slot] = std::max(visibility_slot_tick[slot], tick);
        }
    }

    void HoldSlotsUntilTick(uint64_t first, uint64_t end, uint64_t tick) {
        if (visibility_slot_tick.empty()) {
            return;
        }
        for (uint64_t slot = first; slot < end; ++slot) {
            uint64_t& slot_tick = visibility_slot_tick[static_cast<uint32_t>(slot % VISIBILITY_SLOTS)];
            slot_tick = std::max(slot_tick, tick);
        }
    }

    size_t WriteCounter(DAddr address, bool has_timestamp, [[maybe_unused]] uint32_t value,
                        [[maybe_unused]] std::optional<uint32_t> subreport) override {
        const uint64_t first = visibility_first;
        const uint64_t end = visibility_next;
        visibility_current = ~0ull;

        if (!occlusion_used || first == end) {
            const size_t id = BuildQuery(has_timestamp, address, 0ull, 0ull, 0ull);
            MetalOcclusionQuery* const query = GetQuery(id);
            query->value = 0;
            query->MarkFinalValueSynced();
            pending_sync.push_back(id);
            return id;
        }

        const uint64_t last_slot_tick = visibility_slot_tick[(end - 1) % VISIBILITY_SLOTS];
        const uint64_t current_tick = scheduler.CurrentTick();
        const uint64_t query_tick =
            (last_slot_tick != 0 && last_slot_tick <= current_tick) ? last_slot_tick : current_tick;

        const size_t id = BuildQuery(has_timestamp, address, first, end, query_tick);
        MetalOcclusionQuery* const query = GetQuery(id);

        if (visibility_buffer && scheduler.IsFree(query_tick)) {
            query->value = SumSlots(first, end);
            query->MarkFinalValueSynced();
            pending_sync.push_back(id);
            return id;
        }

        pending_sync.push_back(id);
        pending_flush_queries.push_back(id);
        pending_flush_min_first = std::min(pending_flush_min_first, first);
        return id;
    }

    bool HasPendingSync() const override {
        return !pending_sync.empty();
    }

    void SyncWrites() override {
        if (pending_sync.empty()) {
            return;
        }
        struct WaitQuery {
            MetalOcclusionQuery* query;
            uint64_t bytes;
        };
        std::vector<VideoCommon::SyncValuesStruct> cpu_values;
        std::vector<HostSyncValues> gpu_values;
        std::vector<std::pair<uint64_t, uint64_t>> gpu_slot_ranges;
        std::vector<WaitQuery> wait_queries;
        uint64_t max_wait_tick = 0;
        {
            std::scoped_lock lock{buffer_cache.mutex};
            for (const size_t q : pending_sync) {
                MetalOcclusionQuery* const query = GetQuery(q);
                if (query == nullptr || query->IsAsyncRewritten() || query->IsAsyncInvalidated() ||
                    True(query->flags & QueryFlagBits::IsRewritten) ||
                    True(query->flags & QueryFlagBits::IsInvalidated)) {
                    continue;
                }
                const uint64_t bytes = True(query->flags & QueryFlagBits::HasTimestamp) ? 8ull : 4ull;
                if (!buffer_cache.IsRegionRegistered(query->guest_address, bytes)) {
                    continue;
                }
                if (query->IsFinalValueSynced()) {
                    query->flags |= QueryFlagBits::IsHostSynced;
                    cpu_values.push_back(VideoCommon::SyncValuesStruct{
                        .address = query->guest_address,
                        .value = query->value,
                        .size = bytes,
                    });
                } else if (visibility_buffer && query->end_slot == query->first_slot + 1) {
                    query->flags |= QueryFlagBits::IsHostSynced;
                    gpu_values.push_back(HostSyncValues{
                        .address = query->guest_address,
                        .size = static_cast<size_t>(bytes),
                        .offset = static_cast<size_t>((query->first_slot % VISIBILITY_SLOTS) *
                                                      sizeof(uint64_t)),
                    });
                    gpu_slot_ranges.emplace_back(query->first_slot, query->end_slot);
                } else if (visibility_buffer) {
                    max_wait_tick = std::max(max_wait_tick, query->query_tick);
                    wait_queries.push_back(WaitQuery{.query = query, .bytes = bytes});
                }
            }
        }
        pending_sync.clear();
        if (!wait_queries.empty()) {
            // Wait outside buffer_cache.mutex so multi-pass occlusion sync never stalls cache locks.
            if (max_wait_tick != 0 && !scheduler.IsFree(max_wait_tick)) {
                scheduler.Wait(max_wait_tick);
            }
            for (const WaitQuery& entry : wait_queries) {
                MetalOcclusionQuery* const query = entry.query;
                query->value = SumSlots(query->first_slot, query->end_slot);
                query->MarkFinalValueSynced();
                query->flags |= QueryFlagBits::IsHostSynced;
                cpu_values.push_back(VideoCommon::SyncValuesStruct{
                    .address = query->guest_address,
                    .value = query->value,
                    .size = entry.bytes,
                });
            }
        }
        if (!cpu_values.empty()) {
            runtime.SyncValues<VideoCommon::SyncValuesStruct>(cpu_values);
        }
        if (!gpu_values.empty()) {
            runtime.SyncValues<HostSyncValues>(gpu_values, visibility_buffer.get());
            const uint64_t tick = scheduler.CurrentTick();
            for (const std::pair<uint64_t, uint64_t>& range : gpu_slot_ranges) {
                HoldSlotsUntilTick(range.first, range.second, tick);
            }
        }
    }

    bool HasUnsyncedQueries() const override {
        return !pending_flush_queries.empty();
    }

    void PushUnsyncedQueries() override {
        std::scoped_lock lk(flush_guard);
        pending_flush_sets.push_back(FlushBatch{
            .queries = std::move(pending_flush_queries),
            .min_first_slot = std::exchange(pending_flush_min_first, NO_PENDING_SLOT),
        });
        pending_flush_queries.clear();
    }

    void PopUnsyncedQueries() override {
        std::vector<size_t> current_flush_queries;
        {
            std::scoped_lock lk(flush_guard);
            current_flush_queries = std::move(pending_flush_sets.front().queries);
            pending_flush_sets.pop_front();
        }
        for (const size_t q : current_flush_queries) {
            MetalOcclusionQuery* const query = GetQuery(q);
            if (query == nullptr || query->IsFinalValueSynced()) {
                continue;
            }
            if (visibility_buffer && query->end_slot > query->first_slot) {
                query->value = SumSlots(query->first_slot, query->end_slot);
            } else {
                query->value = 0;
            }
            query->MarkFinalValueSynced();
        }
    }

private:
    static constexpr uint64_t NO_PENDING_SLOT = std::numeric_limits<uint64_t>::max();

    struct FlushBatch {
        std::vector<size_t> queries;
        uint64_t min_first_slot;
    };

    void EnsureVisibilityBuffer() {
        if (visibility_buffer) {
            return;
        }
        visibility_buffer = Adopt(device.GetDevice()->newBuffer(
            VISIBILITY_SLOTS * sizeof(uint64_t), MTL::ResourceStorageModeShared));
        if (visibility_buffer) {
            visibility_buffer->setLabel(MTLSTR("nxemu occlusion counts"));
            std::memset(visibility_buffer->contents(), 0, VISIBILITY_SLOTS * sizeof(uint64_t));
            visibility_slot_tick.assign(VISIBILITY_SLOTS, 0);
            device.AddResidentAllocation(visibility_buffer.get());
            device.CommitResidency();
        }
    }

    [[nodiscard]] uint64_t SumSlots(uint64_t first, uint64_t end) const noexcept {
        const uint64_t* const slots = static_cast<const uint64_t*>(visibility_buffer->contents());
        uint64_t total = 0;
        for (uint64_t slot = first; slot < end; ++slot) {
            total += slots[slot % VISIBILITY_SLOTS];
        }
        return total;
    }

    [[nodiscard]] bool HasPendingSlotAtOrBefore(uint64_t limit_slot) {
        if (pending_flush_min_first <= limit_slot) {
            return true;
        }
        std::scoped_lock lk(flush_guard);
        for (const FlushBatch& batch : pending_flush_sets) {
            if (batch.min_first_slot <= limit_slot) {
                return true;
            }
        }
        return false;
    }

    QueryCacheRuntime& runtime;
    VideoCore::RasterizerInterface* rasterizer;
    BufferCache& buffer_cache;
    const Device& device;
    Scheduler& scheduler;

    Owned<MTL::Buffer> visibility_buffer;
    std::vector<uint64_t> visibility_slot_tick;
    uint64_t visibility_next{};
    uint64_t visibility_first{};
    uint64_t visibility_current{~0ull};
    uint64_t visibility_current_pass{};
    bool occlusion_used{};
    bool zpass_enabled{};

    std::vector<size_t> pending_sync;
    std::vector<size_t> pending_flush_queries;
    /// Oldest slot pending_flush_queries reads
    uint64_t pending_flush_min_first{NO_PENDING_SLOT};
    std::deque<FlushBatch> pending_flush_sets;
    Common::NamedMutex flush_guard{"metal query stream flushes"};
};

class XfbCounterStreamer : public VideoCommon::SimpleStreamer<VideoCommon::GuestQuery> {
public:
    XfbCounterStreamer(size_t id_, QueryCacheRuntime& runtime_, QueryType query_type_)
        : SimpleStreamer(id_), runtime{runtime_}, query_type{query_type_} {}

    void SetCallbacks(QueryCacheRuntime::XfbReadCallback read_cb_,
                      QueryCacheRuntime::XfbResetCallback reset_cb_) {
        read_cb = std::move(read_cb_);
        reset_cb = std::move(reset_cb_);
    }

    void ResetCounter() override {
        if (reset_cb) {
            reset_cb(query_type);
        }
    }

    size_t WriteCounter(DAddr address, bool has_timestamp, [[maybe_unused]] uint32_t value,
                        std::optional<uint32_t> subreport) override {
        const uint32_t stream = subreport.value_or(0) & 3u;
        const uint64_t counter = read_cb ? read_cb(query_type, stream) : 0ull;
        const size_t new_id = BuildQuery(has_timestamp, address, counter);
        VideoCommon::GuestQuery* const query = GetQuery(new_id);
        query->flags |= QueryFlagBits::IsHostSynced;
        // Sync immediately into BufferCache so a following DrawIndirectByteCount sees the count
        // without requiring an intervening WFI.
        std::array<VideoCommon::SyncValuesStruct, 1> immediate{{
            VideoCommon::SyncValuesStruct{
                .address = address,
                .value = counter,
                .size = has_timestamp ? 8ull : 4ull,
            },
        }};
        runtime.SyncValues<VideoCommon::SyncValuesStruct>(immediate);
        return new_id;
    }

private:
    QueryCacheRuntime& runtime;
    QueryType query_type;
    QueryCacheRuntime::XfbReadCallback read_cb;
    QueryCacheRuntime::XfbResetCallback reset_cb;
};

struct GpuPredicate {
    bool active{false};
    bool cpu_resolved{false};
    bool cpu_result{true};
    const void* engine{};
    VideoCommon::IR::Predicate::Mode mode{};
    GPUVAddr condition_addr{};
    DAddr condition_cpu_addr{};
    bool from_buffer{false};
    DAddr predicate_cpu_addr{};
    uint32_t predicate_bytes{};
    bool a_from_gpu{false};
    bool a_is_64bit{true};
    uint64_t a_first_slot{};
    uint64_t a_end_slot{};
    uint64_t a_cpu_value{};
    bool b_from_gpu{false};
    bool b_is_64bit{true};
    uint64_t b_first_slot{};
    uint64_t b_end_slot{};
    uint64_t b_cpu_value{};
    uint64_t wait_tick{};
};

} // namespace

struct QueryCacheRuntimeImpl {
    QueryCacheRuntimeImpl(QueryCacheRuntime& runtime, VideoCore::RasterizerInterface* rasterizer_,
                          Tegra::MaxwellDeviceMemoryManager& device_memory_,
                          BufferCache& buffer_cache_, const Device& device_, Scheduler& scheduler_,
                          StagingBufferPool& staging_pool_)
        : rasterizer{rasterizer_}, device_memory{device_memory_}, buffer_cache{buffer_cache_},
          device{device_}, scheduler{scheduler_}, staging_pool{staging_pool_},
          guest_streamer(static_cast<size_t>(QueryType::Payload), runtime),
          sample_streamer(static_cast<size_t>(QueryType::ZPassPixelCount64), runtime, rasterizer_,
                          buffer_cache_, device_, scheduler_),
          xfb_bytes_streamer(static_cast<size_t>(QueryType::StreamingByteCount), runtime,
                             QueryType::StreamingByteCount),
          xfb_primitives_streamer(static_cast<size_t>(QueryType::StreamingPrimitivesSucceeded),
                                  runtime, QueryType::StreamingPrimitivesSucceeded),
          xfb_overflow_streamer(
              static_cast<size_t>(QueryType::StreamingPrimitivesNeededMinusSucceeded), runtime, 0u) {}

    [[nodiscard]] bool ResolveBufferPredicate(MTL::Buffer*& out_buffer, uint32_t& out_offset) {
        std::scoped_lock lock{buffer_cache.mutex};
        const std::pair<Buffer*, uint32_t> binding = buffer_cache.ObtainCPUBuffer(
            gpu_predicate.predicate_cpu_addr, gpu_predicate.predicate_bytes,
            VideoCommon::ObtainBufferSynchronize::FullSynchronize,
            VideoCommon::ObtainBufferOperation::DoNothing);
        Buffer* const buffer = binding.first;
        const uint32_t offset = binding.second;
        if (buffer == nullptr || buffer->Handle() == nullptr || (offset & 3u) != 0u) {
            return false;
        }
        out_buffer = buffer->Handle();
        out_offset = offset;
        if (scheduler.IsBufferWritten(out_buffer)) {
            scheduler.Flush();
        }
        return true;
    }

    [[nodiscard]] uint64_t ReadGuestU64Unsafe(DAddr addr) const noexcept {
        uint64_t value = 0;
        const uint8_t* const ptr = device_memory.GetPointer<uint8_t>(addr);
        if (ptr != nullptr) {
            std::memcpy(&value, ptr, sizeof(value));
        }
        return value;
    }

    [[nodiscard]] bool TrySetupBufferPredicate(DAddr cpu_addr, uint32_t pred_bytes,
                                               VideoCommon::IR::Predicate::Mode mode,
                                               GPUVAddr condition_addr) {
        if (cpu_addr == 0 || !buffer_cache.runtime.GetIndexPass().HasConditionalDraw()) {
            return false;
        }
        std::scoped_lock lock{buffer_cache.mutex};
        if (!buffer_cache.IsRegionGpuModified(cpu_addr, pred_bytes)) {
            return false;
        }
        const std::pair<Buffer*, uint32_t> binding = buffer_cache.ObtainCPUBuffer(
            cpu_addr, pred_bytes, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
            VideoCommon::ObtainBufferOperation::DoNothing);
        Buffer* const buffer = binding.first;
        const uint32_t offset = binding.second;
        if (buffer == nullptr || buffer->Handle() == nullptr || (offset & 3u) != 0u) {
            return false;
        }
        gpu_predicate = GpuPredicate{
            .active = true,
            .cpu_resolved = false,
            .cpu_result = true,
            .engine = maxwell3d,
            .mode = mode,
            .condition_addr = condition_addr,
            .condition_cpu_addr = cpu_addr,
            .from_buffer = true,
            .predicate_cpu_addr = cpu_addr,
            .predicate_bytes = pred_bytes,
            .wait_tick = 0u,
        };
        return true;
    }

    /// Evaluates a predicate from its visibility slots once the GPU has written them, with the
    /// rules of conditional_draw_args. Writing the reports to guest memory instead would wait for
    /// every fence already queued, not only for the submission these slots belong to.
    [[nodiscard]] std::optional<bool> EvaluateCompletedSlots() const {
        const GpuPredicate& predicate = gpu_predicate;
        if (predicate.from_buffer || !scheduler.IsFree(predicate.wait_tick)) {
            return std::nullopt;
        }
        const auto resolve = [this](bool from_gpu, bool is_64bit, uint64_t first, uint64_t end,
                                    uint64_t cpu_value) -> std::optional<uint64_t> {
            if (!from_gpu) {
                return cpu_value;
            }
            const std::optional<uint64_t> sum = sample_streamer.CompletedSum(first, end);
            if (!sum || is_64bit) {
                return sum;
            }
            return (cpu_value & 0xFFFFFFFF00000000ull) | (*sum & 0xFFFFFFFFull);
        };
        const std::optional<uint64_t> a = resolve(predicate.a_from_gpu, predicate.a_is_64bit,
                                                  predicate.a_first_slot, predicate.a_end_slot,
                                                  predicate.a_cpu_value);
        const std::optional<uint64_t> b = resolve(predicate.b_from_gpu, predicate.b_is_64bit,
                                                  predicate.b_first_slot, predicate.b_end_slot,
                                                  predicate.b_cpu_value);
        if (!a || !b) {
            return std::nullopt;
        }
        using Mode = VideoCommon::IR::Predicate::Mode;
        switch (predicate.mode) {
        case Mode::Conditional:
            return static_cast<uint32_t>(*a) != 0u && (*a >> 32) != 0u;
        case Mode::IfEqual:
            return *a == *b;
        case Mode::IfNotEqual:
            return *a != *b;
        default:
            return true;
        }
    }

    [[nodiscard]] const MetalOcclusionQuery* PendingOcclusionFor(
        const VideoCommon::LookupData& object, bool& out_misaligned) const noexcept {
        VideoCommon::QueryBase* const base = object.found_query;
        if (base == nullptr || base->IsAsyncInvalidated()) {
            return nullptr;
        }
        // Once written, guest memory decides: the CPU may have changed it since
        if (False(base->flags & QueryFlagBits::IsHostManaged) || base->IsFinalValueSynced() ||
            base->IsReadPublished()) {
            return nullptr;
        }
        if (base->guest_address != object.address) {
            out_misaligned = true;
            return nullptr;
        }
        return static_cast<const MetalOcclusionQuery*>(base);
    }

    VideoCore::RasterizerInterface* rasterizer;
    Tegra::MaxwellDeviceMemoryManager& device_memory;
    BufferCache& buffer_cache;
    const Device& device;
    Scheduler& scheduler;
    StagingBufferPool& staging_pool;

    VideoCommon::GuestStreamer<QueryCacheParams> guest_streamer;
    SamplesStreamer sample_streamer;
    XfbCounterStreamer xfb_bytes_streamer;
    XfbCounterStreamer xfb_primitives_streamer;
    VideoCommon::StubStreamer<QueryCacheParams> xfb_overflow_streamer;

    Tegra::Engines::Maxwell3D* maxwell3d{};
    VideoCommon::IR::Predicate current_predicate{};
    GpuPredicate gpu_predicate{};
};

QueryCacheRuntime::QueryCacheRuntime(VideoCore::RasterizerInterface* rasterizer,
                                     Tegra::MaxwellDeviceMemoryManager& device_memory,
                                     BufferCache& buffer_cache, const Device& device,
                                     Scheduler& scheduler, StagingBufferPool& staging_pool)
    : impl{std::make_unique<QueryCacheRuntimeImpl>(*this, rasterizer, device_memory, buffer_cache,
                                                   device, scheduler, staging_pool)} {}

QueryCacheRuntime::~QueryCacheRuntime() = default;

void QueryCacheRuntime::Bind3DEngine(Tegra::Engines::Maxwell3D* maxwell3d) {
    impl->maxwell3d = maxwell3d;
}

void QueryCacheRuntime::SetCurrentPredicate(const VideoCommon::IR::Predicate& predicate) noexcept {
    impl->current_predicate = predicate;
}

void QueryCacheRuntime::SetXfbCallbacks(XfbReadCallback read_cb, XfbResetCallback reset_cb) {
    impl->xfb_bytes_streamer.SetCallbacks(read_cb, reset_cb);
    impl->xfb_primitives_streamer.SetCallbacks(std::move(read_cb), std::move(reset_cb));
}

VideoCommon::StreamerInterface* QueryCacheRuntime::GetStreamerInterface(QueryType query_type) {
    switch (query_type) {
    case QueryType::Payload:
        return &impl->guest_streamer;
    case QueryType::ZPassPixelCount64:
        return &impl->sample_streamer;
    case QueryType::StreamingByteCount:
        return &impl->xfb_bytes_streamer;
    case QueryType::StreamingPrimitivesNeeded:
    case QueryType::VtgPrimitivesOut:
    case QueryType::StreamingPrimitivesSucceeded:
        return &impl->xfb_primitives_streamer;
    case QueryType::StreamingPrimitivesNeededMinusSucceeded:
    case QueryType::TotalStreamingPrimitivesNeededMinusSucceeded:
        return &impl->xfb_overflow_streamer;
    default:
        return nullptr;
    }
}

void QueryCacheRuntime::Barriers([[maybe_unused]] bool is_prebarrier) {
    // Metal SyncValues handles its own encoders and barriers only when a destination is actually
    // registered in BufferCache, so unregistered CPU semaphores never split a TBDR render pass.
}

void QueryCacheRuntime::EndHostConditionalRendering() {
    impl->gpu_predicate = {};
}

void QueryCacheRuntime::PauseHostConditionalRendering() {}

void QueryCacheRuntime::ResumeHostConditionalRendering() {}

bool QueryCacheRuntime::HostConditionalRenderingCompareValue(VideoCommon::LookupData object_1,
                                                             [[maybe_unused]] bool qc_dirty) {
    impl->gpu_predicate = {};
    if (impl->maxwell3d == nullptr || object_1.address == 0) {
        return false;
    }
    const VideoCommon::IR::Predicate predicate = impl->current_predicate;
    bool misaligned = false;
    const MetalOcclusionQuery* const q0 = impl->PendingOcclusionFor(object_1, misaligned);
    if (q0 == nullptr) {
        if (misaligned) {
            return false;
        }
        return impl->TrySetupBufferPredicate(object_1.address, 8u, predicate.mode,
                                             predicate.address);
    }

    const bool slots_fit =
        q0->end_slot >= q0->first_slot && q0->end_slot - q0->first_slot <= VISIBILITY_SLOTS;
    if (!slots_fit || impl->sample_streamer.VisibilityBuffer() == nullptr ||
        !impl->buffer_cache.runtime.GetIndexPass().HasConditionalDraw()) {
        return false;
    }

    const bool is_64bit = True(q0->flags & QueryFlagBits::HasTimestamp);
    const uint64_t val_a = is_64bit ? 0ull : impl->ReadGuestU64Unsafe(object_1.address);
    impl->gpu_predicate = GpuPredicate{
        .active = true,
        .cpu_resolved = false,
        .cpu_result = true,
        .engine = impl->maxwell3d,
        .mode = predicate.mode,
        .condition_addr = predicate.address,
        .condition_cpu_addr = object_1.address,
        .a_from_gpu = true,
        .a_is_64bit = is_64bit,
        .a_first_slot = q0->first_slot,
        .a_end_slot = q0->end_slot,
        .a_cpu_value = val_a,
        .wait_tick = q0->query_tick,
    };
    return true;
}

bool QueryCacheRuntime::HostConditionalRenderingCompareValues(VideoCommon::LookupData object_1,
                                                              VideoCommon::LookupData object_2,
                                                              [[maybe_unused]] bool qc_dirty,
                                                              [[maybe_unused]] bool equal_check) {
    impl->gpu_predicate = {};
    if (impl->maxwell3d == nullptr || object_1.address == 0) {
        return false;
    }
    const VideoCommon::IR::Predicate predicate = impl->current_predicate;
    bool misaligned = false;
    const MetalOcclusionQuery* const q0 = impl->PendingOcclusionFor(object_1, misaligned);
    const MetalOcclusionQuery* const q1 = impl->PendingOcclusionFor(object_2, misaligned);
    if (q0 == nullptr && q1 == nullptr) {
        if (misaligned) {
            return false;
        }
        return impl->TrySetupBufferPredicate(object_1.address, 24u, predicate.mode,
                                             predicate.address);
    }

    const bool slots_fit =
        (q0 == nullptr ||
         (q0->end_slot >= q0->first_slot && q0->end_slot - q0->first_slot <= VISIBILITY_SLOTS)) &&
        (q1 == nullptr ||
         (q1->end_slot >= q1->first_slot && q1->end_slot - q1->first_slot <= VISIBILITY_SLOTS));
    if (misaligned || !slots_fit || impl->sample_streamer.VisibilityBuffer() == nullptr ||
        !impl->buffer_cache.runtime.GetIndexPass().HasConditionalDraw()) {
        return false;
    }

    const bool a_is_64bit = q0 != nullptr ? True(q0->flags & QueryFlagBits::HasTimestamp) : true;
    const bool b_is_64bit = q1 != nullptr ? True(q1->flags & QueryFlagBits::HasTimestamp) : true;
    const uint64_t val_a =
        (q0 == nullptr || !a_is_64bit) ? impl->ReadGuestU64Unsafe(object_1.address) : 0ull;
    const uint64_t val_b = (object_2.address != 0 && (q1 == nullptr || !b_is_64bit))
                               ? impl->ReadGuestU64Unsafe(object_2.address)
                               : 0ull;

    impl->gpu_predicate = GpuPredicate{
        .active = true,
        .cpu_resolved = false,
        .cpu_result = true,
        .engine = impl->maxwell3d,
        .mode = predicate.mode,
        .condition_addr = predicate.address,
        .condition_cpu_addr = object_1.address,
        .a_from_gpu = q0 != nullptr,
        .a_is_64bit = a_is_64bit,
        .a_first_slot = q0 != nullptr ? q0->first_slot : 0ull,
        .a_end_slot = q0 != nullptr ? q0->end_slot : 0ull,
        .a_cpu_value = val_a,
        .b_from_gpu = q1 != nullptr,
        .b_is_64bit = b_is_64bit,
        .b_first_slot = q1 != nullptr ? q1->first_slot : 0ull,
        .b_end_slot = q1 != nullptr ? q1->end_slot : 0ull,
        .b_cpu_value = val_b,
        .wait_tick = std::max(q0 != nullptr ? q0->query_tick : 0ull,
                              q1 != nullptr ? q1->query_tick : 0ull),
    };
    return true;
}

uint64_t QueryCacheRuntime::ReportTick(const VideoCommon::QueryBase& report) const noexcept {
    return report.IsFinalValueSynced() ? 0
                                       : static_cast<const MetalOcclusionQuery&>(report).query_tick;
}

bool QueryCacheRuntime::WaitReportTick(uint64_t tick) {
    constexpr std::chrono::milliseconds MAX_INLINE_WAIT{100};
    return impl->scheduler.TryWaitSubmitted(tick, MAX_INLINE_WAIT);
}

uint64_t QueryCacheRuntime::ReportValue(const VideoCommon::QueryBase& report) const noexcept {
    return impl->sample_streamer.ReportValue(static_cast<const MetalOcclusionQuery&>(report));
}

bool QueryCacheRuntime::IsZPassEnabled() const noexcept {
    return impl->sample_streamer.IsZPassEnabled();
}

void QueryCacheRuntime::BeginPassVisibility(RenderPassState& pass) {
    impl->sample_streamer.BeginPassVisibility(pass);
}

void QueryCacheRuntime::PrepareCountingSlot() {
    impl->sample_streamer.PrepareCountingSlot();
}

uint32_t QueryCacheRuntime::CountingSlot() {
    return impl->sample_streamer.CountingSlot();
}

void QueryCacheRuntime::NoteVisibilitySlotTick(uint32_t slot, uint64_t tick) {
    impl->sample_streamer.NoteVisibilitySlotTick(slot, tick);
}

void QueryCacheRuntime::ClearGpuPredicate() noexcept {
    impl->gpu_predicate = {};
}

bool QueryCacheRuntime::HasActiveGpuPredicate(const void* engine) const noexcept {
    return impl->gpu_predicate.active && impl->gpu_predicate.engine == engine;
}

bool QueryCacheRuntime::IsGpuPredicateCpuResolved() const noexcept {
    return impl->gpu_predicate.cpu_resolved;
}

bool QueryCacheRuntime::GpuPredicateCpuResult() const noexcept {
    return impl->gpu_predicate.cpu_result;
}

bool QueryCacheRuntime::IsGpuPredicateFromBuffer() const noexcept {
    return impl->gpu_predicate.from_buffer;
}

uint64_t QueryCacheRuntime::GpuPredicateWaitTick() const noexcept {
    return impl->gpu_predicate.wait_tick;
}

bool QueryCacheRuntime::EvaluateGpuPredicateOnCpu(
    Tegra::MemoryManager* gpu_memory, const void* engine,
    const std::function<void(DAddr, uint64_t)>& flush_queries) {
    GpuPredicate& predicate = impl->gpu_predicate;
    if (!predicate.active || predicate.engine != engine) {
        return true;
    }
    if (predicate.cpu_resolved) {
        return predicate.cpu_result;
    }
    if (const std::optional<bool> completed = impl->EvaluateCompletedSlots()) {
        predicate.cpu_resolved = true;
        predicate.cpu_result = *completed;
        return *completed;
    }
    if (!predicate.from_buffer && predicate.condition_cpu_addr != 0 && flush_queries) {
        flush_queries(predicate.condition_cpu_addr, 24u);
    }
    bool result = true;
    if (gpu_memory != nullptr) {
        std::array<uint32_t, 6> words{};
        if (predicate.from_buffer) {
            gpu_memory->ReadBlock(predicate.condition_addr, words.data(), sizeof(words));
        } else {
            gpu_memory->ReadBlockUnsafe(predicate.condition_addr, words.data(), sizeof(words));
        }
        using Mode = VideoCommon::IR::Predicate::Mode;
        switch (predicate.mode) {
        case Mode::Conditional:
            result = words[0] != 0u && words[1] != 0u;
            break;
        case Mode::IfEqual:
            result = words[0] == words[4] && words[1] == words[5];
            break;
        case Mode::IfNotEqual:
            result = words[0] != words[4] || words[1] != words[5];
            break;
        default:
            result = true;
            break;
        }
    }
    predicate.cpu_resolved = true;
    predicate.cpu_result = result;
    return result;
}

PatchedIndirect QueryCacheRuntime::MakePredicatedDraw(const DrawParams& params) {
    const GpuPredicate& predicate = impl->gpu_predicate;
    uint32_t flags = params.is_indexed ? 16u : 0u;
    MTL::Buffer* source = impl->sample_streamer.VisibilityBuffer();
    uint32_t source_offset = 0;
    if (predicate.from_buffer) {
        flags |= 32u;
        if (!impl->ResolveBufferPredicate(source, source_offset)) {
            return {};
        }
    } else {
        if (predicate.a_from_gpu) {
            flags |= 1u | (predicate.a_is_64bit ? 2u : 0u);
        }
        if (predicate.b_from_gpu) {
            flags |= 4u | (predicate.b_is_64bit ? 8u : 0u);
        }
    }
    const auto metal_conditional_mode =
        [](VideoCommon::IR::Predicate::Mode mode) noexcept -> uint32_t {
        switch (mode) {
        case VideoCommon::IR::Predicate::Mode::Conditional:
            return 2u;
        case VideoCommon::IR::Predicate::Mode::IfEqual:
            return 3u;
        case VideoCommon::IR::Predicate::Mode::IfNotEqual:
            return 4u;
        case VideoCommon::IR::Predicate::Mode::Disabled:
        default:
            return 0u;
        }
    };
    const ConditionalDrawParams arguments{
        .a_cpu_value = predicate.a_cpu_value,
        .b_cpu_value = predicate.b_cpu_value,
        .mode = metal_conditional_mode(predicate.mode),
        .flags = flags,
        .a_first_slot = static_cast<uint32_t>(predicate.a_first_slot % VISIBILITY_SLOTS),
        .a_slot_count = static_cast<uint32_t>(predicate.a_end_slot - predicate.a_first_slot),
        .b_first_slot = static_cast<uint32_t>(predicate.b_first_slot % VISIBILITY_SLOTS),
        .b_slot_count = static_cast<uint32_t>(predicate.b_end_slot - predicate.b_first_slot),
        .vis_mask = VISIBILITY_SLOTS - 1u,
        .draw_count = params.num_vertices,
        .num_instances = params.num_instances,
        .base_vertex = params.base_vertex,
        .base_instance = params.base_instance,
    };
    const PatchedIndirect result =
        impl->buffer_cache.runtime.GetIndexPass().MakeConditionalDrawArgs(source, arguments,
                                                                          source_offset);
    if (!result.valid || predicate.from_buffer) {
        return result;
    }
    const uint64_t tick = impl->scheduler.CurrentTick();
    if (predicate.a_from_gpu) {
        impl->sample_streamer.HoldSlotsUntilTick(predicate.a_first_slot, predicate.a_end_slot, tick);
    }
    if (predicate.b_from_gpu) {
        impl->sample_streamer.HoldSlotsUntilTick(predicate.b_first_slot, predicate.b_end_slot, tick);
    }
    return result;
}

template <typename SyncValuesType>
void QueryCacheRuntime::SyncValues(std::span<SyncValuesType> values, MTL::Buffer* base_src_buffer) {
    if (values.empty()) {
        return;
    }
    std::scoped_lock lock{impl->buffer_cache.mutex};
    struct PendingBlitCopy {
        MTL::Buffer* dst_buffer;
        uint32_t dst_offset;
        uint32_t src_offset;
        uint32_t size;
        Buffer* cache_buffer;
        uint32_t cache_offset;
    };
    std::vector<PendingBlitCopy> blit_copies;
    std::vector<uint8_t> staging_bytes;

    for (const SyncValuesType& sync_val : values) {
        if (sync_val.size == 0 ||
            !impl->buffer_cache.IsRegionRegistered(sync_val.address, sync_val.size)) {
            continue;
        }
        if constexpr (SyncValuesType::GeneratesBaseBuffer) {
            std::array<uint8_t, 8> raw{};
            if (sync_val.size >= sizeof(uint64_t)) {
                std::memcpy(raw.data(), &sync_val.value, sizeof(uint64_t));
            } else {
                const uint32_t val32 = static_cast<uint32_t>(sync_val.value);
                std::memcpy(raw.data(), &val32, sizeof(uint32_t));
            }
            if (impl->buffer_cache.InlineMemory(
                    sync_val.address, sync_val.size,
                    std::span<const uint8_t>{raw.data(), static_cast<size_t>(sync_val.size)})) {
                continue;
            }
            const std::pair<Buffer*, uint32_t> binding = impl->buffer_cache.ObtainCPUBuffer(
                sync_val.address, static_cast<uint32_t>(sync_val.size),
                VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                VideoCommon::ObtainBufferOperation::DoNothing);
            Buffer* const buffer = binding.first;
            const uint32_t offset = binding.second;
            if (buffer == nullptr || buffer->Handle() == nullptr) {
                continue;
            }
            const uint32_t src_off = static_cast<uint32_t>(staging_bytes.size());
            staging_bytes.insert(staging_bytes.end(), raw.data(),
                                 raw.data() + static_cast<size_t>(sync_val.size));
            blit_copies.push_back(PendingBlitCopy{
                .dst_buffer = buffer->Handle(),
                .dst_offset = offset,
                .src_offset = src_off,
                .size = static_cast<uint32_t>(sync_val.size),
                .cache_buffer = buffer,
                .cache_offset = offset,
            });
        } else {
            if (base_src_buffer == nullptr) {
                continue;
            }
            const std::pair<Buffer*, uint32_t> binding = impl->buffer_cache.ObtainCPUBuffer(
                sync_val.address, static_cast<uint32_t>(sync_val.size),
                VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                VideoCommon::ObtainBufferOperation::DoNothing);
            Buffer* const buffer = binding.first;
            const uint32_t offset = binding.second;
            if (buffer == nullptr || buffer->Handle() == nullptr) {
                continue;
            }
            blit_copies.push_back(PendingBlitCopy{
                .dst_buffer = buffer->Handle(),
                .dst_offset = offset,
                .src_offset = static_cast<uint32_t>(sync_val.offset),
                .size = static_cast<uint32_t>(sync_val.size),
                .cache_buffer = buffer,
                .cache_offset = offset,
            });
        }
    }

    if (blit_copies.empty()) {
        return;
    }

    MTL::Buffer* src_buffer = base_src_buffer;
    uint32_t src_base_offset = 0;
    if constexpr (SyncValuesType::GeneratesBaseBuffer) {
        const StagingBufferRef staging =
            impl->staging_pool.Request(staging_bytes.size(), MemoryUsage::Upload);
        if (staging.buffer == nullptr) {
            return;
        }
        std::memcpy(staging.mapped_span.data(), staging_bytes.data(), staging_bytes.size());
        MemoryAllocator::FlushRange(staging.buffer, staging.offset, staging_bytes.size());
        src_buffer = staging.buffer;
        src_base_offset = static_cast<uint32_t>(staging.offset);
    }

    struct BlitOp {
        MTL::Buffer* dst;
        uint32_t dst_offset;
        uint32_t src_offset;
        uint32_t size;
    };
    std::vector<BlitOp> ops;
    ops.reserve(blit_copies.size());
    impl->scheduler.KeepAlive(src_buffer);
    for (const PendingBlitCopy& copy : blit_copies) {
        copy.cache_buffer->MarkUsage(copy.cache_offset, copy.size);
        impl->scheduler.KeepAlive(copy.dst_buffer);
        impl->scheduler.MarkBufferWrite(copy.dst_buffer);
        ops.push_back(BlitOp{
            .dst = copy.dst_buffer,
            .dst_offset = copy.dst_offset,
            .src_offset = src_base_offset + copy.src_offset,
            .size = copy.size,
        });
    }

    impl->scheduler.RequestOutsideRenderPassOperationContext();
    impl->scheduler.Record([src_buffer, ops = std::move(ops)](CommandContext& context) {
        BlitEncoder encoder = context.RequestBlit();
        if (encoder == nullptr) {
            return;
        }
        for (const BlitOp& op : ops) {
            encoder->copyFromBuffer(src_buffer, op.src_offset, op.dst, op.dst_offset, op.size);
        }
    });
}

} // namespace Metal

namespace VideoCommon {

template class QueryCacheBase<Metal::QueryCacheParams>;

} // namespace VideoCommon
