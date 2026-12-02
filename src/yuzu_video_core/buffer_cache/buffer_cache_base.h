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
#include <span>
#include <unordered_map>
#include <vector>

#include "yuzu_common/common_types.h"
#include "yuzu_common/div_ceil.h"
#include "yuzu_common/literals.h"
#include "yuzu_common/lru_cache.h"
#include "yuzu_common/range_sets.h"
#include "yuzu_common/readback_reference.h"
#include "yuzu_common/recursive_mutex.h"
#include "yuzu_common/scope_exit.h"
#include "yuzu_common/settings.h"
#include "yuzu_common/slot_vector.h"
#include "yuzu_video_core/buffer_cache/buffer_base.h"
#include "yuzu_video_core/buffer_cache/empty_storage_buffer_warning.h"
#include "yuzu_video_core/buffer_cache/gpu_modified_ranges.h"
#include "yuzu_video_core/buffer_cache/uniform_stream_reuse.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/delayed_destruction_ring.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/gpu_write_history.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/types.h"

namespace VideoCommon {
using BufferId = Common::SlotId;

using VideoCore::Surface::PixelFormat;
using namespace Common::Literals;

constexpr u32 NUM_VERTEX_BUFFERS = 32;
constexpr u32 NUM_TRANSFORM_FEEDBACK_BUFFERS = 4;
constexpr u32 NUM_GRAPHICS_UNIFORM_BUFFERS = 18;
constexpr u32 NUM_COMPUTE_UNIFORM_BUFFERS = 8;
constexpr u32 NUM_STORAGE_BUFFERS = 16;
constexpr u32 NUM_TEXTURE_BUFFERS = 32;
constexpr u32 NUM_STAGES = 5;

using UniformBufferSizes = std::array<std::array<u32, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES>;
using ComputeUniformBufferSizes = std::array<u32, NUM_COMPUTE_UNIFORM_BUFFERS>;

enum class ObtainBufferSynchronize : u32 {
    NoSynchronize = 0,
    FullSynchronize = 1,
    SynchronizeNoDirty = 2,
};

enum class ObtainBufferOperation : u32 {
    DoNothing = 0,
    MarkAsWritten = 1,
    DiscardWrite = 2,
    MarkQuery = 3,
};

static constexpr BufferId NULL_BUFFER_ID{0};
static constexpr u32 DEFAULT_SKIP_CACHE_SIZE = static_cast<u32>(4_KiB);

struct Binding {
    DAddr device_addr{};
    u32 size{};
    BufferId buffer_id;
    /// Guest address of a range that is not continuous in device memory, it is bound from the
    /// buffer assembled from its parts
    GPUVAddr sparse_gpu_addr{};
    bool is_sparse{};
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
    boost::container::small_vector<u64, NUM_VERTEX_BUFFERS> offsets;
    boost::container::small_vector<u64, NUM_VERTEX_BUFFERS> sizes;
    boost::container::small_vector<u64, NUM_VERTEX_BUFFERS> strides;
    u32 min_index{NUM_VERTEX_BUFFERS};
    u32 max_index{0};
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
    std::array<Binding, NUM_VERTEX_BUFFERS> vertex_buffers;
    std::array<std::array<Binding, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES> uniform_buffers;
    struct UniformSource {
        GPUVAddr address{};
        u64 mapping_generation{};
        u64 deleted_buffers_epoch{};
    };
    std::array<std::array<UniformSource, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES>
        uniform_sources{};
    std::array<std::array<Binding, NUM_STORAGE_BUFFERS>, NUM_STAGES> storage_buffers;
    std::array<std::array<TextureBufferBinding, NUM_TEXTURE_BUFFERS>, NUM_STAGES> texture_buffers;
    std::array<Binding, NUM_TRANSFORM_FEEDBACK_BUFFERS> transform_feedback_buffers;
    Binding count_buffer_binding;
    Binding indirect_buffer_binding;

    std::array<Binding, NUM_COMPUTE_UNIFORM_BUFFERS> compute_uniform_buffers;
    std::array<Binding, NUM_STORAGE_BUFFERS> compute_storage_buffers;
    std::array<TextureBufferBinding, NUM_TEXTURE_BUFFERS> compute_texture_buffers;

    std::array<u32, NUM_STAGES> enabled_uniform_buffer_masks{};
    u32 enabled_compute_uniform_buffer_mask = 0;

    const UniformBufferSizes* uniform_buffer_sizes{};
    const ComputeUniformBufferSizes* compute_uniform_buffer_sizes{};

    std::array<u32, NUM_STAGES> enabled_storage_buffers{};
    std::array<u32, NUM_STAGES> written_storage_buffers{};
    std::array<u32, NUM_STAGES> untracked_storage_buffers{};
    u32 enabled_compute_storage_buffers = 0;
    u32 written_compute_storage_buffers = 0;
    u32 untracked_compute_storage_buffers = 0;

    std::array<u32, NUM_STAGES> enabled_texture_buffers{};
    std::array<u32, NUM_STAGES> written_texture_buffers{};
    std::array<u32, NUM_STAGES> image_texture_buffers{};
    u32 enabled_compute_texture_buffers = 0;
    u32 written_compute_texture_buffers = 0;
    u32 image_compute_texture_buffers = 0;

    std::array<u32, 16> uniform_cache_hits{};
    std::array<u32, 16> uniform_cache_shots{};

    u32 uniform_buffer_skip_cache_size = DEFAULT_SKIP_CACHE_SIZE;

    bool has_deleted_buffers = false;

    std::array<u32, NUM_STAGES> dirty_uniform_buffers{};
    std::array<u32, NUM_STAGES> fast_bound_uniform_buffers{};
    std::array<std::array<u32, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES>
        uniform_buffer_binding_sizes{};
};

template <class P>
class BufferCache : public VideoCommon::ChannelSetupCaches<BufferCacheChannelInfo> {
    // Page size for caching purposes.
    // This is unrelated to the CPU page size and it can be changed as it seems optimal.
    static constexpr u32 CACHING_PAGEBITS = 16;
    static constexpr u64 CACHING_PAGESIZE = u64{1} << CACHING_PAGEBITS;
    /// Largest download kept unreadable by the CPU instead of delaying the fence signal.
    static constexpr u64 MAX_PROTECTED_DOWNLOAD_BYTES = 1_MiB;
    /// Staging bytes of buffer downloads the GPU has not executed yet, above which a commit
    /// waits for the oldest ones. Copies already executed but not published yet, texture
    /// downloads and a single larger download are not bounded by it.
    static constexpr u64 MAX_INCOMPLETE_DOWNLOAD_BYTES = 512_MiB;

    /// Device pages a tracked copy spans, with one flag each
    static constexpr u64 TrackedPages(DAddr device_addr, u64 size) {
        constexpr u64 page_size = 1ULL << WRITE_TRACK_PAGE_BITS;
        return (device_addr % page_size + size + page_size - 1) / page_size;
    }

    static constexpr bool IS_OPENGL = P::IS_OPENGL;
    static constexpr bool HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS =
        P::HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS;
    static constexpr bool HAS_FULL_INDEX_AND_PRIMITIVE_SUPPORT =
        P::HAS_FULL_INDEX_AND_PRIMITIVE_SUPPORT;
    static constexpr bool NEEDS_BIND_UNIFORM_INDEX = P::NEEDS_BIND_UNIFORM_INDEX;
    static constexpr bool NEEDS_BIND_STORAGE_INDEX = P::NEEDS_BIND_STORAGE_INDEX;
    static constexpr bool USE_MEMORY_MAPS = P::USE_MEMORY_MAPS;
    static constexpr bool SEPARATE_IMAGE_BUFFERS_BINDINGS = P::SEPARATE_IMAGE_BUFFER_BINDINGS;
    static constexpr bool USE_MEMORY_MAPS_FOR_UPLOADS = P::USE_MEMORY_MAPS_FOR_UPLOADS;

    static constexpr s64 DEFAULT_EXPECTED_MEMORY = 512_MiB;
    static constexpr s64 DEFAULT_CRITICAL_MEMORY = 1_GiB;
    static constexpr s64 TARGET_THRESHOLD = 4_GiB;

    // Debug Flags.

    static constexpr bool DISABLE_DOWNLOADS = true;

    using Maxwell = Tegra::Engines::Maxwell3D::Regs;

    using Runtime = typename P::Runtime;
    using Buffer = typename P::Buffer;
    using Async_Buffer = typename P::Async_Buffer;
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
    explicit BufferCache(Tegra::MaxwellDeviceMemoryManager& device_memory_, Runtime& runtime_);

    ~BufferCache();

    void TickFrame();

    void WriteMemory(DAddr device_addr, u64 size);

    /// The CPU will likely write the range but has not yet: marks it CPU-modified from its
    /// start up to the first page holding GPU-written data, and returns the bytes marked
    [[nodiscard]] u64 WriteMemoryAhead(DAddr device_addr, u64 size);

    /// The CPU wrote somewhere in the range: keeps what the GPU wrote there
    void CoarseWriteMemory(DAddr device_addr, u64 size);

    void CachedWriteMemory(DAddr device_addr, u64 size);

    bool OnCPUWrite(DAddr device_addr, u64 size);

    template <typename Wait>
    void WaitInPlaceReads(DAddr device_addr, u64 size, Wait&& wait) {
        if constexpr (!IS_OPENGL) {
            device_memory.ReleaseInPlaceReads(device_addr, size, std::forward<Wait>(wait));
        }
    }

    void DownloadMemory(DAddr device_addr, u64 size);

    std::optional<RasterizerDownloadArea> GetFlushArea(DAddr device_addr, u64 size);

    bool InlineMemory(DAddr dest_address, size_t copy_size, std::span<const u8> inlined_buffer);

    void BindGraphicsUniformBuffer(size_t stage, u32 index, GPUVAddr gpu_addr, u32 size);

    void DisableGraphicsUniformBuffer(size_t stage, u32 index);

    /// Decode thread, without the cache lock
    bool PrefetchUniform(size_t stage, u32 index, DAddr device_addr, u32 max_size,
                         UniformPrefetch& prefetch);
    u64 UniformPrefetchPosition();

    void ApplyUniformPrefetch(size_t stage, u32 index, const UniformPrefetch& prefetch);
    void ResetUniformPrefetch(u64 position);

    void UpdateGraphicsBuffers(bool is_indexed);

    void UpdateComputeBuffers();

    void UpdateComputeStorageAndTextureBuffers();

    /// Brings what the GPU wrote in assembled buffers back to the buffers of their parts, once the
    /// draw or dispatch writing them is recorded
    [[nodiscard]] bool HasSparseWrites() const noexcept {
        return !sparse_writes.empty();
    }

    void CopySparseWrites();

    void BindHostGeometryBuffers(bool is_indexed);

    void BindHostStageBuffers(size_t stage);

    /// Binds the uniform and storage buffers of a stage, leaving its texture buffers unbound
    void BindHostStageUniformAndStorageBuffers(size_t stage);

    /// Binds the texture buffers of a stage
    void BindHostStageTextureBuffers(size_t stage);

    /// Returns the host buffer with the offset and size of a vertex stream of the draw
    [[nodiscard]] std::tuple<Buffer*, u32, u32> VertexBufferBinding(u32 index);

    /// Returns the host buffer with the offset and size of the index buffer of the draw
    [[nodiscard]] std::tuple<Buffer*, u32, u32> IndexBufferBinding();

    /// Compute shaders that track their stores mark the device pages they write in a bitmap.
    /// The written buffers of a dispatch each fill two words of push constants, see SPIR-V.
    static constexpr u32 MAX_WRITE_TRACK_SLOTS = 12;
    static constexpr u32 WRITE_TRACK_PAGE_BITS = 12;
    static constexpr u32 WRITE_TRACK_DISABLED = ~0U;

    void BindHostComputeBuffers();

    void BindHostComputeStorageAndTextureBuffers();

    /// Marks currently resolved, contiguous written compute storage buffers as GPU-modified
    /// so CPU readbacks fault into FlushRegion while a deferred compute pipeline compiles.
    void MarkComputeStorageOutputsPending();

    template <typename Func>
    void ForEachBoundComputeStorageBuffer(Func&& func) const {
        ForEachEnabledBit(channel_state->enabled_compute_storage_buffers, [&](u32 index) {
            const Binding& binding = channel_state->compute_storage_buffers[index];
            const bool is_written =
                ((channel_state->written_compute_storage_buffers >> index) & 1) != 0;
            const bool untracked =
                ((channel_state->untracked_compute_storage_buffers >> index) & 1) != 0;
            func(index, binding, is_written, untracked);
        });
    }

    template <typename Func>
    void ForEachBoundComputeTextureBuffer(Func&& func) const {
        ForEachEnabledBit(channel_state->enabled_compute_texture_buffers, [&](u32 index) {
            const TextureBufferBinding& binding = channel_state->compute_texture_buffers[index];
            const bool is_written =
                ((channel_state->written_compute_texture_buffers >> index) & 1) != 0;
            func(index, binding, is_written);
        });
    }

    void BindComputeStorageBufferBinding(size_t ssbo_index, DAddr device_addr, u32 size,
                                         bool is_written, bool untracked_writes_only);

    void BindComputeTextureBufferBinding(size_t tbo_index, DAddr device_addr, u32 size,
                                         PixelFormat format, bool is_written, bool is_image);

    template <typename Func>
    void ForEachBoundGraphicsUniformBuffer(const std::array<u32, NUM_STAGES>& masks,
                                           Func&& func) const {
        for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
            ForEachEnabledBit(masks[stage], [&](u32 index) {
                const Binding& binding = channel_state->uniform_buffers[stage][index];
                if (binding.device_addr != 0 && binding.size != 0) {
                    func(binding.device_addr, binding.size);
                }
            });
        }
    }

    [[nodiscard]] Binding InspectGraphicsStorageBuffer(size_t stage, u32 cbuf_index,
                                                       u32 cbuf_offset, bool is_written) const;

    [[nodiscard]] Binding InspectComputeStorageBuffer(u32 cbuf_index, u32 cbuf_offset,
                                                      bool is_written) const;

    /// Next compute buffers are bound for a shader with this many write tracking slots
    void SetComputeWriteTracking(u32 slots);

    /// Push constant words of the write tracking slots of the bound compute buffers
    [[nodiscard]] std::span<const u32> ComputeWriteTracking() const noexcept {
        return std::span(compute_write_tracking.data(), compute_write_tracking_slots * 2);
    }

    [[nodiscard]] auto WriteTrackBitmap()
        requires(!IS_OPENGL)
    {
        return runtime.WriteTrackBitmap();
    }

    /// GPU-backed, contiguous compute storage ranges that this dispatch may write.
    template <typename Func>
    void ForEachWrittenComputeStorageBuffer(Func&& func) {
        const u32 written = channel_state->enabled_compute_storage_buffers &
                            channel_state->written_compute_storage_buffers;
        ForEachEnabledBit(written, [&](u32 index) {
            const Binding& binding = channel_state->compute_storage_buffers[index];
            if (binding.buffer_id == NULL_BUFFER_ID || binding.is_sparse || binding.size == 0) {
                return;
            }
            Buffer& buffer = slot_buffers[binding.buffer_id];
            func(buffer, buffer.Offset(binding.device_addr), binding.device_addr, binding.size);
        });
    }

    void SetUniformBuffersState(const std::array<u32, NUM_STAGES>& mask,
                                const UniformBufferSizes* sizes);

    void SetComputeUniformBufferState(u32 mask, const ComputeUniformBufferSizes* sizes);

    void UnbindGraphicsStorageBuffers(size_t stage);

    void BindGraphicsStorageBuffer(size_t stage, size_t ssbo_index, u32 cbuf_index, u32 cbuf_offset,
                                   bool is_written, bool untracked_writes_only);

    void UnbindGraphicsTextureBuffers(size_t stage);

    void BindGraphicsTextureBuffer(size_t stage, size_t tbo_index, GPUVAddr gpu_addr, u32 size,
                                   PixelFormat format, bool is_written, bool is_image);

    void UnbindComputeStorageBuffers();

    void BindComputeStorageBuffer(size_t ssbo_index, u32 cbuf_index, u32 cbuf_offset,
                                  bool is_written, bool untracked_writes_only);

    void UnbindComputeTextureBuffers();

    void BindComputeTextureBuffer(size_t tbo_index, GPUVAddr gpu_addr, u32 size, PixelFormat format,
                                  bool is_written, bool is_image);

    [[nodiscard]] std::pair<Buffer*, u32> ObtainBuffer(GPUVAddr gpu_addr, u32 size,
                                                       ObtainBufferSynchronize sync_info,
                                                       ObtainBufferOperation post_op);

    [[nodiscard]] std::pair<Buffer*, u32> ObtainCPUBuffer(DAddr gpu_addr, u32 size,
                                                          ObtainBufferSynchronize sync_info,
                                                          ObtainBufferOperation post_op);
    void FlushCachedWrites();

    /// Return true when there are uncommitted buffers to be downloaded
    [[nodiscard]] bool HasUncommittedFlushes() const noexcept;

    void AccumulateFlushes();

    /// Return true when the caller should wait for async downloads
    [[nodiscard]] bool ShouldWaitAsyncFlushes() const noexcept;

    /// Commit asynchronous downloads
    void CommitAsyncFlushes();
    void CommitAsyncFlushesHigh();

    /// Pop asynchronous downloads
    void PopAsyncFlushes();
    void PopAsyncBuffers();

    /// Applies the page releases PopAsyncFlushes queued, without the cache mutex
    void ApplyQueuedReleases() {
        device_memory.ApplyQueuedReleases();
    }

    void InvalidateReadbackReferences(DAddr device_addr, u64 size);

    bool DMACopy(GPUVAddr src_address, GPUVAddr dest_address, u64 amount);

    bool DMAClear(GPUVAddr src_address, u64 amount, u32 value);

    /// Return true when a CPU region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(DAddr addr, size_t size);

    /// Lock-free: true when the region may hold a download that keeps it unreadable by the
    /// CPU until it is published.
    [[nodiscard]] bool AwaitsProtectedDownload(DAddr addr, size_t size) const noexcept {
        return protected_download_pages.Any(addr, size);
    }

    /// Wait until every protected download overlapping the exact byte range is published.
    void WaitProtectedDownload(DAddr addr, size_t size) const noexcept {
        while (protected_download_pages.Any(addr, size)) {
            const u64 epoch = protected_download_epoch.load(std::memory_order_acquire);
            bool hit = false;
            {
                std::scoped_lock lk{protected_downloads_mutex};
                protected_downloads.ForEachInRange(addr, size,
                                                   [&](DAddr, DAddr, s32) { hit = true; });
            }
            if (!hit) {
                return;
            }
            protected_download_epoch.wait(epoch, std::memory_order_acquire);
        }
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
        return gpu_modified_pages.Any(addr, size);
    }

    /// Lock-free: false proves that no compute dispatch ever wrote this memory
    [[nodiscard]] bool MayHaveComputeWrites(DAddr addr, size_t size) const noexcept {
        return compute_writes.MayHaveWrites(addr, size);
    }

    /// Lock-free: changes when a dispatch writes a page no dispatch wrote before
    [[nodiscard]] u64 ComputeWriteEpoch() const noexcept {
        return compute_writes.Epoch();
    }

    /// Return true when a region is registered on the cache
    [[nodiscard]] bool IsRegionRegistered(DAddr addr, size_t size);

    /// Return true when a CPU region is modified from the CPU
    [[nodiscard]] bool IsRegionCpuModified(DAddr addr, size_t size);

    void SetDrawIndirect(
        const Tegra::Engines::DrawManager::IndirectParams* current_draw_indirect_) {
        current_draw_indirect = current_draw_indirect_;
    }

    [[nodiscard]] u64 DeletedBuffersEpoch() const noexcept {
        return deleted_buffers_epoch;
    }

    [[nodiscard]] u64 GpuWriteEpoch() const noexcept {
        return gpu_write_epoch;
    }

    [[nodiscard]] bool HasSparseBindings() const noexcept {
        return has_bound_sparse || has_written_sparse;
    }

    // False when the update deleted a buffer or bound a sparse one: kept bindings may be stale
    [[nodiscard]] bool RebindIndexBuffer();
    [[nodiscard]] bool UpdateKeptDrawBuffers(bool is_indexed);
    [[nodiscard]] bool UpdateKeptGraphicsBuffers(bool is_indexed);

    void BindKeptUniformBuffer(size_t stage, u32 index);

    [[nodiscard]] std::pair<Buffer*, u32> GetDrawIndirectCount();

    [[nodiscard]] std::pair<Buffer*, u32> GetDrawIndirectBuffer();

    template <typename Func>
    void BufferOperations(Func&& func) {
        do {
            channel_state->has_deleted_buffers = false;
            func();
        } while (channel_state->has_deleted_buffers);
    }

    Common::RecursiveMutex mutex;
    Runtime& runtime;

private:
    template <typename Func>
    static void ForEachEnabledBit(u32 enabled_mask, Func&& func) {
        for (u32 index = 0; enabled_mask != 0; ++index, enabled_mask >>= 1) {
            const int disabled_bits = std::countr_zero(enabled_mask);
            index += disabled_bits;
            enabled_mask >>= disabled_bits;
            func(index);
        }
    }

    template <typename Func>
    void ForEachBufferInRange(DAddr device_addr, u64 size, Func&& func) {
        const u64 page_end = Common::DivCeil(device_addr + size, CACHING_PAGESIZE);
        for (u64 page = device_addr >> CACHING_PAGEBITS; page < page_end;) {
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

    static bool IsRangeGranular(DAddr device_addr, size_t size) {
        return (device_addr & ~Core::DEVICE_PAGEMASK) ==
               ((device_addr + size) & ~Core::DEVICE_PAGEMASK);
    }

    void RunGarbageCollector();

    void BindHostIndexBuffer();

    void BindHostVertexBuffers();

    void BindHostDrawIndirectBuffers();

    void BindHostGraphicsUniformBuffers(size_t stage);

    void BindHostGraphicsUniformBuffer(size_t stage, u32 index, u32 binding_index, bool needs_bind);

    void BindHostGraphicsStorageBuffers(size_t stage);

    void BindHostGraphicsTextureBuffers(size_t stage);

    void BindHostTransformFeedbackBuffers();

    void BindHostComputeUniformBuffers();

    void BindHostComputeStorageBuffers();

    void BindHostComputeTextureBuffers();

    void DoUpdateGraphicsBuffers(bool is_indexed);

    void DoUpdateComputeBuffers();

    void DoUpdateComputeStorageAndTextureBuffers();

    void UpdateIndexBuffer();

    void UpdateVertexBuffers();

    void UpdateVertexBuffer(u32 index);

    void UpdateDrawIndirect();

    void UpdateUniformBuffers(size_t stage);

    void UpdateStorageBuffers(size_t stage);

    void UpdateTextureBuffers(size_t stage);

    void UpdateTransformFeedbackBuffers();

    void UpdateTransformFeedbackBuffer(u32 index);

    void UpdateComputeUniformBuffers();

    void UpdateComputeStorageBuffers();

    void UpdateComputeTextureBuffers();

    /// A tracked write is one the bitmap of written pages records
    void MarkWrittenBuffer(BufferId buffer_id, DAddr device_addr, u32 size, bool tracked = false);

    void MarkWrittenWithoutReadback(BufferId buffer_id, DAddr device_addr, u32 size);

    void MarkGpuWriteHistory(DAddr device_addr, u64 size) noexcept {
        gpu_write_history.Mark(device_addr, size);
        ++gpu_write_epoch;
    }

    void MarkRegionAsGpuModified(DAddr device_addr, u64 size) {
        MarkGpuWriteHistory(device_addr, size);
        if (binding_compute) {
            compute_writes.Mark(device_addr, size);
        }
        memory_tracker.MarkRegionAsGpuModified(device_addr, size);
    }

    /// Write tracking words of a written binding, or disabled ones when it cannot be tracked
    bool SetWriteTrackingSlot(u32 slot, DAddr device_addr, u32 texel_size);

    [[nodiscard]] BufferId FindBuffer(DAddr device_addr, u32 size);

    [[nodiscard]] OverlapResult ResolveOverlaps(DAddr device_addr, u32 wanted_size);

    void JoinOverlap(BufferId new_buffer_id, BufferId overlap_id, bool accumulate_stream_score);

    [[nodiscard]] BufferId CreateBuffer(DAddr device_addr, u32 wanted_size);

    void Register(BufferId buffer_id);

    void Unregister(BufferId buffer_id);

    template <bool insert>
    void ChangeRegister(BufferId buffer_id);

    void TouchBuffer(Buffer& buffer, BufferId buffer_id) noexcept;

    bool SynchronizeBuffer(Buffer& buffer, DAddr device_addr, u32 size);

    /// @param uploads Receives the ranges of the buffer that were uploaded
    bool SynchronizeBuffer(Buffer& buffer, DAddr device_addr, u32 size,
                           boost::container::small_vector<BufferCopy, 4>& uploads);

    void UploadMemory(Buffer& buffer, u64 total_size_bytes, u64 largest_copy,
                      std::span<BufferCopy> copies);

    void ImmediateUploadMemory(Buffer& buffer, u64 largest_copy,
                               std::span<const BufferCopy> copies);

    void SplitAroundGpuWrittenResults(DAddr buffer_addr, const BufferCopy& copy,
                                      std::vector<BufferCopy>& out) const;

    void MappedUploadMemory(Buffer& buffer, u64 total_size_bytes, std::span<BufferCopy> copies);

    /// One staging buffer for `copies` (src offsets relative to it).
    void MappedUploadSlice(Buffer& buffer, u64 total_size_bytes, std::span<BufferCopy> copies);

    void DownloadBufferMemory(Buffer& buffer_id);

    void DownloadBufferMemory(Buffer& buffer_id, DAddr device_addr, u64 size);

    void DeleteBuffer(BufferId buffer_id, bool do_not_mark = false);

    [[nodiscard]] Binding StorageBufferBinding(GPUVAddr ssbo_addr, u32 cbuf_index,
                                               u32 cbuf_offset, bool is_written) const;

    [[nodiscard]] TextureBufferBinding GetTextureBufferBinding(GPUVAddr gpu_addr, u32 size,
                                                               PixelFormat format);

    [[nodiscard]] std::span<const u8> ImmediateBufferWithData(DAddr device_addr, size_t size);

    [[nodiscard]] std::span<u8> ImmediateBuffer(size_t wanted_capacity);

    [[nodiscard]] bool HasFastUniformBufferBound(size_t stage, u32 binding_index) const noexcept;

    void ClearDownload(DAddr base_addr, u64 size);

    void InlineMemoryImplementation(DAddr dest_address, size_t copy_size,
                                    std::span<const u8> inlined_buffer);

    Tegra::MaxwellDeviceMemoryManager& device_memory;

    // Owned by this cache: a new renderer/scheduler must never reuse retired staging offsets.
    UniformStreamReuse<Runtime> uniform_stream_reuse;

    std::array<std::array<std::atomic<u32>, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES>
        prefetch_sizes{};
    std::array<std::array<UniformPrefetch, NUM_GRAPHICS_UNIFORM_BUFFERS>, NUM_STAGES>
        prefetch_slots{};
    bool prefetch_slots_used{};
    const void* prefetch_channel{};

    Common::SlotVector<Buffer> slot_buffers;
    DelayedDestructionRing<Buffer, 8> delayed_destruction_ring;

    const Tegra::Engines::DrawManager::IndirectParams* current_draw_indirect{};

    u32 last_index_count = 0;

    MemoryTracker memory_tracker;
    mutable EmptyStorageBufferWarningCounter empty_storage_warnings;

    /// Part of a guest range that is continuous in device memory
    struct SparseBufferPart {
        DAddr device_addr{};
        u32 size{};
        u32 offset{};
        BufferId buffer_id;
        u64 content_version{};
    };

    /// Host buffer assembled from the parts of a guest range that is not continuous in device
    /// memory. It is not registered, only the buffers of its parts track guest memory.
    struct SparseBuffer {
        const Tegra::MemoryManager* gpu_memory{};
        GPUVAddr gpu_addr{};
        u32 size{};
        /// Size of the host buffer, it stops after the last part
        u32 capacity{};
        BufferId buffer_id;
        /// Mapping generation of the address space the parts were found at
        u64 mapping_generation{};
        u64 frame_tick{};
        /// Draw or dispatch the buffer was last bound by
        u64 bind_tick{};
        std::vector<SparseBufferPart> parts;
    };

    struct SparseBinding {
        BufferId buffer_id;
        u32 offset{};
        u32 size{};
    };

    [[nodiscard]] SparseBuffer& FindSparseBuffer(GPUVAddr gpu_addr, u32 size);

    /// Finds the parts of the buffer holding a guest range and their buffers
    void UpdateSparseBuffer(GPUVAddr gpu_addr, u32 size);

    void ResolveSparseBufferPart(SparseBufferPart& part);

    /// Where a guest range is in the buffer assembled for it
    [[nodiscard]] SparseBinding GetSparseBinding(GPUVAddr gpu_addr, u32 size);

    /// Brings the buffer holding a guest range up to date with its parts
    SparseBinding SynchronizeSparseBuffer(GPUVAddr gpu_addr, u32 size);

    void ResizeSparseBuffer(SparseBuffer& sparse, u32 capacity);

    /// Guest address a binding has in an assembled buffer bound by the same draw or dispatch,
    /// zero when it is not part of one
    [[nodiscard]] GPUVAddr FindSparseAlias(const Binding& binding, bool is_written) const;

    /// Tracks what the GPU is about to write in an assembled buffer
    void MarkSparseWrite(GPUVAddr gpu_addr, u32 size);

    void RemoveUnusedSparseBuffers();

    void MarkBufferContentChanged(Buffer& buffer, DAddr changed_addr = 0,
                                  u64 changed_size = std::numeric_limits<u64>::max()) noexcept {
        const u64 previous_version = buffer.content_version;
        buffer.content_version = ++content_version;
        // A large canonical buffer can contain many independent sparse parts. Updating one
        // part must not cause every other part to be copied again on its next use.
        if (changed_size == std::numeric_limits<u64>::max() || !buffer.has_sparse_references) {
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
    std::vector<std::pair<GPUVAddr, u32>> sparse_writes;
    std::vector<std::pair<DAddr, u64>> gpu_written_results;
    std::vector<BufferCopy> split_upload_copies;
    u64 sparse_bind_tick = 0;
    bool has_bound_sparse = false;
    bool has_written_sparse = false;
    u64 deleted_buffers_epoch = 0;
    u64 gpu_write_epoch = 0;
    u64 content_version = 0;

    void AddGpuModifiedRange(DAddr addr, u64 size) {
        if (size == 0) {
            return;
        }
        gpu_modified_ranges.Add(addr, size);
        gpu_modified_pages.Set(addr, size);
    }

    void ClearGpuModifiedPages(DAddr addr, u64 size) {
        if (size == 0 || addr > std::numeric_limits<DAddr>::max() - size) {
            return;
        }
        constexpr u64 PAGE_SIZE = decltype(gpu_modified_pages)::PAGE_SIZE;
        const DAddr first_page = Common::AlignDown(addr, PAGE_SIZE);
        const DAddr last_end = Common::AlignUp(addr + size, PAGE_SIZE);
        if (gpu_modified_ranges.Empty()) {
            gpu_modified_pages.Clear(first_page, last_end - first_page);
            return;
        }
        DAddr cursor = first_page;
        gpu_modified_ranges.ForEachInRange(
            first_page, last_end - first_page, [&](DAddr start, DAddr end) {
                const DAddr start_page = Common::AlignDown(start, PAGE_SIZE);
                if (start_page > cursor) {
                    gpu_modified_pages.Clear(cursor, start_page - cursor);
                }
                cursor = std::max(cursor, Common::AlignUp(end, PAGE_SIZE));
            });
        if (cursor < last_end) {
            gpu_modified_pages.Clear(cursor, last_end - cursor);
        }
    }

    void SubtractGpuModifiedRange(DAddr addr, u64 size) {
        gpu_modified_ranges.Subtract(addr, size);
        ClearGpuModifiedPages(addr, size);
    }

    Common::RangeSet<DAddr> uncommitted_gpu_modified_ranges;
    GpuModifiedRanges<DAddr, Core::DEVICE_PAGESIZE> gpu_modified_ranges;
    GpuWriteHistory<> gpu_write_history;
    /// Buffers compute dispatches wrote, finer than gpu_write_history
    ComputeWriteHistory compute_writes;
    bool binding_compute{};
    AtomicPageBits<> gpu_modified_pages;
    /// Page releases are queued while PopAsyncBuffers runs under the cache mutex
    bool queue_count_releases = false;

    std::deque<Common::RangeSet<DAddr>> committed_gpu_modified_ranges;

    // Async Buffers
    Common::OverlapRangeSet<DAddr> async_downloads;
    Common::RangeSet<DAddr> downloaded_ranges;
    std::deque<std::optional<Async_Buffer>> async_buffers;
    std::deque<boost::container::small_vector<BufferCopy, 4>> pending_downloads;
    /// Separate flags keep data staging allocations at their original sizes.
    std::deque<std::optional<Async_Buffer>> pending_readback_flags;
    std::deque<std::vector<u64>> pending_readback_flag_offsets;
    /// First page flag of each pending copy limited to the pages compute shaders marked
    std::deque<std::vector<u64>> pending_tracked_flag_offsets;
    std::deque<std::vector<Common::ReadbackCpuCopy>> pending_readback_cpu_copies;
    /// Ranges of each pending download that guest memory did not get newer data for since
    std::deque<Common::RangeSet<DAddr>> pending_download_ranges;
    // Pages kept unreadable by the CPU (or tracked for store ordering) until their
    // asynchronous download is published.
    std::deque<boost::container::small_vector<std::pair<DAddr, u64>, 4>> pending_protected_ranges;
    std::deque<bool> pending_read_cached_protected;
    std::deque<bool> pending_unprotected_downloads;
    size_t unprotected_downloads = 0;
    bool pending_downloads_protected = true;
    mutable std::mutex protected_downloads_mutex;
    Common::OverlapRangeSet<DAddr> protected_downloads;
    VideoCommon::AtomicPageBits<34, 12> protected_download_pages;
    std::atomic<u64> protected_download_epoch{0};
    std::deque<std::pair<u64, u64>> incomplete_downloads;
    u64 incomplete_download_bytes = 0;
    /// GPU writes since their last download that the bitmap of written pages does not record
    Common::RangeSet<DAddr> untracked_gpu_writes;
    u32 compute_write_tracking_slots = 0;
    std::array<u32, MAX_WRITE_TRACK_SLOTS * 2> compute_write_tracking{};
    std::optional<Async_Buffer> current_buffer;

    std::deque<Async_Buffer> async_buffers_death_ring;

    size_t immediate_buffer_capacity = 0;
    Common::ScratchBuffer<u8> immediate_buffer_alloc;
    Common::ScratchBuffer<u8> host_uint8_indices;
    Common::ScratchBuffer<u8> host_quad_indices;

    struct LRUItemParams {
        using ObjectType = BufferId;
        using TickType = u64;
    };
    Common::LeastRecentlyUsedCache<LRUItemParams> lru_cache;
    u64 frame_tick = 0;
    bool guest_ram_imported = false;
    /// Buffers created since the last TickFrame; ResolveOverlaps does not cut these
    std::vector<BufferId> frame_created_buffers;
    u64 total_used_memory = 0;
    u64 minimum_memory = 0;
    u64 critical_memory = 0;
    BufferId inline_buffer_id;

    struct FindMemo {
        u64 page{~u64{0}};
        u64 deletions{};
        DAddr begin{};
        DAddr end{};
        BufferId buffer_id{};
    };
    std::array<FindMemo, 256> find_memos{};
    u64 buffer_deletions = 0;

    std::array<BufferId, ((1ULL << 34) >> CACHING_PAGEBITS)> page_table;
    Common::ScratchBuffer<u8> tmp_buffer;
};
} // namespace VideoCommon
