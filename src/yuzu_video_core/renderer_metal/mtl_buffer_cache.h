// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/buffer_cache/buffer_cache_base.h"
#include "yuzu_video_core/buffer_cache/readback_reference.h"
#include "yuzu_video_core/buffer_cache/memory_tracker_base.h"
#include "yuzu_video_core/buffer_cache/usage_tracker.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/metal_common/metal_memory_allocator.h"
#include "yuzu_video_core/metal_common/metal_wrapper.h"
#include "yuzu_video_core/renderer_metal/mtl_index_pass.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"
#include "yuzu_video_core/surface.h"

namespace Metal {

class Device;
class Scheduler;
class BufferCacheRuntime;
struct ReadbackShadow;
struct ReadbackShadowBudget;

class Buffer : public VideoCommon::BufferBase {
public:
    explicit Buffer(BufferCacheRuntime&, VideoCommon::NullBufferParams null_params);
    /// @p sparse_compatible is ignored, Metal has no sparse buffer binding.
    explicit Buffer(BufferCacheRuntime& runtime, DAddr cpu_addr_, uint64_t size_bytes_,
                    bool sparse_compatible = false);

    /// Hands the allocation to the scheduler instead of freeing it here. Metal 4 command
    /// buffers don't retain what they touch, and the shared cache kills a Buffer as soon
    /// as it invalidates the region, maybe while a submitted command buffer still reads it.
    ~Buffer();

    // Declaring the destructor suppresses the implicit move operations, and the
    // slot vector the cache stores these in needs them. Moving leaves the source
    // holding a null allocation, so its destructor has nothing to defer.
    Buffer(Buffer&&) noexcept = default;
    Buffer& operator=(Buffer&&) noexcept = default;
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    /// A linear MTLTexture over a range of this buffer, for texel buffer bindings.
    /// Cached per (offset, size, format), creating one is not free.
    [[nodiscard]] MTL::Texture* View(uint32_t offset, uint32_t size, VideoCore::Surface::PixelFormat format);

    [[nodiscard]] MTL::Buffer* Handle() const noexcept {
        return buffer.get();
    }

    [[nodiscard]] uint64_t GpuAddress() const noexcept {
        return gpu_address;
    }

    /// Host pointer for StorageModeShared buffers (Apple Silicon unified memory), or nullptr.
    [[nodiscard]] uint8_t* Mapped() const noexcept {
        return mapped;
    }

    /// Whether the submission being recorded reads the range. Reorderable uploads are
    /// committed ahead of that submission, so earlier ones do not count.
    [[nodiscard]] bool IsRegionUsed(uint64_t offset, uint64_t size) const noexcept;

    /// Whether a submission the GPU may still be executing reads this buffer, which a
    /// reordered upload then has to wait for.
    [[nodiscard]] bool IsUsedInFlight() const noexcept;

    void MarkUsage(uint64_t offset, uint64_t size) noexcept;

    /// Stamps last_usage_tick for the current submission without marking a byte range
    /// in UsageTracker (for large shared vertex arenas still bound across submissions).
    void TouchUsageTick() noexcept;

    void MarkGpuCopy() noexcept;

    void ResetUsageTracking() noexcept {
        tracker.Reset();
    }

    [[nodiscard]] uint64_t LastUsageTick() const noexcept {
        return last_usage_tick;
    }

    [[nodiscard]] uint64_t LastGpuCopyTick() const noexcept {
        return last_gpu_copy_tick;
    }

    operator MTL::Buffer*() const noexcept {
        return buffer.get();
    }

    std::shared_ptr<ReadbackShadow> readback_shadow;

private:
    struct BufferView {
        uint32_t offset{};
        uint32_t size{};
        VideoCore::Surface::PixelFormat format{};
        Owned<MTL::Texture> texture;
    };

    const Device* device{};
    Scheduler* scheduler{};
    Owned<MTL::Buffer> buffer;
    uint64_t gpu_address{};
    uint8_t* mapped{};
    std::vector<BufferView> views;
    VideoCommon::UsageTracker tracker;
    uint64_t last_usage_tick{};
    uint64_t previous_usage_tick{};
    uint64_t last_gpu_copy_tick{};
    bool is_null{};
};

/// A resource binding recorded for the next draw or dispatch, consumed by the
/// rasterizer when it writes the argument buffer.
struct BufferBinding {
    MTL::Buffer* buffer{};
    uint64_t gpu_address{};
    uint32_t offset{};
    uint32_t size{};
    /// Whether a shader writes through this binding. Metal can't see through an argument
    /// buffer, so a written buffer needs ResourceUsageWrite or the write is undefined and
    /// nothing orders a later read against it.
    bool is_written{};
};

/// Where the index buffer for the next draw lives. Metal takes it as an argument to the
/// draw call rather than as bound state, so we record it here and consume it at encode
/// time.
struct IndexBufferBinding {
    MTL::Buffer* buffer{};
    uint64_t gpu_address{};
    uint32_t offset{};
    MTL::IndexType type{MTL::IndexTypeUInt16};
    bool valid{};
    /// Indices in the bound buffer after conversion. Only means anything when
    /// `converted` is set.
    uint32_t num_indices{};
    /// The bound buffer is one we generated or converted, not the guest's raw index
    /// buffer. The draw has to use `num_indices` and start from index zero.
    bool converted{};
    /// True only when the guest's first-vertex / base-vertex offset was already baked
    /// into the generated indices (non-indexed quad/fan/polygon/line-loop expansion).
    /// Indexed IndexPass::Convert / Widen passes keep base_vertex = 0 in the compute
    /// kernel and must preserve draw.base_vertex at draw time.
    bool folds_base_vertex{};
    /// True when `offset` already includes `first_index * index_size` (e.g. a realigned
    /// UInt16 slice copied starting at `first_index`) without changing topology or type.
    bool first_index_baked{};
};

/// Whether Metal has no primitive type for @p topology. Metal draws points, lines, line
/// strips, triangles and triangle strips. Fans, quads, quad strips, polygons and line
/// loops have to be expanded into an index buffer first.
[[nodiscard]] bool NeedsIndexConversion(
    Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology);

/// Indices the expansion of @p count vertices produces, or @p count for a topology that
/// needs no expansion.
[[nodiscard]] uint32_t ConvertedIndexCount(
    Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology, uint32_t count);

/// The Metal primitive an expanded @p topology is drawn with.
[[nodiscard]] MTL::PrimitiveType ConvertedPrimitive(
    Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology);

class BufferCacheRuntime {
    friend Buffer;

    using PrimitiveTopology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
    using IndexFormat = Tegra::Engines::Maxwell3D::Regs::IndexFormat;

public:
    // Hooks of NxEmu's buffer cache, including GPU-side differential (64 KiB block delta)
    // and compute-shader tracked (4 KiB page bitmap) readbacks.
    void MarkHostWrite(const Buffer& buffer);
    /// Updating constants a pass already read would end the render pass for an
    /// ordered upload, so a snapshot is streamed instead, as on MoltenVK.
    [[nodiscard]] bool ShouldStreamUniformBuffer(const Buffer& buffer, uint32_t offset,
                                                 uint32_t size) const {
        return buffer.IsRegionUsed(offset, size);
    }
    template <typename OnPin = std::nullptr_t>
    [[nodiscard]] bool InitHostMappedGuestMemory(const uint8_t*, uint64_t, OnPin&& = {}) noexcept {
        return false;
    }
    [[nodiscard]] bool BindHostMappedUniformBuffer(const uint8_t*, uint32_t) noexcept {
        return false;
    }
    [[nodiscard]] bool CanDifferentialReadback(const Buffer& buffer,
                                               const VideoCommon::BufferCopy& copy) const;
    bool DifferentialReadback(Buffer& buffer, const StagingBufferRef& data,
                              const StagingBufferRef& flags,
                              const VideoCommon::BufferCopy& copy, uint64_t flag_offset);
    [[nodiscard]] bool HasReadbackReferences() const noexcept {
        return has_readback_references;
    }
    void InvalidateReadbackReference(Buffer& buffer, uint64_t offset, uint64_t size);
    [[nodiscard]] std::shared_ptr<Common::ReadbackCpuReference> GetReadbackCpuReference(
        const Buffer& buffer) const;
    [[nodiscard]] MTL::Buffer* WriteTrackBitmap();
    [[nodiscard]] bool CanTrackedReadback(const VideoCommon::BufferCopy& copy,
                                          DAddr device_addr) const;
    void PreTrackedReadbackBarrier();
    void PostTrackedReadbackBarrier();
    void TrackedReadback(Buffer& buffer, const StagingBufferRef& data,
                         const StagingBufferRef& flags,
                         const VideoCommon::BufferCopy& copy, uint64_t flag_offset,
                         DAddr device_addr);
    [[nodiscard]] bool NeedsVertexInputStrideTracking() const noexcept {
        return false;
    }
    void NotifyVertexBufferStride(uint32_t, uint32_t,
                                  Tegra::Engines::Maxwell3D::DirtyState::Flags&) noexcept {}

    explicit BufferCacheRuntime(const Device& device_, MemoryAllocator& memory_allocator_,
                                Scheduler& scheduler_, StagingBufferPool& staging_pool_);
    ~BufferCacheRuntime();

    void TickFrame(Common::SlotVector<Buffer>& slot_buffers) noexcept;

    [[nodiscard]] uint64_t CurrentTick() const noexcept;
    [[nodiscard]] uint64_t KnownGpuTick() const noexcept;
    void Wait(uint64_t buffer_tick);

    [[nodiscard]] bool IsFree(uint64_t tick) const;
    void Finish();

    [[nodiscard]] uint64_t GetDeviceLocalMemory() const;
    [[nodiscard]] uint64_t GetDeviceMemoryUsage() const;
    [[nodiscard]] bool CanReportMemoryUsage() const;

    [[nodiscard]] uint32_t GetUniformBufferAlignment() const;
    [[nodiscard]] uint32_t GetStorageBufferAlignment() const;

    [[nodiscard]] StagingBufferRef UploadStagingBuffer(size_t size);
    [[nodiscard]] StagingBufferRef DownloadStagingBuffer(size_t size, bool deferred = false);

    [[nodiscard]] bool CanReorderUpload(const Buffer& buffer,
                                        std::span<const VideoCommon::BufferCopy> copies);

    void FreeDeferredStagingBuffer(StagingBufferRef& ref);

    /// Both barrier hooks are empty on purpose, see the note in the .cpp.
    void PreCopyBarrier();
    void PostCopyBarrier();

    /// Destination first, matching the shared BufferCache's call convention.
    /// Reversing these silently reverses every upload.
    void CopyBuffer(MTL::Buffer* dst_buffer, MTL::Buffer* src_buffer,
                    std::span<const VideoCommon::BufferCopy> copies, bool barrier,
                    bool can_reorder_upload = false);
    void CopyBuffer(Buffer& dst_buffer, MTL::Buffer* src_buffer,
                    std::span<const VideoCommon::BufferCopy> copies, bool barrier,
                    bool can_reorder_upload = false) {
        CopyBuffer(dst_buffer.Handle(), src_buffer, copies, barrier, can_reorder_upload);
        dst_buffer.MarkGpuCopy();
    }
    void CopyBuffer(Buffer& dst_buffer, Buffer& src_buffer,
                    std::span<const VideoCommon::BufferCopy> copies, bool barrier,
                    bool can_reorder_upload = false) {
        CopyBuffer(dst_buffer.Handle(), src_buffer.Handle(), copies, barrier, can_reorder_upload);
        dst_buffer.MarkGpuCopy();
        src_buffer.MarkGpuCopy();
    }
    void CopyBuffer(MTL::Buffer* dst_buffer, Buffer& src_buffer,
                    std::span<const VideoCommon::BufferCopy> copies, bool barrier,
                    bool can_reorder_upload = false) {
        CopyBuffer(dst_buffer, src_buffer.Handle(), copies, barrier, can_reorder_upload);
        src_buffer.MarkGpuCopy();
    }

    void ClearBuffer(MTL::Buffer* dest_buffer, uint32_t offset, size_t size, uint32_t value);
    void ClearBuffer(Buffer& dest_buffer, uint32_t offset, size_t size, uint32_t value) {
        ClearBuffer(dest_buffer.Handle(), offset, size, value);
        dest_buffer.MarkGpuCopy();
    }

    /// Clears a range of a new buffer that no command uses yet, ahead of the open pass. Records
    /// nothing and returns false when that is not possible: the caller then clears it in order.
    [[nodiscard]] bool ClearNewBuffer(Buffer& buffer, uint32_t offset, size_t size);

    /// True when guest data can be copied directly from CPU into @p buffer's
    /// unified-memory StorageModeShared mapping with zero staging or GPU DMA.
    [[nodiscard]] bool CanDirectUpload(const Buffer& buffer) const noexcept;

    /// True when @p buffer can be read directly on CPU after waiting on its last GPU tick,
    /// avoiding a staging allocation, render-pass break, and Shared->Shared GPU DMA copy.
    [[nodiscard]] bool CanDirectDownload(const Buffer& buffer) const noexcept;

    void WaitForTick(uint64_t tick);

    /// The guest's primitive restart state, for the next index buffer binding. Passed
    /// separately because the shared cache's BindIndexBuffer signature is fixed, same
    /// shape as SetDrawIndirect.
    void SetPrimitiveRestart(bool enabled, uint32_t index, PrimitiveTopology topology) noexcept {
        restart_enabled = enabled;
        restart_index = index;
        draw_topology = topology;
    }

    /// Whether the shared cache may widen this draw's small CPU-written 8-bit indices on the
    /// host. A GPU widen ends the open render encoder. Lists that can hit a reachable restart
    /// index and topologies Metal lacks still go through the index pass.
    [[nodiscard]] bool WidensUint8IndicesOnHost() const noexcept;

    /// Binds `indices`, read from the guest's first drawn index on, widened to 16 bits.
    void BindHostUint8IndexBuffer(std::span<const uint8_t> indices, uint32_t skip, bool primitive_restart);

    /// @param first_index First index the draw reads, in indices. The shared cache
    ///        passes `index_buffer.first` here.
    /// @param num_indices `index_buffer.count`.
    void BindIndexBuffer(PrimitiveTopology topology, IndexFormat index_format, uint32_t first_index,
                         uint32_t num_indices, MTL::Buffer* buffer, uint32_t offset, uint32_t size);
    void BindIndexBuffer(PrimitiveTopology topology, IndexFormat index_format, uint32_t first_index,
                         uint32_t num_indices, const Buffer& buffer, uint32_t offset, uint32_t size) {
        // CPU-reading buffer->contents() is safe whenever no GPU *write* (copy/clear/SSBO/XFB)
        // is in flight on this buffer; concurrent GPU *reads* (other draws reading the same
        // static index arena) never race with a CPU read.
        const uint64_t cur_tick = CurrentTick();
        const uint64_t copy_tick = buffer.LastGpuCopyTick();
        const bool gpu_write_idle =
            copy_tick == 0 || (copy_tick + 1 < cur_tick && IsFree(copy_tick + 1));
        const bool cpu_readable = buffer.Mapped() != nullptr && gpu_write_idle;
        BindIndexBufferImpl(topology, index_format, first_index, num_indices, buffer.Handle(),
                            buffer.GpuAddress(), offset, size, cpu_readable);
    }

    void BindQuadIndexBuffer(PrimitiveTopology topology, uint32_t first, uint32_t count);

    /// Expands a non-indexed draw of @p topology into a generated index buffer and binds
    /// it. Returns false when nothing was bound, and then the draw has to be dropped
    /// instead of issued with the guest's own vertices.
    bool BindGeneratedIndexBuffer(PrimitiveTopology topology, uint32_t first, uint32_t count);

    void BindVertexBuffer(uint32_t index, MTL::Buffer* buffer, uint32_t offset, uint32_t size, uint32_t stride);
    void BindVertexBuffers(VideoCommon::HostBindings<Buffer>& bindings);

    void BindTransformFeedbackBuffer(uint32_t index, MTL::Buffer* buffer, uint32_t offset, uint32_t size);
    void BindTransformFeedbackBuffers(VideoCommon::HostBindings<Buffer>& bindings);

    /// Buffers a capture would write into, by stream index.
    [[nodiscard]] std::span<const BufferBinding> GetTransformFeedbackBindings() const noexcept {
        return transform_feedback_bindings;
    }

    [[nodiscard]] std::span<uint8_t> BindMappedUniformBuffer(uint32_t size);

    bool AllocatePrefetch(uint32_t size, uint32_t& offset, uint8_t*& pointer);

    [[nodiscard]] uint64_t PrefetchPosition() const noexcept {
        return prefetch_head;
    }

    void ReleasePrefetch(uint64_t position);

    void BindPrefetchedUniform(uint32_t offset, uint32_t size) {
        BindBuffer(prefetch_buffer.get(), offset, size, false, prefetch_gpu_address);
    }

    void BindUniformBuffer(MTL::Buffer* buffer, uint32_t offset, uint32_t size) {
        BindBuffer(buffer, offset, size);
    }

    void BindUniformBuffer(const Buffer& buffer, uint32_t offset, uint32_t size) {
        BindBuffer(buffer.Handle(), offset, size, false, buffer.GpuAddress());
    }

    void BindStorageBuffer(MTL::Buffer* buffer, uint32_t offset, uint32_t size, bool is_written) {
        BindBuffer(buffer, offset, size, is_written);
    }

    void BindStorageBuffer(Buffer& buffer, uint32_t offset, uint32_t size, bool is_written) {
        if (is_written) {
            buffer.MarkGpuCopy();
        }
        BindBuffer(buffer.Handle(), offset, size, is_written, buffer.GpuAddress());
    }

    void BindTextureBuffer(Buffer& buffer, uint32_t offset, uint32_t size,
                           VideoCore::Surface::PixelFormat format);

    [[nodiscard]] bool ShouldLimitDynamicStorageBuffers() const {
        return false;
    }

    [[nodiscard]] uint32_t GetMaxDynamicStorageBuffers() const {
        return (std::numeric_limits<uint32_t>::max)();
    }

    /// True when guest data can go straight into a destination buffer with no staging
    /// copy. See MemoryAllocator::PrefersDirectUpload.
    [[nodiscard]] bool PrefersDirectUpload() const;

    /// Vertex buffers recorded for the next draw, indexed by binding slot.
    [[nodiscard]] std::span<const BufferBinding> GetVertexBindings() const noexcept {
        return vertex_bindings;
    }

    [[nodiscard]] const IndexBufferBinding& GetIndexBinding() const noexcept {
        return index_binding;
    }

    /// The index rewriting pass. Exposed because geometry shader emulation drives it
    /// directly, for its own reasons rather than anything this cache asks of it.
    [[nodiscard]] IndexPass& GetIndexPass() noexcept {
        return index_pass;
    }

    /// Would widen @p binding so a shader can't read past what is bound. A no-op for now,
    /// see the .cpp for why every attempt was worse than leaving the binding alone. Metal
    /// has no robustBufferAccess, so a guest binding a constant buffer shorter than the
    /// block the shader declares reads undefined bytes.
    void ExtendUniformBinding(BufferBinding& binding, uint32_t shader_size);

private:
public:

    /// Buffer bound where a shader expects an unbound slot to read as zero.
    [[nodiscard]] MTL::Buffer* GetNullBuffer() const noexcept {
        return null_buffer.get();
    }

    [[nodiscard]] uint64_t GetNullBufferAddress() const noexcept {
        return null_buffer_addr;
    }

    [[nodiscard]] uint64_t GetWriteSinkAddress() const noexcept {
        return write_sink_addr;
    }

    [[nodiscard]] MTL::Texture* GetNullTexelView() const noexcept {
        return null_texel_view.get();
    }

    /// Uniform and storage buffers the shared cache pushed since the last
    /// ClearPendingBindings(), in the order the shader declares them, which is the order
    /// the argument buffer expects them written.
    [[nodiscard]] std::span<const BufferBinding> GetPendingBindings() const noexcept {
        return pending_bindings;
    }

    /// Texel buffer views pushed since the last ClearPendingBindings(), in the order the
    /// shader declares them.
    [[nodiscard]] std::span<MTL::Texture* const> GetTexelViews() const noexcept {
        return texel_views;
    }

    void ClearPendingBindings() noexcept {
        pending_bindings.clear();
        texel_views.clear();
    }

    void ResetDrawBindings() noexcept {
        pending_bindings.clear();
        texel_views.clear();
        index_binding = {};
    }

private:
    /// Expands a quad, quad-strip or fan index buffer on the host, the same way
    /// IndexPass::Convert does on the GPU. Only valid when @p buffer's contents are
    /// current; returns an invalid result when the draw should use the GPU pass.
    [[nodiscard]] ConvertedIndices ConvertIndicesOnHost(PrimitiveTopology topology,
                                                        IndexFormat index_format,
                                                        uint32_t num_indices, MTL::Buffer* buffer,
                                                        uint32_t source_offset);
    void BindIndexBufferImpl(PrimitiveTopology topology, IndexFormat index_format, uint32_t first_index,
                             uint32_t num_indices, MTL::Buffer* buffer, uint64_t gpu_address, uint32_t offset,
                             uint32_t size, bool cpu_readable = false);
    void BindBuffer(MTL::Buffer* buffer, uint32_t offset, uint32_t size, bool is_written = false,
                    uint64_t gpu_address = 0);

    std::array<uint16_t, 1024> linear_texture_alignments{};
    void ReserveNullBuffer();

    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;
    StagingBufferPool& staging_pool;

    Owned<MTL::Buffer> null_buffer;
    uint64_t null_buffer_addr{};
    /// 1-element resident TextureBuffer over null_buffer so an unresolvable texel
    /// buffer view never writes gpuResourceID == 0 into a Metal 4 argument buffer.
    Owned<MTL::Texture> null_texel_view;
    /// Bound for a written storage buffer the guest left unbound. Shaders store through
    /// those regardless, and the stores must not reach null_buffer, which has to keep
    /// reading as zero for constant vertex attributes.
    Owned<MTL::Buffer> write_sink;
    uint64_t write_sink_addr{};

    /// One stream-buffer chunk we carve per-draw uniform bindings out of, instead of
    /// asking the staging pool for each of them.
    static constexpr size_t UNIFORM_ARENA_SIZE = 1024 * 1024;

    struct UniformArena {
        MTL::Buffer* buffer{};
        uint64_t gpu_address{};
        std::span<uint8_t> span;
        uint32_t base{};
        uint32_t used{};
        uint64_t tick{};
    };
    UniformArena uniform_arena;

    static constexpr uint64_t PrefetchRingSize = uint64_t{8} << 20;
    Owned<MTL::Buffer> prefetch_buffer;
    uint64_t prefetch_gpu_address{};
    std::span<uint8_t> prefetch_span;
    uint64_t prefetch_alignment{};
    uint64_t prefetch_head{};
    uint64_t prefetch_tail{};
    uint64_t prefetch_released{};
    std::mutex prefetch_mutex;
    struct PrefetchRelease {
        uint64_t position;
        uint64_t tick;
    };
    std::deque<PrefetchRelease> prefetch_releases;

    /// Rewrites index buffers Metal can't draw from. Held by value because it owns a
    /// compute pipeline we only want to build once.
    IndexPass index_pass;

    // Resource bindings destined for the argument buffer.
    std::vector<BufferBinding> pending_bindings;
    std::vector<MTL::Texture*> texel_views;

    /// Vertex streams, by binding slot. Fixed size so a slot index stays stable between
    /// recording and encoding.
    std::array<BufferBinding, 33> vertex_bindings{};
    IndexBufferBinding index_binding{};

    /// Where a transform feedback capture would write. Maxwell has four streams and the
    /// shared cache binds them by index.
    std::array<BufferBinding, 4> transform_feedback_bindings{};

    bool restart_enabled{};
    PrimitiveTopology draw_topology{};
    uint32_t restart_index{0xFFFFFFFFu};

    bool EnsureReadbackPipelines();
    Owned<MTL::ComputePipelineState> readback_delta_pipeline;
    Owned<MTL::ComputePipelineState> tracked_readback_pipeline;
    Owned<MTL::Buffer> write_track_bitmap;
    std::shared_ptr<ReadbackShadowBudget> readback_shadow_budget;
    bool readback_pipelines_attempted{};
    bool differential_readback_enabled{true};
    bool has_readback_references{};
};

struct BufferCacheParams {
    using Runtime = Metal::BufferCacheRuntime;
    using Buffer = Metal::Buffer;
    using Async_Buffer = Metal::StagingBufferRef;
    using MemoryTracker = VideoCommon::MemoryTrackerBase<Tegra::MaxwellDeviceMemoryManager>;
};

using BufferCache = VideoCommon::BufferCache<BufferCacheParams>;

} // namespace Metal
