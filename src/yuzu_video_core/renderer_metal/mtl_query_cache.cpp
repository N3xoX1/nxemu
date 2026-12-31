// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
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
#include "yuzu_video_core/renderer_metal/mtl_host_results.h"
#include "yuzu_video_core/renderer_metal/mtl_query_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"

namespace Metal {

using VideoCommon::QueryFlagBits;
using VideoCommon::QueryType;

namespace {

constexpr uint32_t VISIBILITY_SLOTS = 16384;

class MetalOcclusionQuery : public VideoCommon::QueryBase {
public:
    MetalOcclusionQuery()
        : VideoCommon::QueryBase(0, QueryFlagBits::IsHostManaged | QueryFlagBits::IsOrphan, 0) {}

    MetalOcclusionQuery(bool has_timestamp, DAddr address, uint64_t base_count_,
                        uint64_t first_slot_, uint64_t end_slot_, uint64_t query_tick_)
        : VideoCommon::QueryBase(address, QueryFlagBits::IsHostManaged, 0),
          base_count{base_count_}, first_slot{first_slot_}, end_slot{end_slot_},
          query_tick{query_tick_} {
        if (has_timestamp) {
            flags |= QueryFlagBits::HasTimestamp;
        }
    }

    uint64_t base_count{}; ///< Samples counted before first_slot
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
        counted_samples = 0;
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

    /// Makes the next slot usable. Waiting for it can close the render pass, so the caller does
    /// this before it opens one.
    void PrepareCountingSlot() {
        const uint64_t slot = visibility_next;
        if (visibility_prepared == slot) {
            return;
        }
        visibility_prepared = slot;
        if (slot >= VISIBILITY_SLOTS) {
            WaitForRingSlot(slot);
        }
    }

    [[nodiscard]] uint32_t CountingSlot() {
        const uint64_t pass = scheduler.PassSerial();
        if (visibility_current != ~0ull && visibility_current_pass == pass) {
            return static_cast<uint32_t>(visibility_current % VISIBILITY_SLOTS);
        }
        PrepareCountingSlot();
        const uint64_t slot = visibility_next++;
        const uint32_t index = static_cast<uint32_t>(slot % VISIBILITY_SLOTS);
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

    /// Any thread. The slots stay as they are until the report has its final value.
    [[nodiscard]] uint64_t ReportValue(const MetalOcclusionQuery& query) const noexcept {
        if (query.IsFinalValueSynced() || !visibility_buffer) {
            return query.value;
        }
        const uint64_t value = query.base_count + SumSlots(query.first_slot, query.end_slot);
        std::atomic_thread_fence(std::memory_order_acquire);
        return query.IsFinalValueSynced() ? query.value : value;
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
        visibility_current = ~0ull;
        AddFinishedSlots();
        const uint64_t first = visibility_first;
        const uint64_t end = visibility_next;

        if (first == end) {
            const size_t id = BuildQuery(has_timestamp, address, 0ull, 0ull, 0ull, 0ull);
            MetalOcclusionQuery* const query = GetQuery(id);
            query->value = counted_samples;
            query->MarkFinalValueSynced();
            pending_sync.push_back(id);
            return id;
        }

        const uint64_t last_slot_tick = visibility_slot_tick[(end - 1) % VISIBILITY_SLOTS];
        const uint64_t current_tick = scheduler.CurrentTick();
        const uint64_t query_tick =
            (last_slot_tick != 0 && last_slot_tick <= current_tick) ? last_slot_tick : current_tick;

        const size_t id = BuildQuery(has_timestamp, address, counted_samples, first, end, query_tick);
        MetalOcclusionQuery* const query = GetQuery(id);

        if (visibility_buffer && scheduler.IsFree(query_tick)) {
            query->value = counted_samples + SumSlots(first, end);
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
        host_results.clear();
        summed_ranges.clear();
        read_slots.clear();
        std::unique_lock lock{buffer_cache.mutex};
        for (const size_t id : pending_sync) {
            MetalOcclusionQuery* const query = GetQuery(id);
            const VideoCommon::QueryBase::ValueRange range = query->HostRange();
            if (range.size == 0 || query->IsAsyncInvalidated() ||
                !buffer_cache.IsRegionRegistered(query->guest_address + range.offset, range.size)) {
                continue;
            }
            HostResult result{
                .address = query->guest_address + range.offset,
                .size = range.size,
                .source_offset = range.offset,
            };
            if (query->IsFinalValueSynced()) {
                result.value = query->value >> (range.offset * 8);
            } else if (query->base_count == 0 && query->end_slot == query->first_slot + 1) {
                result.source = visibility_buffer.get();
                result.source_offset +=
                    static_cast<uint32_t>(query->first_slot % VISIBILITY_SLOTS * sizeof(uint64_t));
                read_slots.emplace_back(query->first_slot, query->end_slot);
            } else {
                // Several passes counted this one. The GPU adds their slots: the guest only asked
                // for an order, so the CPU does not wait for the counts.
                result.is_sum = true;
                result.source_offset +=
                    static_cast<uint32_t>(summed_ranges.size() * sizeof(uint64_t));
                summed_ranges.push_back(VisibilityRange{
                    .first_slot = static_cast<uint32_t>(query->first_slot % VISIBILITY_SLOTS),
                    .slot_count = static_cast<uint32_t>(query->end_slot - query->first_slot),
                    .base = query->base_count,
                });
                read_slots.emplace_back(query->first_slot, query->end_slot);
                summed_queries.push_back(query);
                host_results.push_back(result);
                continue;
            }
            query->MarkHostSynced();
            host_results.push_back(result);
        }
        lock.unlock();
        pending_sync.clear();
        if (host_results.empty()) {
            return;
        }
        if (!summed_ranges.empty()) {
            const StagingBufferRef sums = buffer_cache.runtime.GetIndexPass().SumVisibility(
                visibility_buffer.get(), summed_ranges, VISIBILITY_SLOTS - 1u);
            for (HostResult& result : host_results) {
                if (result.is_sum) {
                    result.source = sums.buffer;
                    result.source_offset += static_cast<uint32_t>(sums.offset);
                }
            }
            if (sums.buffer == nullptr) {
                // Their fence still writes them to guest memory
                std::erase_if(host_results, [](const HostResult& result) { return result.is_sum; });
            } else {
                for (MetalOcclusionQuery* const query : summed_queries) {
                    query->MarkHostSynced();
                }
            }
            summed_queries.clear();
        }
        runtime.CopyHostResults(host_results);
        const uint64_t tick = scheduler.CurrentTick();
        for (const auto& [first, end] : read_slots) {
            HoldSlotsUntilTick(first, end, tick);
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
        const std::vector<size_t>* queries;
        {
            std::scoped_lock lk(flush_guard);
            queries = &pending_flush_sets.front().queries;
        }
        // The batch stays in the list while its slots are read: the ring must not reuse them
        for (const size_t id : *queries) {
            MetalOcclusionQuery* const query = GetQuery(id);
            if (query->IsFinalValueSynced()) {
                continue;
            }
            query->value = query->base_count + SumSlots(query->first_slot, query->end_slot);
            query->MarkFinalValueSynced();
        }
        std::scoped_lock lk(flush_guard);
        pending_flush_sets.pop_front();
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

    /// Waits until nothing reads what @p slot held one turn of the ring ago
    void WaitForRingSlot(uint64_t slot) {
        if (HasPendingSlotAtOrBefore(slot - VISIBILITY_SLOTS)) {
            rasterizer->ReleaseFences(true);
        }
        const uint64_t slot_tick = visibility_slot_tick[slot % VISIBILITY_SLOTS];
        if (!scheduler.IsFree(slot_tick)) {
            scheduler.Wait(slot_tick);
        }
        if (visibility_first + VISIBILITY_SLOTS <= slot) {
            // The counter still runs: keep what the slot counted for its next reports
            AddFinishedSlots();
        }
    }

    /// Moves the slots the GPU is done with into counted_samples. Each slot is added once, so a
    /// counter the game never resets neither outgrows the ring nor makes its reports slower.
    void AddFinishedSlots() {
        while (visibility_first < visibility_next &&
               scheduler.IsFree(visibility_slot_tick[visibility_first % VISIBILITY_SLOTS])) {
            counted_samples += SumSlots(visibility_first, visibility_first + 1);
            ++visibility_first;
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
    uint64_t counted_samples{}; ///< Since the last reset, in the slots before visibility_first
    uint64_t visibility_prepared{~0ull};
    uint64_t visibility_current{~0ull};
    uint64_t visibility_current_pass{};
    bool occlusion_used{};
    bool zpass_enabled{};

    std::vector<size_t> pending_sync;
    std::vector<HostResult> host_results;
    std::vector<VisibilityRange> summed_ranges;
    std::vector<MetalOcclusionQuery*> summed_queries;
    std::vector<std::pair<uint64_t, uint64_t>> read_slots;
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
        if (!runtime.IsHostResultUsed(address, query->ValueSize())) {
            return new_id;
        }
        query->MarkHostSynced();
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
            .engine = graphics,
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
                return sum ? std::optional{cpu_value + *sum} : std::nullopt;
            }
            return (cpu_value & 0xFFFFFFFF00000000ull) | ((cpu_value + *sum) & 0xFFFFFFFFull);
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

    /// One of the values a predicate compares
    struct PredicateOperand {
        const MetalOcclusionQuery* pending{}; ///< Counted by the GPU, maybe not yet
        uint64_t cpu_value{};                 ///< The value, or what the slots add up to
        bool unwritten{};                     ///< cpu_value is newer than guest memory
        bool reads_memory{true};              ///< Part of cpu_value comes from guest memory
        bool unusable{};                      ///< Only the CPU can put the value together
    };

    [[nodiscard]] PredicateOperand ReadOperand(const VideoCommon::LookupData& object) const noexcept {
        PredicateOperand operand{};
        const VideoCommon::QueryBase* const base = object.found_query;
        // Once written, guest memory decides: the CPU may have changed it since. The mark is read
        // before the memory, which the report reaches first.
        const bool is_written = base == nullptr || base->IsAsyncInvalidated() ||
                                base->IsAsyncPublished() || base->IsReadPublished();
        operand.cpu_value = object.address != 0 ? ReadGuestU64Unsafe(object.address) : 0ull;
        if (is_written) {
            return operand;
        }
        const uint64_t value_size = base->ValueSize();
        const uint32_t value_mask = (1u << value_size) - 1u;
        const uint32_t overwritten = base->SkipByteMask() & value_mask;
        if (overwritten == value_mask) {
            return operand;
        }
        if (base->guest_address != object.address) {
            operand.unusable = true;
            return operand;
        }
        if (!base->IsFinalValueSynced()) {
            // The slots hold whole counts, without the bytes a newer report replaced
            operand.unusable =
                overwritten != 0 || False(base->flags & QueryFlagBits::IsHostManaged);
            operand.pending = static_cast<const MetalOcclusionQuery*>(base);
            const uint64_t base_count = operand.pending->base_count;
            operand.reads_memory = value_size < sizeof(uint64_t);
            operand.cpu_value = operand.reads_memory
                                    ? (operand.cpu_value & 0xFFFFFFFF00000000ull) |
                                          (base_count & 0xFFFFFFFFull)
                                    : base_count;
            return operand;
        }
        // The value is known, but its fence has not written it yet
        const uint64_t value = base->value;
        for (uint64_t byte = 0; byte < value_size; ++byte) {
            if ((overwritten >> byte & 1u) == 0) {
                const uint64_t mask = 0xFFull << (byte * 8);
                operand.cpu_value = (operand.cpu_value & ~mask) | (value & mask);
            }
        }
        operand.reads_memory = value_size < sizeof(uint64_t) || overwritten != 0;
        operand.unwritten = true;
        return operand;
    }

    /// The memory part of the value is older than what the GPU wrote to the host buffer
    [[nodiscard]] bool IsOutdated(const PredicateOperand& operand, DAddr address) {
        if (!operand.reads_memory || address == 0) {
            return false;
        }
        std::scoped_lock lock{buffer_cache.mutex};
        return buffer_cache.IsRegionGpuModified(address, sizeof(uint64_t));
    }

    /// Sets the predicate up from the values themselves, @p b being absent for a single one
    [[nodiscard]] bool SetupValuePredicate(const VideoCommon::IR::Predicate& predicate,
                                           DAddr condition_cpu_addr, const PredicateOperand& a,
                                           const PredicateOperand& b) {
        const auto fits = [](const PredicateOperand& operand) {
            const MetalOcclusionQuery* const query = operand.pending;
            return query == nullptr || (query->end_slot >= query->first_slot &&
                                        query->end_slot - query->first_slot <= VISIBILITY_SLOTS);
        };
        const bool needs_gpu = a.pending != nullptr || b.pending != nullptr;
        if (needs_gpu && (!fits(a) || !fits(b) || sample_streamer.VisibilityBuffer() == nullptr ||
                          !buffer_cache.runtime.GetIndexPass().HasConditionalDraw())) {
            return false;
        }
        const auto is_64bit = [](const PredicateOperand& operand) {
            return operand.pending == nullptr ||
                   True(operand.pending->flags & QueryFlagBits::HasTimestamp);
        };
        const auto first_slot = [](const PredicateOperand& operand) {
            return operand.pending != nullptr ? operand.pending->first_slot : 0ull;
        };
        const auto end_slot = [](const PredicateOperand& operand) {
            return operand.pending != nullptr ? operand.pending->end_slot : 0ull;
        };
        const auto tick = [](const PredicateOperand& operand) {
            return operand.pending != nullptr ? operand.pending->query_tick : 0ull;
        };
        gpu_predicate = GpuPredicate{
            .active = true,
            .cpu_resolved = false,
            .cpu_result = true,
            .engine = graphics,
            .mode = predicate.mode,
            .condition_addr = predicate.address,
            .condition_cpu_addr = condition_cpu_addr,
            .a_from_gpu = a.pending != nullptr,
            .a_is_64bit = is_64bit(a),
            .a_first_slot = first_slot(a),
            .a_end_slot = end_slot(a),
            .a_cpu_value = a.cpu_value,
            .b_from_gpu = b.pending != nullptr,
            .b_is_64bit = is_64bit(b),
            .b_first_slot = first_slot(b),
            .b_end_slot = end_slot(b),
            .b_cpu_value = b.cpu_value,
            .wait_tick = std::max(tick(a), tick(b)),
        };
        return true;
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

    std::vector<HostResult> host_results; ///< Scratch of SyncValues

    VideoCommon::IR::GraphicsState* graphics{};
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

void QueryCacheRuntime::BindGraphicsState(VideoCommon::IR::GraphicsState* graphics) {
    impl->graphics = graphics;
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
    if (impl->graphics == nullptr || object_1.address == 0) {
        return false;
    }
    const VideoCommon::IR::Predicate predicate = impl->current_predicate;
    const QueryCacheRuntimeImpl::PredicateOperand a = impl->ReadOperand(object_1);
    if (a.unusable) {
        return false;
    }
    if (a.pending == nullptr && !a.unwritten) {
        return impl->TrySetupBufferPredicate(object_1.address, 8u, predicate.mode,
                                             predicate.address);
    }
    if (impl->IsOutdated(a, object_1.address)) {
        return false;
    }
    return impl->SetupValuePredicate(predicate, object_1.address, a, {});
}

bool QueryCacheRuntime::HostConditionalRenderingCompareValues(VideoCommon::LookupData object_1,
                                                              VideoCommon::LookupData object_2,
                                                              [[maybe_unused]] bool qc_dirty,
                                                              [[maybe_unused]] bool equal_check) {
    impl->gpu_predicate = {};
    if (impl->graphics == nullptr || object_1.address == 0) {
        return false;
    }
    const VideoCommon::IR::Predicate predicate = impl->current_predicate;
    const QueryCacheRuntimeImpl::PredicateOperand a = impl->ReadOperand(object_1);
    const QueryCacheRuntimeImpl::PredicateOperand b = impl->ReadOperand(object_2);
    if (a.unusable || b.unusable) {
        return false;
    }
    if (a.pending == nullptr && b.pending == nullptr && !a.unwritten && !b.unwritten) {
        return impl->TrySetupBufferPredicate(object_1.address, 24u, predicate.mode,
                                             predicate.address);
    }
    if (impl->IsOutdated(a, object_1.address) || impl->IsOutdated(b, object_2.address)) {
        return false;
    }
    return impl->SetupValuePredicate(predicate, object_1.address, a, b);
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
void QueryCacheRuntime::SyncValues(std::span<SyncValuesType> values) {
    std::vector<HostResult>& results = impl->host_results;
    results.clear();
    for (const SyncValuesType& value : values) {
        results.push_back(HostResult{
            .address = value.address,
            .size = static_cast<uint32_t>(value.size),
            .value = value.value,
        });
    }
    CopyHostResults(results);
}

bool QueryCacheRuntime::IsHostResultUsed(DAddr address, uint64_t size) {
    std::scoped_lock lock{impl->buffer_cache.mutex};
    return impl->buffer_cache.IsRegionRegistered(address, size);
}

void QueryCacheRuntime::CopyHostResults(std::vector<HostResult>& results) {
    BufferCache& buffer_cache = impl->buffer_cache;
    std::scoped_lock lock{buffer_cache.mutex};
    std::erase_if(results, [&](const HostResult& result) {
        return result.size == 0 || !buffer_cache.IsRegionRegistered(result.address, result.size);
    });
    KeepNewestBytes(results);
    // The values the CPU knows replace what the GPU still has to write back around them
    std::erase_if(results, [&](const HostResult& result) {
        return result.source == nullptr &&
               buffer_cache.InlineMemory(
                   result.address, result.size,
                   std::span{reinterpret_cast<const uint8_t*>(&result.value), result.size});
    });
    if (results.empty()) {
        return;
    }

    if (const size_t num_values = static_cast<size_t>(std::ranges::count_if(
            results, [](const HostResult& result) { return result.source == nullptr; }));
        num_values != 0) {
        const StagingBufferRef staging =
            impl->staging_pool.Request(num_values * sizeof(uint64_t), MemoryUsage::Upload);
        if (staging.buffer == nullptr) {
            return;
        }
        uint32_t offset = 0;
        for (HostResult& result : results) {
            if (result.source != nullptr) {
                continue;
            }
            std::memcpy(staging.mapped_span.data() + offset, &result.value, sizeof(uint64_t));
            result.source = staging.buffer;
            result.source_offset = static_cast<uint32_t>(staging.offset) + offset;
            offset += sizeof(uint64_t);
        }
        MemoryAllocator::FlushRange(staging.buffer, staging.offset, offset);
    }

    // Finding one buffer can replace those found before it, so none is used until all are known
    struct Copy {
        MTL::Buffer* source;
        MTL::Buffer* destination;
        uint32_t source_offset;
        uint32_t destination_offset;
        uint32_t size;
    };
    std::vector<Copy> copies;
    copies.reserve(results.size());
    buffer_cache.BufferOperations([&] {
        copies.clear();
        for (const HostResult& result : results) {
            const auto [buffer, offset] = buffer_cache.ObtainCPUBuffer(
                result.address, result.size, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                VideoCommon::ObtainBufferOperation::DoNothing);
            if (buffer == nullptr || buffer->Handle() == nullptr) {
                continue;
            }
            buffer->MarkUsage(offset, result.size);
            copies.push_back(Copy{
                .source = result.source,
                .destination = buffer->Handle(),
                .source_offset = result.source_offset,
                .destination_offset = offset,
                .size = result.size,
            });
        }
    });
    if (copies.empty()) {
        return;
    }
    const Copy* previous = nullptr;
    for (const Copy& copy : copies) {
        if (previous == nullptr || previous->source != copy.source) {
            impl->scheduler.KeepAlive(copy.source);
        }
        if (previous == nullptr || previous->destination != copy.destination) {
            impl->scheduler.KeepAlive(copy.destination);
            impl->scheduler.MarkBufferWrite(copy.destination);
        }
        previous = &copy;
    }
    impl->scheduler.RequestOutsideRenderPassOperationContext();
    impl->scheduler.Record([copies = std::move(copies)](CommandContext& context) {
        BlitEncoder encoder = context.RequestBlit();
        if (encoder == nullptr) {
            return;
        }
        for (const Copy& copy : copies) {
            encoder->copyFromBuffer(copy.source, copy.source_offset, copy.destination,
                                    copy.destination_offset, copy.size);
        }
    });
}

} // namespace Metal

namespace VideoCommon {

template class QueryCacheBase<Metal::QueryCacheParams>;

} // namespace VideoCommon
