// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <tuple>
#include <functional>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/div_ceil.h"
#include "common/literals.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/lru_cache.h"
#include "yuzu_video_core/memory_budget.h"
#include "common/range_sets.h"
#include "yuzu_video_core/buffer_cache/deferred_readbacks.h"
#include "yuzu_video_core/buffer_cache/readback_publication.h"
#include "yuzu_video_core/buffer_cache/readback_reference.h"
#include "yuzu_video_core/recursive_mutex.h"
#include "common/scope_exit.h"
#include "yuzu_video_core/slot_vector.h"
#include "yuzu_video_core/buffer_cache/buffer_base.h"
#include "yuzu_video_core/buffer_cache/empty_storage_buffer_warning.h"
#include "yuzu_video_core/buffer_cache/overlap_placement.h"
#include "yuzu_video_core/buffer_cache/transfer_profile.h"
#include "yuzu_video_core/buffer_cache/uniform_stream_reuse.h"
#include "yuzu_video_core/bindings/draw_bindings.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/lifetime/resource_lifetime.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/ir/compute_command.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/types.h"

namespace VideoCommon {
using BufferId = Common::SlotId;

using VideoCore::Surface::PixelFormat;
using namespace Common::Literals;

constexpr uint32_t NUM_VERTEX_BUFFERS = 32;
constexpr uint32_t NUM_TRANSFORM_FEEDBACK_BUFFERS = 4;
constexpr uint32_t NUM_GRAPHICS_UNIFORM_BUFFERS = 18;
constexpr uint32_t NUM_COMPUTE_UNIFORM_BUFFERS = 8;
constexpr uint32_t NUM_STORAGE_BUFFERS = Shader::Info::MAX_SSBOS;
constexpr uint32_t NUM_TEXTURE_BUFFERS = 32;
constexpr uint32_t NUM_STAGES = 5;
static_assert(NUM_TEXTURE_BUFFERS <= 32, "The masks of texture buffers have 32 bits");
static_assert(NUM_STORAGE_BUFFERS <= 32, "The masks of storage buffers have 32 bits");

/// Texture and image buffers of a graphics stage share the same bindings
[[nodiscard]] inline bool FitsTextureBufferLimit(const Shader::Info& info) {
    uint32_t remaining = NUM_TEXTURE_BUFFERS;
    const auto fits = [&remaining](const auto& descriptors) {
        for (const auto& desc : descriptors) {
            if (desc.count > remaining) {
                return false;
            }
            remaining -= desc.count;
        }
        return true;
    };
    return fits(info.texture_buffer_descriptors) && fits(info.image_buffer_descriptors);
}

using UniformBufferSizes = std::array<std::array<uint32_t, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES>;
using ComputeUniformBufferSizes = std::array<uint32_t, NUM_COMPUTE_UNIFORM_BUFFERS>;

enum class ObtainBufferSynchronize : uint32_t {
    NoSynchronize = 0,
    FullSynchronize = 1,
    SynchronizeNoDirty = 2,
};

enum class ObtainBufferOperation : uint32_t {
    DoNothing = 0,
    MarkAsWritten = 1,
    DiscardWrite = 2,
    MarkQuery = 3,
};

static constexpr BufferId NULL_BUFFER_ID{0};
static constexpr uint32_t DEFAULT_SKIP_CACHE_SIZE = static_cast<uint32_t>(4_KiB);

struct Binding {
    DAddr device_addr{};
    uint32_t size{};
    BufferId buffer_id;
    /// Guest address of a range that is not continuous in device memory, it is bound from the
    /// buffer assembled from its parts
    GPUVAddr sparse_gpu_addr{};
    bool is_sparse{};
    /// Bytes from device_addr a storage buffer may be written at, all of them unless the shader
    /// proves less
    uint32_t write_begin{};
    uint32_t write_end{};
};

struct TextureBufferBinding : Binding {
    PixelFormat format;
};

static constexpr Binding NULL_BINDING{
    .device_addr = 0,
    .size = 0,
    .buffer_id = NULL_BUFFER_ID,
};

template <typename Buffer>
struct HostBindings {
    boost::container::small_vector<Buffer*, NUM_VERTEX_BUFFERS> buffers;
    boost::container::small_vector<uint64_t, NUM_VERTEX_BUFFERS> offsets;
    boost::container::small_vector<uint64_t, NUM_VERTEX_BUFFERS> sizes;
    boost::container::small_vector<uint64_t, NUM_VERTEX_BUFFERS> strides;
    uint32_t min_index{NUM_VERTEX_BUFFERS};
    uint32_t max_index{0};
};

class BufferCacheChannelInfo : public ChannelInfo {
public:
    BufferCacheChannelInfo() = delete;
    BufferCacheChannelInfo(Tegra::Control::ChannelState& state) noexcept : ChannelInfo(state) {}
    BufferCacheChannelInfo(const BufferCacheChannelInfo& state) = delete;
    BufferCacheChannelInfo& operator=(const BufferCacheChannelInfo&) = delete;

    Binding index_buffer;
    /// Set when the index buffer is not continuous in device memory, it is then bound from the
    /// buffer assembled from its parts
    bool is_index_buffer_sparse = false;
    GPUVAddr index_buffer_sparse_gpu_addr = 0;
    struct IndexSource {
        GPUVAddr begin{};
        uint32_t continuous_size{};
        uint64_t mapping_generation{};
        uint64_t binding_signal{};
        DAddr synced_addr{};
        uint32_t synced_size{};
        uint32_t synced_write_version{};
    };
    IndexSource index_source{};
    std::array<Binding, NUM_VERTEX_BUFFERS> vertex_buffers;
    uint32_t active_vertex_buffers_mask = 0;
    uint32_t dirty_vertex_buffers_mask = 0;
    struct VertexSource {
        GPUVAddr address{};
        uint32_t size{};
        uint64_t mapping_generation{};
        uint64_t binding_signal{};
        DAddr synced_addr{};
        uint32_t synced_size{};
        uint32_t synced_write_version{};
    };
    std::array<VertexSource, NUM_VERTEX_BUFFERS> vertex_sources{};
    std::array<std::array<Binding, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES> uniform_buffers;
    struct UniformSource {
        GPUVAddr address{};
        uint64_t mapping_generation{};
        uint64_t binding_signal{};
    };
    std::array<std::array<UniformSource, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES>
        uniform_sources{};
    struct IndirectSource {
        GPUVAddr address{};
        uint64_t mapping_generation{};
        uint64_t binding_signal{};
    };
    IndirectSource count_buffer_source{};
    IndirectSource indirect_buffer_source{};
    std::array<std::array<Binding, NUM_STORAGE_BUFFERS>, NUM_STAGES> storage_buffers;
    /// Buffer::CpuWriteVersion of those buffers when they were last synchronized
    std::array<std::array<uint32_t, NUM_STORAGE_BUFFERS>, NUM_STAGES> storage_cpu_versions{};
    std::array<std::array<TextureBufferBinding, NUM_TEXTURE_BUFFERS>, NUM_STAGES> texture_buffers;
    std::array<Binding, NUM_TRANSFORM_FEEDBACK_BUFFERS> transform_feedback_buffers;
    Binding count_buffer_binding;
    Binding indirect_buffer_binding;

    std::array<Binding, NUM_COMPUTE_UNIFORM_BUFFERS> compute_uniform_buffers;
    std::array<Binding, NUM_STORAGE_BUFFERS> compute_storage_buffers;
    std::array<TextureBufferBinding, NUM_TEXTURE_BUFFERS> compute_texture_buffers;

    std::array<uint32_t, NUM_STAGES> enabled_uniform_buffer_masks{};
    /// Graphics uniform slots whose last bind used stream memory or guest memory in place
    std::array<uint32_t, NUM_STAGES> ephemeral_uniform_masks{};
    uint32_t enabled_compute_uniform_buffer_mask = 0;

    const UniformBufferSizes* uniform_buffer_sizes{};
    const ComputeUniformBufferSizes* compute_uniform_buffer_sizes{};

    std::array<uint32_t, NUM_STAGES> enabled_storage_buffers{};
    std::array<uint32_t, NUM_STAGES> written_storage_buffers{};
    std::array<uint32_t, NUM_STAGES> untracked_storage_buffers{};
    uint32_t enabled_compute_storage_buffers = 0;
    uint32_t written_compute_storage_buffers = 0;
    uint32_t untracked_compute_storage_buffers = 0;

    std::array<uint32_t, NUM_STAGES> enabled_texture_buffers{};
    std::array<uint32_t, NUM_STAGES> written_texture_buffers{};
    uint32_t enabled_compute_texture_buffers = 0;
    uint32_t written_compute_texture_buffers = 0;

    std::array<uint32_t, 16> uniform_cache_hits{};
    std::array<uint32_t, 16> uniform_cache_shots{};

    uint32_t uniform_buffer_skip_cache_size = DEFAULT_SKIP_CACHE_SIZE;

    bool has_deleted_buffers = false;

    /// What WatchedUniformBuffer last found in the device range of a slot it resolves itself,
    /// valid while no buffer was registered or unregistered since
    struct WatchedRange {
        DAddr begin{};
        DAddr end{};
        uint64_t generation{};
        uint32_t whole = ~0U;
        bool empty{};
    };
    std::array<std::array<WatchedRange, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES>
        watched_ranges{};
};

template <class P>
class BufferCache : public VideoCommon::ChannelSetupCaches<BufferCacheChannelInfo> {
    // Page size for caching purposes.
    // This is unrelated to the CPU page size and it can be changed as it seems optimal.
    static constexpr uint32_t CACHING_PAGEBITS = 16;
    static constexpr uint64_t CACHING_PAGESIZE = uint64_t{1} << CACHING_PAGEBITS;
    /// Largest download kept unreadable by the CPU instead of delaying the fence signal.
    static constexpr uint64_t MAX_PROTECTED_DOWNLOAD_BYTES = 1_MiB;
    /// Staging bytes of buffer downloads the GPU has not executed yet, above which a commit
    /// waits for the oldest ones. Copies already executed but not published yet, texture
    /// downloads and a single larger download are not bounded by it.
    static constexpr uint64_t MAX_INCOMPLETE_DOWNLOAD_BYTES = 512_MiB;

    /// Device pages a tracked copy spans, with one flag each
    static constexpr uint64_t TrackedPages(DAddr device_addr, uint64_t size) {
        constexpr uint64_t page_size = 1ULL << WRITE_TRACK_PAGE_BITS;
        return (device_addr % page_size + size + page_size - 1) / page_size;
    }

    static constexpr MemoryBudget::Floor MEMORY_FLOOR{.expected = 512_MiB, .critical = 1_GiB};

    using Runtime = typename P::Runtime;
    using Buffer = typename P::Buffer;
    using Async_Buffer = typename P::Async_Buffer;
    /// Unified memory: the host can read a buffer once its last GPU use completes
    static constexpr bool READS_IN_PLACE = requires(Runtime& runtime, const Buffer& buffer) {
        { runtime.CanDirectDownload(buffer, uint64_t{}) } -> std::convertible_to<bool>;
        { buffer.Mapped() } -> std::convertible_to<const uint8_t*>;
        { runtime.DirectDownloadTick(buffer) } -> std::convertible_to<uint64_t>;
        runtime.WaitForTick(uint64_t{});
    };
    using MemoryTracker = typename P::MemoryTracker;

    struct OverlapResult {
        boost::container::small_vector<BufferId, 16> ids;
        /// Large buffers that only share a single caching page: deleted instead of joined
        boost::container::small_vector<BufferId, 2> cut;
        DAddr begin;
        DAddr end;
        bool has_stream_leap = false;
    };

public:
    /// The vertex, index and capture buffers come from these blocks, set by the rasterizer.
    const VideoCommon::IR::DrawBlocks* ir_draw{};

    explicit BufferCache(Tegra::MaxwellDeviceMemoryManager& device_memory_, Runtime& runtime_,
                         Coherence::Manager& coherence_manager_,
                         Coherence::ManagerMode coherence_mode_ = Coherence::Manager::DefaultMode());

    ~BufferCache();

    void SetLifetimeManager(ResourceLifetimeManager* manager) noexcept {
        delayed_destruction_ring.Attach(manager);
    }

    void SetMemoryUsageAccount(MemoryUsageAccount* account) noexcept {
        memory_usage = account;
    }

    void TickFrame();

    void WriteMemory(DAddr device_addr, uint64_t size);

    /// Cache-only invalidation (preventive ahead invalidation, unmap, or already-recorded
    /// publication sync): discards cached host state without recording a CPU write dependency.
    void InvalidateMemory(DAddr device_addr, uint64_t size);

    /// Records a proven full overwrite of [device_addr, device_addr + size) and invalidates caches.
    void EngineWriteMemory(DAddr device_addr, uint64_t size);

    /// Engine write of constant buffer data before a draw. Raises no content signal: Maxwell3D
    /// journals the write for the uniform slots, and vertex buffers check the journal.
    void ConstBufferWriteMemory(DAddr device_addr, uint64_t size);

    /// The CPU will likely write the range but has not yet: marks it CPU-modified from its
    /// start up to the first page holding GPU-written data, and returns the bytes marked
    [[nodiscard]] uint64_t WriteMemoryAhead(DAddr device_addr, uint64_t size);

    /// The CPU wrote somewhere in the range: keeps what the GPU wrote there
    void CoarseWriteMemory(DAddr device_addr, uint64_t size);

    bool OnCPUWrite(DAddr device_addr, uint64_t size);

    /// Wait for any active publication and cancel queued download bytes overlapping an exact
    /// CPU store before it lands in guest memory.
    void PrepareCpuWrite(DAddr addr, uint64_t size) {
        if (size == 0 || queued_downloads.load(std::memory_order_acquire) == 0 ||
            !MayHaveGpuWrites(addr, size)) [[likely]] {
            return;
        }
        CancelPendingDownload(addr, size);
    }

    template <typename Wait>
    void WaitInPlaceReads(DAddr device_addr, uint64_t size, Wait&& wait) {
        device_memory.ReleaseInPlaceReads(device_addr, size, std::forward<Wait>(wait));
    }

    void DownloadMemory(DAddr device_addr, uint64_t size);

    std::optional<RasterizerDownloadArea> GetFlushArea(DAddr device_addr, uint64_t size);

    bool InlineMemory(DAddr dest_address, size_t copy_size, std::span<const uint8_t> inlined_buffer);

    void BindGraphicsUniformBuffer(size_t stage, uint32_t index, GPUVAddr gpu_addr, uint32_t size);

    void DisableGraphicsUniformBuffer(size_t stage, uint32_t index);

    /// Decode thread, without the cache lock
    bool PrefetchUniform(size_t stage, uint32_t index, DAddr device_addr, uint32_t max_size,
                         UniformPrefetch& prefetch);
    uint64_t UniformPrefetchPosition();

    void ApplyUniformPrefetch(size_t stage, uint32_t index, const UniformPrefetch& prefetch);
    void ResetUniformPrefetch(uint64_t position);

    void UpdateGraphicsBuffers(bool is_indexed);

    /// Updates only the index, vertex (and optional indirect) buffers, for a draw that keeps its
    /// other bindings. A pipeline that captures its outputs resolves its capture buffers too: no
    /// signal follows their addresses.
    void UpdateGeometryBuffers(bool is_indexed, bool is_indirect = false,
                               bool captures_outputs = false);

    /// Updates only the uniform buffers named by `mask` for `stage`
    void UpdateUniformBuffersMask(size_t stage, uint32_t mask);

    /// Who set the graphics binding state of the current channel last (enabled uniform slots,
    /// storage and texture buffers). Setting the uniform buffer state clears it.
    void SetGraphicsStateOwner(const void* owner) noexcept {
        graphics_state_owner = owner;
        graphics_state_channel = channel_state;
    }

    [[nodiscard]] bool IsGraphicsStateOwner(const void* owner) const noexcept {
        return graphics_state_owner == owner && graphics_state_channel == channel_state;
    }

    /// True when the storage buffers of the last draw can be kept by another draw of the same
    /// pipeline: none is assembled from sparse parts, and there are no texture buffers
    [[nodiscard]] bool CanKeepGraphicsStorageBuffers() const noexcept;

    /// The draw uses the storage buffers the last one bound, in the same submission. Their
    /// descriptors stay the same: only the bytes the CPU and the draw write matter. synchronize
    /// is false when the CPU dirtied no buffer since (CpuDirtySignal).
    void KeepHostGraphicsStorageBuffers(size_t stage, bool synchronize);

    /// True when the buffers of the current draw include one assembled from sparse parts
    [[nodiscard]] bool HasBoundSparse() const noexcept {
        return has_bound_sparse;
    }

    /// Raised when the guest CPU dirties bytes of a buffer
    [[nodiscard]] uint64_t CpuDirtySignal() const noexcept {
        return cpu_dirty_signal.Value();
    }

    void UpdateComputeBuffers(const VideoCommon::IR::ComputeCommand& command);

    /// Brings what the GPU wrote in assembled buffers back to the buffers of their parts, once the
    /// draw or dispatch writing them is recorded
    [[nodiscard]] bool HasSparseWrites() const noexcept {
        return !sparse_writes.empty();
    }

    void CopySparseWrites();

    void BindHostGeometryBuffers(bool is_indexed);

    [[nodiscard]] bool DependenciesEnabled() const noexcept {
        return coherence_manager.DependenciesEnabled();
    }

    void RecordGraphicsBufferAccesses(bool is_indexed, bool is_indirect, bool captures_outputs);

    void BindHostStageBuffers(size_t stage);

    /// Binds one uniform buffer of a stage, for a draw that keeps the others.
    /// Returns true when the binding used ephemeral per-tick memory (stream or in-place hold).
    bool BindHostUniformBuffer(size_t stage, uint32_t index);

    /// Returns the resolved device range [begin, end) of a uniform slot (or {0, ~0} if
    /// clamped/unmapped while enabled, {0, 0} if disabled).
    [[nodiscard]] std::pair<DAddr, DAddr> UniformBufferDeviceRange(size_t stage, uint32_t index,
                                                                   bool enabled,
                                                                   uint32_t guest_size) const noexcept {
        if (!enabled) {
            return {0, 0};
        }
        const Binding& b = channel_state->uniform_buffers[stage][index];
        if (b.device_addr == 0 || b.size < guest_size) {
            return {0, ~DAddr{0}};
        }
        return {b.device_addr, b.device_addr + b.size};
    }

    /// The host buffer and write version a published set watches for the uniform slot whose
    /// device range is [begin, end). A slot read only for its texture handles is never resolved:
    /// the buffer holding the whole range stands in for it. Otherwise the slot keeps no buffer
    /// and the version sums those of the buffers holding parts of the range.
    [[nodiscard]] std::pair<uint32_t, uint32_t> WatchedUniformBuffer(size_t stage, uint32_t index, DAddr begin,
                                                           DAddr end) const noexcept {
        BufferId id = channel_state->uniform_buffers[stage][index].buffer_id;
        if (id) {
            return {id.index, slot_buffers[id].WriteVersion()};
        }
        if (begin >= end) {
            // Disabled: nothing to watch
            return {BufferId{}.index, 0U};
        }
        // The page table changes only when buffers are registered or unregistered
        BufferCacheChannelInfo::WatchedRange& memo = channel_state->watched_ranges[stage][index];
        if (memo.generation == page_table_generation && memo.begin == begin && memo.end == end) {
            if (memo.whole != ~0U) {
                return {memo.whole, slot_buffers[BufferId{memo.whole}].WriteVersion()};
            }
            if (memo.empty) {
                return {BufferId{}.index, 0U};
            }
        }
        bool any = false;
        const std::optional<uint32_t> sum = RangeWriteVersion(begin, end, &id, &any);
        if (!sum) {
            // Not a range to walk: always checked again, as NULL_BUFFER_ID
            return {NULL_BUFFER_ID.index, 0U};
        }
        memo = {
            .begin = begin,
            .end = end,
            .generation = page_table_generation,
            .whole = id ? id.index : ~0U,
            .empty = !any,
        };
        return id ? std::pair<uint32_t, uint32_t>{id.index, slot_buffers[id].WriteVersion()}
                  : std::pair<uint32_t, uint32_t>{BufferId{}.index, *sum};
    }

    /// The write version to compare with one WatchedUniformBuffer returned for [begin, end).
    /// A buffer created over part of a range that had none changes the sum.
    [[nodiscard]] uint32_t WatchedWriteVersion(uint32_t index, DAddr begin, DAddr end) const noexcept {
        const BufferId id{index};
        if (id) {
            return slot_buffers[id].WriteVersion();
        }
        return RangeWriteVersion(begin, end, nullptr).value_or(0U);
    }

    /// Counter of buffer content changes: uploads and writes
    [[nodiscard]] uint64_t ContentVersion() const noexcept {
        return content_version;
    }

    /// True when the last bind of a graphics uniform slot copied its bytes or read guest memory in
    /// place: a later GPU write to the range does not reach what the shader reads
    [[nodiscard]] bool IsUniformEphemeral(size_t stage, uint32_t index) const noexcept {
        return ((channel_state->ephemeral_uniform_masks[stage] >> index) & 1U) != 0;
    }

    /// True when the content of the host buffer of a graphics uniform slot changed after
    /// ContentVersion() returned @p version
    [[nodiscard]] bool UniformContentChangedSince(size_t stage, uint32_t index,
                                                  uint64_t version) const noexcept {
        const BufferId id = channel_state->uniform_buffers[stage][index].buffer_id;
        return id && slot_buffers[id].content_version > version;
    }

    /// Binds the storage and texture buffers of a stage, after its uniform buffers
    void BindHostStageStorageAndTextureBuffers(size_t stage);

    /// Binds the uniform and storage buffers of a stage, leaving its texture buffers unbound
    void BindHostStageUniformAndStorageBuffers(size_t stage);

    /// Binds the texture buffers of a stage
    void BindHostStageTextureBuffers(size_t stage);

    /// Whether the bound texture buffers of a stage hold writes of the submission being recorded.
    /// Commands moved ahead of that submission would read what they held before.
    [[nodiscard]] bool TextureBuffersWrittenInSubmission(size_t stage) const;

    /// Returns the host buffer with the offset and size of a vertex stream of the draw
    [[nodiscard]] std::tuple<Buffer*, uint32_t, uint32_t> VertexBufferBinding(uint32_t index);

    /// Returns the host buffer with the offset and size of the index buffer of the draw
    [[nodiscard]] std::tuple<Buffer*, uint32_t, uint32_t> IndexBufferBinding();

    /// Compute shaders that track their stores mark the device pages they write in a bitmap.
    /// The written buffers of a dispatch each fill two words of push constants, see SPIR-V.
    static constexpr uint32_t MAX_WRITE_TRACK_SLOTS = 12;
    static constexpr uint32_t WRITE_TRACK_PAGE_BITS = 12;
    static constexpr uint32_t WRITE_TRACK_DISABLED = ~0U;

    void BindHostComputeBuffers(const VideoCommon::IR::ComputeCommand& command);

    /// Next compute buffers are bound for a shader with this many write tracking slots
    void SetComputeWriteTracking(uint32_t slots);

    /// Push constant words of the write tracking slots of the bound compute buffers
    [[nodiscard]] std::span<const uint32_t> ComputeWriteTracking() const noexcept {
        return std::span(compute_write_tracking.data(), compute_write_tracking_slots * 2);
    }

    [[nodiscard]] decltype(std::declval<Runtime&>().WriteTrackBitmap()) WriteTrackBitmap() {
        return runtime.WriteTrackBitmap();
    }

    /// GPU-backed, contiguous compute storage ranges that this dispatch may write.
    template <typename Func>
    void ForEachWrittenComputeStorageBuffer(Func&& func) {
        const uint32_t written = channel_state->enabled_compute_storage_buffers &
                            channel_state->written_compute_storage_buffers;
        ForEachEnabledBit(written, [&](uint32_t index) {
            const Binding& binding = channel_state->compute_storage_buffers[index];
            if (binding.buffer_id == NULL_BUFFER_ID || binding.is_sparse || binding.size == 0) {
                return;
            }
            Buffer& buffer = slot_buffers[binding.buffer_id];
            func(buffer, buffer.Offset(binding.device_addr), binding.device_addr, binding.size);
        });
    }

    /// Visits all host-bound uniform, storage, and texture buffers of the current compute launch.
    /// Sets `has_untracked` when a sparse, unmapped, or untracked-write binding is active.
    template <typename Func>
    void ForEachBoundComputeBuffer(bool& has_untracked, Func&& func) const {
        ForEachEnabledBit(channel_state->enabled_compute_uniform_buffer_mask, [&](uint32_t index) {
            const Binding& b = channel_state->compute_uniform_buffers[index];
            const uint32_t sz = std::min(b.size, (*channel_state->compute_uniform_buffer_sizes)[index]);
            if (sz == 0) {
                return;
            }
            if (b.is_sparse || b.buffer_id == NULL_BUFFER_ID || !slot_buffers.contains(b.buffer_id)) {
                if (b.device_addr != 0 && !b.is_sparse) {
                    func(decltype(slot_buffers[NULL_BUFFER_ID].Handle()){}, uint64_t{0}, uint64_t{0},
                         b.device_addr, sz, false);
                } else {
                    has_untracked = true;
                }
                return;
            }
            const Buffer& buf = slot_buffers[b.buffer_id];
            func(buf.Handle(), buf.Offset(b.device_addr), sz, b.device_addr, sz, false);
        });
        ForEachEnabledBit(channel_state->enabled_compute_storage_buffers, [&](uint32_t index) {
            const Binding& b = channel_state->compute_storage_buffers[index];
            const bool is_w = ((channel_state->written_compute_storage_buffers >> index) & 1U) != 0;
            const bool is_u = ((channel_state->untracked_compute_storage_buffers >> index) & 1U) != 0;
            if (is_u) {
                has_untracked = true;
                return;
            }
            if (b.size == 0) {
                return;
            }
            if (b.is_sparse || b.buffer_id == NULL_BUFFER_ID || !slot_buffers.contains(b.buffer_id)) {
                has_untracked = true;
                return;
            }
            const Buffer& buf = slot_buffers[b.buffer_id];
            func(buf.Handle(), buf.Offset(b.device_addr), b.size, b.device_addr, b.size, is_w);
        });
        ForEachEnabledBit(channel_state->enabled_compute_texture_buffers, [&](uint32_t index) {
            const TextureBufferBinding& b = channel_state->compute_texture_buffers[index];
            const bool is_w = ((channel_state->written_compute_texture_buffers >> index) & 1U) != 0;
            if (b.size == 0) {
                return;
            }
            if (b.is_sparse || b.buffer_id == NULL_BUFFER_ID || !slot_buffers.contains(b.buffer_id)) {
                has_untracked = true;
                return;
            }
            const Buffer& buf = slot_buffers[b.buffer_id];
            func(buf.Handle(), buf.Offset(b.device_addr), b.size, b.device_addr, b.size, is_w);
        });
    }

    void SetUniformBuffersState(const std::array<uint32_t, NUM_STAGES>& mask,
                                const UniformBufferSizes* sizes);

    void SetComputeUniformBufferState(uint32_t mask, const ComputeUniformBufferSizes* sizes);

    void UnbindGraphicsStorageBuffers(size_t stage);

    /// A read-only storage or texture buffer of the graphics stages, as it was last bound
    struct ReadOnlyBufferUse {
        DAddr device_addr{};
        uint32_t size{};
        uint32_t write_version{};
        BufferId buffer_id;
        uint8_t stage{};
        uint8_t index{};
        bool is_texture{};
    };
    using ReadOnlyBufferUses = boost::container::small_vector<ReadOnlyBufferUse, 8>;

    /// Records the storage and texture buffers bound for the stages of stage_mask, after their
    /// host bind. Returns false when one is written or assembled from sparse parts.
    [[nodiscard]] bool RecordReadOnlyGraphicsBuffers(uint32_t stage_mask,
                                                     ReadOnlyBufferUses& uses) const;

    /// While the stages still hold the bindings recorded, from unchanged guest descriptors: true
    /// when no buffer was replaced or written since, so the draw can keep the host bindings of
    /// the last one. The recorded buffers are then marked used.
    [[nodiscard]] bool ReuseReadOnlyGraphicsBuffers(uint32_t stage_mask, const ReadOnlyBufferUses& uses,
                                                    uint64_t binding_signal);

    /// Binds a range the host chose, one device-contiguous run of GPU memory, as a graphics
    /// storage buffer. Returns the bound address, aligned down for the host, and size, or zeros
    /// when nothing could be bound.
    std::pair<GPUVAddr, uint32_t> BindGraphicsStorageBufferRange(size_t stage, size_t ssbo_index,
                                                            GPUVAddr gpu_addr, uint32_t size,
                                                            bool is_written);

    void BindGraphicsStorageBuffer(size_t stage, size_t ssbo_index,
                                   const Shader::StorageBufferDescriptor& desc);

    void UnbindGraphicsTextureBuffers(size_t stage);

    void BindGraphicsTextureBuffer(size_t stage, size_t tbo_index, GPUVAddr gpu_addr, uint32_t size,
                                   PixelFormat format, bool is_written);

    void UnbindComputeStorageBuffers();

    void BindComputeStorageBuffer(const VideoCommon::IR::ComputeCommand& command, size_t ssbo_index,
                                  const Shader::StorageBufferDescriptor& desc);

    void UnbindComputeTextureBuffers();

    void BindComputeTextureBuffer(size_t tbo_index, GPUVAddr gpu_addr, uint32_t size, PixelFormat format,
                                  bool is_written);

    /// Whether `[gpu_addr, gpu_addr + size)` maps to one device-contiguous range that ObtainBuffer
    /// can return at an offset aligned to `required_alignment` (power-of-two alignments only;
    /// the caller checks others on the returned offset). Changes no cache state.
    [[nodiscard]] bool CanObtainContinuousBuffer(GPUVAddr gpu_addr, uint32_t size,
                                                 uint32_t required_alignment = 1) const;

    [[nodiscard]] std::pair<Buffer*, uint32_t> ObtainBuffer(GPUVAddr gpu_addr, uint32_t size,
                                                       ObtainBufferSynchronize sync_info,
                                                       ObtainBufferOperation post_op);

    [[nodiscard]] std::pair<Buffer*, uint32_t> ObtainCPUBuffer(DAddr gpu_addr, uint32_t size,
                                                          ObtainBufferSynchronize sync_info,
                                                          ObtainBufferOperation post_op);
    /// Return true when there are uncommitted buffers to be downloaded
    [[nodiscard]] bool HasUncommittedFlushes() const noexcept;

    void AccumulateFlushes();

    /// Commit asynchronous downloads
    void CommitAsyncFlushes();
    void CommitAsyncFlushesHigh();

    /// Pop asynchronous downloads. The caller holds the mutex once: it is released during the copies.
    void PopAsyncFlushes();
    void PopAsyncBuffers();

    /// Lock-free: true when guest memory of the range may miss GPU writes that are not copied until
    /// the guest accesses them
    [[nodiscard]] bool MayDeferReadback(DAddr addr, uint64_t size) const noexcept {
        return deferred_readbacks.MayDefer(addr, size);
    }

    /// Opens the watched pages around a range that the guest accesses. Needs no work of the GPU.
    void OpenWatchedReadbacks(DAddr addr, uint64_t size);

    /// Copies the deferred readbacks around a range that the guest accesses, on the GPU thread
    void FetchDeferredReadbacks(DAddr addr, uint64_t size);

    /// Copies the deferred readbacks of a range that the guest unmaps
    void DropDeferredReadbacks(DAddr addr, uint64_t size);

    /// Applies the page releases PopAsyncFlushes queued, without the cache mutex
    void ApplyQueuedReleases() {
        device_memory.ApplyQueuedReleases();
    }

    void InvalidateReadbackReferences(DAddr device_addr, uint64_t size);

    /// Whether DMACopy accelerates this copy; otherwise MaxwellDMA copies it through tracked
    /// guest memory writes. Caller holds the mutex.
    [[nodiscard]] bool AcceptsDMACopy(GPUVAddr src_address, GPUVAddr dest_address, uint64_t amount);

    bool DMACopy(GPUVAddr src_address, GPUVAddr dest_address, uint64_t amount);

    /// Whether DMAClear accelerates this clear; otherwise MaxwellDMA writes through tracked memory.
    /// Caller holds the mutex.
    [[nodiscard]] bool AcceptsDMAClear(GPUVAddr dst_address, uint64_t amount);

    bool DMAClear(GPUVAddr src_address, uint64_t amount, uint32_t value);

    /// Return true when a CPU region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(DAddr addr, size_t size);

    /// Lock-free: true when the region may hold a download that keeps it unreadable by the
    /// CPU until it is published.
    [[nodiscard]] bool AwaitsProtectedDownload(DAddr addr, size_t size) const noexcept {
        return coherence_manager.AwaitsProtectedDownload(
            Coherence::Manager::ProtectedDomain::Buffer, addr, size);
    }

    /// Wait until every protected download overlapping the exact byte range is published.
    void WaitProtectedDownload(DAddr addr, size_t size) const noexcept {
        coherence_manager.WaitProtectedDownload(
            Coherence::Manager::ProtectedDomain::Buffer, addr, size);
    }

    /// Lock-free: true when at least one committed batch marked its pages read-cached.
    /// Keeps hot-toggling skip_readback_wait on mid-game from bypassing already-committed batches.
    [[nodiscard]] bool HasReadCachedProtectedDownloads() const noexcept {
        return full_read_cached_batches.load(std::memory_order_acquire) != 0;
    }

    /// Return true when every GPU write in the region waits in a download that keeps it
    /// unreadable by the CPU until it is published.
    [[nodiscard]] bool IsGpuModifiedRegionProtected(DAddr addr, size_t size);

    /// The latest committed downloads stay unreadable by the CPU until they are published.
    [[nodiscard]] bool PendingDownloadsProtected() const noexcept {
        return pending_downloads_protected;
    }

    /// Return true when a committed download the CPU can read before its publication is
    /// still in flight.
    [[nodiscard]] bool HasUnprotectedDownloads() const noexcept {
        return unprotected_downloads != 0;
    }

    [[nodiscard]] bool MayHaveGpuWrites(DAddr addr, size_t size) const noexcept {
        return coherence_manager.AnyGpuModifiedDevicePages(addr, size);
    }

    /// Lock-free: false when DownloadMemory has nothing to do for these pages
    [[nodiscard]] bool MayNeedDownload(DAddr addr, size_t size) const noexcept {
        return MayHaveGpuWrites(addr, size) || AwaitsProtectedDownload(addr, size) ||
               coherence_manager.DependenciesEnabled();
    }

    /// Lock-free: false proves that no compute dispatch ever wrote this memory
    [[nodiscard]] bool MayHaveComputeWrites(DAddr addr, size_t size) const noexcept {
        return coherence_manager.MayHaveComputeWrites(addr, size);
    }

    /// Lock-free: changes when a dispatch writes a page no dispatch wrote before
    [[nodiscard]] uint64_t ComputeWriteEpoch() const noexcept {
        return coherence_manager.ComputeWriteEpoch();
    }

    /// Return true when a region is registered on the cache
    [[nodiscard]] bool IsRegionRegistered(DAddr addr, size_t size);

    /// Return true when a CPU region is modified from the CPU
    [[nodiscard]] bool IsRegionCpuModified(DAddr addr, size_t size);

    void SetDrawIndirect(
        const VideoCommon::IR::IndirectArgs* current_draw_indirect_) {
        current_draw_indirect = current_draw_indirect_;
    }

    /// Raised when a host buffer is deleted: what was bound to it must be resolved again
    void BindToChannel(int32_t id) {
        if (had_const_buffer_write) {
            had_const_buffer_write = false;
            content_signal.Raise();
        }
        VideoCommon::ChannelSetupCaches<BufferCacheChannelInfo>::BindToChannel(id);
    }

    [[nodiscard]] uint64_t BindingSignal() const noexcept {
        return binding_signal.Value();
    }

    /// Raised when tracked bytes are written by the guest CPU, the GPU or a copy engine. Engine
    /// uploads of constant buffers raise the uniform slots of Maxwell3D instead.
    /// Returns the host pointer to the 4 KiB page containing offset within the bound uniform
    /// buffer when it matches gpu_addr at the current mapping generation, avoiding a GPU page walk.
    [[nodiscard]] const uint8_t* UniformBufferHostPage(size_t stage, uint32_t slot, GPUVAddr gpu_addr,
                                                  uint32_t offset) const noexcept {
        const BufferCacheChannelInfo::UniformSource& source =
            channel_state->uniform_sources[stage][slot];
        const Binding& binding = channel_state->uniform_buffers[stage][slot];
        if (binding.device_addr != 0 && offset + sizeof(uint32_t) <= binding.size &&
            source.address == gpu_addr &&
            source.mapping_generation == gpu_memory->MappingGeneration()) [[likely]] {
            return device_memory.template GetPointer<uint8_t>((binding.device_addr + offset) &
                                                         ~DAddr{0xFFF});
        }
        return nullptr;
    }

    [[nodiscard]] uint64_t ContentSignal() const noexcept {
        return content_signal.Value();
    }

    /// Raised by engine writes to guest memory (inline uploads, copy engine writes), which can
    /// land on bytes no host buffer holds. GPU writes, uploads and CPU writes leave it alone.
    [[nodiscard]] uint64_t EngineWriteSignal() const noexcept {
        return engine_write_signal.Value();
    }

    /// An engine wrote guest memory without EngineWriteMemory
    void NoteEngineWrite() noexcept {
        engine_write_signal.Raise();
        content_signal.Raise();
    }

    /// Writes to pages already CPU-modified go unreported until the guest synchronizes
    void OnGuestSynchronization() noexcept {
        guest_sync_signal.Raise();
    }

    [[nodiscard]] uint64_t GuestSyncSignal() const noexcept {
        return guest_sync_signal.Value();
    }

    /// True when CPU writes to the range may have gone unreported: one of its pages is already
    /// CPU-modified, or untracked
    [[nodiscard]] bool HasUnreportedCpuWrites(DAddr begin, DAddr end) const noexcept {
        return memory_tracker.HasCpuWork(begin, end - begin);
    }

    [[nodiscard]] std::pair<Buffer*, uint32_t> GetDrawIndirectCount();

    [[nodiscard]] std::pair<Buffer*, uint32_t> GetDrawIndirectBuffer();

    template <typename Func>
    void BufferOperations(Func&& func) {
        do {
            channel_state->has_deleted_buffers = false;
            func();
        } while (channel_state->has_deleted_buffers);
    }

    Common::RecursiveMutex mutex{"buffer cache"};
    Runtime& runtime;

private:
    template <typename Func>
    static void ForEachEnabledBit(uint32_t enabled_mask, Func&& func) {
        for (uint32_t index = 0; enabled_mask != 0; ++index, enabled_mask >>= 1) {
            const int disabled_bits = std::countr_zero(enabled_mask);
            index += disabled_bits;
            enabled_mask >>= disabled_bits;
            func(index);
        }
    }

    /// Sum of the write versions of the buffers holding parts of [begin, end), with the buffer
    /// holding all of it in @p whole when one does, and in @p any whether one holds a part.
    /// Nullopt for a range too large to walk.
    [[nodiscard]] std::optional<uint32_t> RangeWriteVersion(DAddr begin, DAddr end, BufferId* whole,
                                                       bool* any = nullptr) const noexcept {
        // Uniform ranges are at most 64 KiB
        static constexpr uint64_t MAX_WALKED_PAGES = 4;
        if (begin == 0 || begin >= end ||
            ((end - 1) >> CACHING_PAGEBITS) - (begin >> CACHING_PAGEBITS) >= MAX_WALKED_PAGES ||
            ((end - 1) >> CACHING_PAGEBITS) >= page_table.size()) {
            return std::nullopt;
        }
        uint32_t sum = 0;
        const uint64_t page_end = ((end - 1) >> CACHING_PAGEBITS) + 1;
        for (uint64_t page = begin >> CACHING_PAGEBITS; page < page_end;) {
            const BufferId buffer_id = page_table[page];
            if (!buffer_id) {
                ++page;
                continue;
            }
            const Buffer& buffer = slot_buffers[buffer_id];
            sum += buffer.WriteVersion();
            if (any) {
                *any = true;
            }
            if (whole && buffer.IsInBounds(begin, end - begin)) {
                *whole = buffer_id;
            }
            page = Common::DivCeil(buffer.CpuAddr() + buffer.SizeBytes(), CACHING_PAGESIZE);
        }
        return sum;
    }

    template <typename Func>
    void ForEachBufferInRange(DAddr device_addr, uint64_t size, Func&& func) {
        const uint64_t page_end = Common::DivCeil(device_addr + size, CACHING_PAGESIZE);
        for (uint64_t page = device_addr >> CACHING_PAGEBITS; page < page_end;) {
            const BufferId buffer_id = page_table[page];
            if (!buffer_id) {
                ++page;
                continue;
            }
            Buffer& buffer = slot_buffers[buffer_id];
            func(buffer_id, buffer);

            const DAddr end_addr = buffer.CpuAddr() + buffer.SizeBytes();
            page = Common::DivCeil(end_addr, CACHING_PAGESIZE);
        }
    }

    uint64_t RunGarbageCollector();

    /// A buffer the collector evicts once the GPU has copied its data to the host
    struct EvictionReadback {
        BufferId id; ///< Null once the buffer is gone
        uint64_t tick;
        uint64_t last_use_tick;
        uint64_t lru_tick;
        uint64_t size_bytes;
        Async_Buffer staging;
        boost::container::small_vector<BufferCopy, 4> copies;
    };

    /// Deletes a buffer, after writing its GPU data to guest memory. Returns the bytes it freed.
    uint64_t EvictBuffer(BufferId buffer_id);

    [[nodiscard]] bool IsEvictionQueued(BufferId buffer_id) const;

    /// Starts the readback of a buffer to evict. False when it can be evicted right now.
    [[nodiscard]] bool QueueEvictionReadback(BufferId buffer_id);

    /// The buffer is going away: its slot can be used again, the copy must not be written back
    void CancelEvictionReadback(BufferId buffer_id);

    /// Evicts the buffers whose readback is done and that nothing used since. Never waits.
    uint64_t FinishEvictionReadbacks();

    /// False when the buffer is in use again and has to stay
    [[nodiscard]] bool WriteEvictedData(const EvictionReadback& readback);

    void BindHostIndexBuffer();

    void BindHostVertexBuffers();

    void BindHostDrawIndirectBuffers();

    void BindHostGraphicsUniformBuffers(size_t stage);

    /// Returns true when the binding used ephemeral per-tick memory (stream or in-place hold)
    bool BindHostGraphicsUniformBuffer(size_t stage, uint32_t index);

    bool BindHostGraphicsUniformBufferData(size_t stage, uint32_t index);

    void BindHostGraphicsStorageBuffers(size_t stage);

    void BindHostGraphicsTextureBuffers(size_t stage);

    /// @param mark_written Called for a written buffer that is not sparse
    template <typename MarkWritten>
    void BindHostStorageBuffer(const Binding& binding, bool is_written, MarkWritten&& mark_written);

    template <typename MarkWritten>
    void BindHostTextureBuffer(const TextureBufferBinding& binding, bool is_written,
                               MarkWritten&& mark_written);

    void BindHostTransformFeedbackBuffers();

    void BindHostComputeUniformBuffers();

    void BindHostComputeStorageBuffers();

    void BindHostComputeTextureBuffers();

    void DoUpdateGraphicsBuffers(bool is_indexed);

    void DoUpdateComputeBuffers(const VideoCommon::IR::ComputeCommand& command);

    /// Index buffer of the current draw and the part of it the draw reads
    struct IndexRange {
        GPUVAddr begin;
        GPUVAddr end;
        uint32_t first;
        uint32_t count;
        uint32_t index_bytes;
        VideoCommon::IR::IndexFormat format;
        VideoCommon::IR::Topology topology;
        /// Indices the guest wrote in its command list, not in a buffer
        std::span<const uint8_t> inline_indices;
    };
    [[nodiscard]] IndexRange CurrentIndexRange() const;

    /// Vertices of the current draw, when it has no index buffer
    struct VertexRange {
        VideoCommon::IR::Topology topology;
        uint32_t first;
        uint32_t count;
    };
    [[nodiscard]] VertexRange CurrentVertexRange() const;

    /// A buffer that transform feedback captures shader outputs in
    struct CaptureBuffer {
        GPUVAddr address;
        uint32_t size;
        bool is_enabled;
        bool has_outputs;
    };
    [[nodiscard]] bool CapturesOutputs() const;
    [[nodiscard]] CaptureBuffer CurrentCaptureBuffer(uint32_t index) const;

    /// Does the index with all bits set start a new primitive
    [[nodiscard]] bool RestartsPrimitives() const {
        return ir_draw->raster->primitive_restart != 0;
    }
    [[nodiscard]] uint32_t VertexStride(size_t index) const {
        return ir_draw->vertex_buffers->buffers[index].stride;
    }

    void UpdateIndexBuffer();

    void UpdateVertexBuffers();

    void UpdateVertexBuffer(uint32_t index);

    void UpdateDrawIndirect();

    void UpdateUniformBuffers(size_t stage);

    void UpdateStorageBuffers(size_t stage);

    void UpdateTextureBuffers(size_t stage);

    void UpdateTransformFeedbackBuffers();

    void UpdateTransformFeedbackBuffer(uint32_t index);

    void UpdateComputeUniformBuffers(const VideoCommon::IR::ComputeCommand& command);

    void UpdateComputeStorageBuffers();

    void UpdateComputeTextureBuffers();

    /// A tracked write is one the bitmap of written pages records
    void MarkWrittenBuffer(BufferId buffer_id, DAddr device_addr, uint32_t size, bool tracked = false);

    void MarkWrittenStorageBuffer(const Binding& binding, bool readback, bool tracked = false);

    void MarkWrittenWithoutReadback(BufferId buffer_id, DAddr device_addr, uint32_t size);

    void NoteGpuWrite(DAddr device_addr, uint64_t size) {
        content_signal.Raise();
        if (binding_compute) {
            coherence_manager.MarkComputeWrite(device_addr, size);
        }
    }

    /// Write tracking words of a written binding, or disabled ones when it cannot be tracked
    bool SetWriteTrackingSlot(uint32_t slot, DAddr device_addr, uint32_t texel_size);

    [[nodiscard]] BufferId FindBuffer(DAddr device_addr, uint32_t size);

    [[nodiscard]] OverlapResult ResolveOverlaps(DAddr device_addr, uint32_t wanted_size);

    void JoinOverlap(BufferId new_buffer_id, BufferId overlap_id, bool accumulate_stream_score);

    [[nodiscard]] BufferId CreateBuffer(DAddr device_addr, uint32_t wanted_size);

    void Register(BufferId buffer_id);

    void Unregister(BufferId buffer_id);

    template <bool insert>
    void ChangeRegister(BufferId buffer_id);

    void TouchBuffer(Buffer& buffer, BufferId buffer_id) noexcept;

    bool SynchronizeBuffer(Buffer& buffer, DAddr device_addr, uint32_t size, TransferUse use);

    /// @param uploads Receives the ranges of the buffer that were uploaded
    bool SynchronizeBuffer(Buffer& buffer, DAddr device_addr, uint32_t size, TransferUse use,
                           boost::container::small_vector<BufferCopy, 4>& uploads);

    void UploadMemory(Buffer& buffer, uint64_t total_size_bytes, std::span<BufferCopy> copies);

    void SplitAroundGpuWrittenResults(DAddr buffer_addr, const BufferCopy& copy,
                                      std::vector<BufferCopy>& out) const;

    void MappedUploadMemory(Buffer& buffer, uint64_t total_size_bytes, std::span<BufferCopy> copies);

    /// One staging buffer for `copies` (src offsets relative to it).
    void MappedUploadSlice(Buffer& buffer, uint64_t total_size_bytes, std::span<BufferCopy> copies);

    /// Records the copies of an upload, ahead of the open pass when nothing recorded uses their
    /// destination. Otherwise it marks them used, so later uploads stay behind this one.
    void RecordUpload(Buffer& buffer, Async_Buffer& staging, std::span<const BufferCopy> copies);

    /// Whether the host can read the buffer itself, without a copy
    [[nodiscard]] bool CanReadInPlace(const Buffer& buffer, uint64_t size) const;

    /// Tick of the last commands that used the buffer
    [[nodiscard]] static uint64_t LastUseTick(const Buffer& buffer);

    /// Tells the texture cache which guest bytes a readback replaced
    void RecordDownload(DAddr device_addr, uint64_t size);

    /// Calls func(address, size) for whole pages with GPU data, except those the guest has
    /// written since
    template <typename Func>
    void ForEachReadbackPages(DAddr device_addr, uint64_t size, Func&& func);

    void DownloadBufferMemory(Buffer& buffer_id);

    void DownloadBufferMemory(Buffer& buffer_id, DAddr device_addr, uint64_t size);

    /// Clears the bindings to buffers about to be deleted, and marks what they fed as dirty
    template <typename IsDeleted>
    void UnbindDeletedBuffers(IsDeleted&& is_deleted);

    /// Keeps the host buffer until the GPU is done with it, and frees its slot
    void RetireBuffer(BufferId buffer_id);

    void DeleteBuffer(BufferId buffer_id, bool do_not_mark = false);

    void RetireReplacedBuffers(std::span<const BufferId> replaced_ids);

    [[nodiscard]] Binding StorageBufferBinding(GPUVAddr ssbo_addr,
                                               const Shader::StorageBufferDescriptor& desc) const;

    [[nodiscard]] Binding ResolveStorageBuffer(GPUVAddr ssbo_addr, uint32_t cbuf_index, uint32_t cbuf_offset,
                                               bool is_written) const;

    [[nodiscard]] TextureBufferBinding GetTextureBufferBinding(GPUVAddr gpu_addr, uint32_t size,
                                                               PixelFormat format);

    void CancelPendingDownload(DAddr base_addr, uint64_t size);

    void ClearDownload(DAddr base_addr, uint64_t size);

    void DiscardOverwrittenGpuData(DAddr device_addr, uint64_t size);
    void ConstBufferWriteMemoryImpl(DAddr device_addr, uint64_t size);

    void InlineMemoryImplementation(DAddr dest_address, size_t copy_size,
                                    std::span<const uint8_t> inlined_buffer);

    Tegra::MaxwellDeviceMemoryManager& device_memory;

    // Owned by this cache: a new renderer/scheduler must never reuse retired staging offsets.
    TransferProfile transfers;
    UniformStreamReuse<Runtime> uniform_stream_reuse;

    std::array<std::array<std::atomic<uint32_t>, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES>
        prefetch_sizes{};
    std::array<std::array<UniformPrefetch, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES>
        prefetch_slots{};
    bool prefetch_slots_used{};
    const void* prefetch_channel{};

    Common::SlotVector<Buffer> slot_buffers;
    TimelineDestructionQueue<Buffer, 8> delayed_destruction_ring;
    Coherence::Manager& coherence_manager;
    Coherence::ManagerMode coherence_mode = Coherence::ManagerMode::Off;

    const VideoCommon::IR::IndirectArgs* current_draw_indirect{};

    uint32_t last_index_count = 0;

    MemoryTracker memory_tracker;
    mutable EmptyStorageBufferWarningCounter empty_storage_warnings;

    /// Part of a guest range that is continuous in device memory
    struct SparseBufferPart {
        DAddr device_addr{};
        uint32_t size{};
        uint32_t offset{};
        BufferId buffer_id;
        uint64_t content_version{};
    };

    /// Host buffer assembled from the parts of a guest range that is not continuous in device
    /// memory. It is not registered, only the buffers of its parts track guest memory.
    struct SparseBuffer {
        const Tegra::MemoryManager* gpu_memory{};
        GPUVAddr gpu_addr{};
        uint32_t size{};
        /// Size of the host buffer, it stops after the last part
        uint32_t capacity{};
        BufferId buffer_id;
        /// Mapping generation of the address space the parts were found at
        uint64_t mapping_generation{};
        uint64_t frame_tick{};
        /// Draw or dispatch the buffer was last bound by
        uint64_t bind_tick{};
        std::vector<SparseBufferPart> parts;
    };

    struct SparseBinding {
        BufferId buffer_id;
        uint32_t offset{};
        uint32_t size{};
    };

    [[nodiscard]] SparseBuffer& FindSparseBuffer(GPUVAddr gpu_addr, uint32_t size);

    /// Finds the parts of the buffer holding a guest range and their buffers
    void UpdateSparseBuffer(GPUVAddr gpu_addr, uint32_t size);

    void ResolveSparseBufferPart(SparseBufferPart& part);

    /// Where a guest range is in the buffer assembled for it
    [[nodiscard]] SparseBinding GetSparseBinding(GPUVAddr gpu_addr, uint32_t size);

    /// Brings the buffer holding a guest range up to date with its parts
    SparseBinding SynchronizeSparseBuffer(GPUVAddr gpu_addr, uint32_t size);

    void ResizeSparseBuffer(SparseBuffer& sparse, uint32_t capacity);

    /// Guest address a binding has in an assembled buffer bound by the same draw or dispatch,
    /// zero when it is not part of one
    [[nodiscard]] GPUVAddr FindSparseAlias(const Binding& binding, bool is_written) const;

    /// Tracks what the GPU is about to write in an assembled buffer
    void MarkSparseWrite(GPUVAddr gpu_addr, uint32_t size);

    void RemoveUnusedSparseBuffers();

    void MarkBuffersCpuDirty(DAddr device_addr, uint64_t size) {
        cpu_dirty_signal.Raise();
        ForEachBufferInRange(device_addr, size, [](BufferId, Buffer& buffer) {
            buffer.ClearAllPagesClean();
            buffer.BumpCpuWriteVersion();
        });
    }

    void MarkBufferContentChanged(Buffer& buffer, DAddr changed_addr = 0,
                                  uint64_t changed_size = std::numeric_limits<uint64_t>::max()) noexcept {
        buffer.BumpWriteVersion();
        const uint64_t previous_version = buffer.content_version;
        buffer.content_version = ++content_version;
        // A large canonical buffer can contain many independent sparse parts. Updating one
        // part must not cause every other part to be copied again on its next use.
        if (changed_size == std::numeric_limits<uint64_t>::max() || !buffer.has_sparse_references) {
            return;
        }
        const DAddr changed_end = changed_addr + changed_size;
        for (SparseBuffer& sparse : sparse_buffers) {
            for (SparseBufferPart& part : sparse.parts) {
                if (part.buffer_id && &slot_buffers[part.buffer_id] == &buffer &&
                    part.content_version == previous_version &&
                    (part.device_addr >= changed_end ||
                     part.device_addr + part.size <= changed_addr)) {
                    part.content_version = buffer.content_version;
                }
            }
        }
    }

    std::vector<SparseBuffer> sparse_buffers;
    std::vector<std::pair<GPUVAddr, uint32_t>> sparse_writes;
    std::vector<std::pair<DAddr, uint64_t>> gpu_written_results;
    std::vector<BufferCopy> split_upload_copies;
    uint64_t sparse_bind_tick = 0;
    bool has_bound_sparse = false;
    bool has_written_sparse = false;
    Bindings::LocalSignal binding_signal;
    Bindings::LocalSignal cpu_dirty_signal;
    Bindings::Signal content_signal;
    Bindings::Signal engine_write_signal;
    Bindings::Signal guest_sync_signal;
    bool had_const_buffer_write = false;
    const void* graphics_state_owner = nullptr;
    const void* graphics_state_channel = nullptr;
    /// The signals at the start of the current geometry bind
    Bindings::GeometryStamp geometry_stamp{};
    /// What the vertex buffers were last touched/marked used against
    const void* vertex_touch_channel = nullptr;
    uint64_t vertex_touch_frame = 0;
    uint64_t vertex_touch_tick = 0;
    uint64_t vertex_touch_binding = 0;
    uint64_t vertex_touch_dirty = 0;
    /// The dirty flags of the vertex buffers
    const VideoCommon::IR::DirtyState::Flags vertex_dirty_mask = [] {
        VideoCommon::IR::DirtyState::Flags mask;
        for (uint32_t index = 0; index < NUM_VERTEX_BUFFERS; ++index) {
            mask[Dirty::VertexBuffer0 + index] = true;
        }
        return mask;
    }();
    /// What the index buffer was last synchronized against, and its range
    Bindings::GeometryStamp index_sync_stamp{};
    DAddr index_sync_address = 0;
    uint32_t index_sync_size = 0;
    uint64_t index_sync_dirty = 0;
    uint32_t index_sync_cpu_version = 0;

    [[nodiscard]] Bindings::GeometryStamp CurrentGeometryStamp() const {
        return Bindings::GeometryStamp{
            .channel = channel_state,
            .buffer_binding = binding_signal.Value(),
            .buffer_content = content_signal.Value(),
            .frame = frame_tick,
            .tick = runtime.CurrentTick(),
        };
    }
    uint64_t content_version = 0;

    [[nodiscard]] bool CoherenceGranulesActive() const noexcept {
        return coherence_mode != Coherence::ManagerMode::Off;
    }

    void NotifyDiscardedGpuWrite(DAddr addr, uint64_t size) {
        if (CoherenceGranulesActive()) [[unlikely]] {
            coherence_manager.OnDeviceRange(
                device_memory, Coherence::Manager::RangeEvent::DiscardedGpuWrite, addr, size);
        }
    }

    void AddGpuModifiedRange(DAddr addr, uint64_t size) {
        if (size == 0) {
            return;
        }
        if (CoherenceGranulesActive()) [[unlikely]] {
            coherence_manager.OnDeviceRange(device_memory,
                                            Coherence::Manager::RangeEvent::BufferGpuWrite, addr,
                                            size);
        }
        coherence_manager.AddBufferGpuModifiedRange(addr, size);
    }

    void SubtractGpuModifiedRange(DAddr addr, uint64_t size) {
        coherence_manager.SubtractBufferGpuModifiedRange(addr, size);
    }

    template <typename Func>
    void ForEachGpuModifiedInRange(DAddr addr, uint64_t size, Func&& func) const {
        coherence_manager.ForEachBufferGpuModifiedInRange(addr, size, std::forward<Func>(func));
    }

    void AddUncommittedGpuModifiedRange(DAddr addr, uint64_t size) {
        coherence_manager.AddBufferUncommittedGpuWrite(addr, size);
    }

    void AddUntrackedGpuWrite(DAddr addr, uint64_t size) {
        coherence_manager.AddBufferUntrackedGpuWrite(addr, size);
    }

    bool binding_compute{};
    /// Page releases are queued while PopAsyncBuffers runs under the cache mutex
    bool queue_count_releases = false;
    /// PopAsyncBuffers copies to guest memory without the cache mutex
    ReadbackPublication publication;

    /// Whether the copy of a block to guest memory waits for the guest to access it. Adds the blocks
    /// to open again after this commit to resumed.
    [[nodiscard]] bool DefersReadback(DAddr block_addr, std::vector<DAddr>& resumed);

    void PublishDeferredReadback(DAddr addr, uint64_t size);
    void OpenWatchedReadback(DAddr addr, uint64_t size);

    // Async Buffers
    Common::OverlapRangeSet<DAddr> async_downloads;
    DeferredReadbacks deferred_readbacks;
    std::deque<std::optional<Async_Buffer>> async_buffers;
    std::deque<boost::container::small_vector<BufferCopy, 4>> pending_downloads;
    /// Separate flags keep data staging allocations at their original sizes.
    std::deque<std::optional<Async_Buffer>> pending_readback_flags;
    std::deque<std::vector<uint64_t>> pending_readback_flag_offsets;
    /// First page flag of each pending copy limited to the pages compute shaders marked
    std::deque<std::vector<uint64_t>> pending_tracked_flag_offsets;
    std::deque<std::vector<Common::ReadbackCpuCopy>> pending_readback_cpu_copies;
    /// Ranges of each pending download that guest memory did not get newer data for since
    std::deque<Common::RangeSet<DAddr>> pending_download_ranges;
    std::atomic<uint32_t> queued_downloads{0};
    // Pages kept unreadable by the CPU (or tracked for store ordering) until their
    // asynchronous download is published.
    std::deque<boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>> pending_protected_ranges;
    // Coalesced 4 KiB page runs whose read_cached_counts were incremented on commit.
    std::deque<boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>> pending_read_cached_ranges;
    std::atomic<uint32_t> full_read_cached_batches{0};
    std::deque<bool> pending_unprotected_downloads;
    size_t unprotected_downloads = 0;
    bool pending_downloads_protected = true;
    std::deque<std::pair<uint64_t, uint64_t>> incomplete_downloads;
    uint64_t incomplete_download_bytes = 0;
    uint32_t compute_write_tracking_slots = 0;
    std::array<uint32_t, MAX_WRITE_TRACK_SLOTS * 2> compute_write_tracking{};
    std::optional<Async_Buffer> current_buffer;

    std::deque<Async_Buffer> async_buffers_death_ring;

    static constexpr uint64_t MAX_EVICTION_READBACK_BYTES = 64_MiB;
    std::deque<EvictionReadback> eviction_readbacks;
    uint64_t eviction_readback_bytes = 0;

    Common::ScratchBuffer<uint8_t> host_uint8_indices;
    Common::ScratchBuffer<uint8_t> host_quad_indices;

    struct LRUItemParams {
        using ObjectType = BufferId;
        using TickType = uint64_t;
    };
    Common::LeastRecentlyUsedCache<LRUItemParams> lru_cache;
    uint64_t frame_tick = 0;
    bool guest_ram_imported = false;
    /// Buffers created since the last TickFrame; ResolveOverlaps does not cut these
    std::vector<BufferId> frame_created_buffers;
    uint64_t total_used_memory = 0;
    MemoryBudget memory_levels{};
    BufferId inline_buffer_id;

    struct FindMemo {
        uint64_t page{~uint64_t{0}};
        uint64_t deletions{};
        DAddr begin{};
        DAddr end{};
        BufferId buffer_id{};
    };
    std::array<FindMemo, 256> find_memos{};
    uint64_t buffer_deletions = 0;

    std::array<BufferId, ((1ULL << 34) >> CACHING_PAGEBITS)> page_table;
    /// Raised each time a buffer is registered in or unregistered from page_table
    uint64_t page_table_generation = 1;
    Common::ScratchBuffer<uint8_t> tmp_buffer;

    MemoryUsageAccount* memory_usage = nullptr;
    uint64_t tracked_buffer_bytes = 0;
    EvictionReuploadCounter eviction_reuploads{};
};
} // namespace VideoCommon
