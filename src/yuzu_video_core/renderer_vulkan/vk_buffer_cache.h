// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <optional>
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/buffer_cache/buffer_cache_base.h"
#include "yuzu_video_core/buffer_cache/readback_shadow.h"
#include "yuzu_video_core/buffer_cache/uniform_prefetch_ring.h"
#include "yuzu_video_core/buffer_cache/memory_tracker_base.h"
#include "yuzu_video_core/buffer_cache/usage_tracker.h"
#include "yuzu_video_core/buffer_cache/view_index.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/renderer_vulkan/vk_compute_pass.h"
#include "yuzu_video_core/renderer_vulkan/vk_master_semaphore.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/renderer_vulkan/vertex_input_mapping.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Common {
struct ReadbackCpuReference;
}

namespace Vulkan {
class Device;
class DescriptorPool;
class Scheduler;

class BufferCacheRuntime;
using ReadbackShadow = VideoCommon::ReadbackShadow<vk::Buffer>;

class Buffer : public VideoCommon::BufferBase {
    friend class BufferCacheRuntime;
public:
    explicit Buffer(BufferCacheRuntime&, VideoCommon::NullBufferParams null_params);
    explicit Buffer(BufferCacheRuntime& runtime, DAddr cpu_addr_, uint64_t size_bytes_);

    [[nodiscard]] VkBufferView View(uint32_t offset, uint32_t size, VideoCore::Surface::PixelFormat format,
                                    const Scheduler& scheduler);

    /// View whose element count is the size the guest bound, the second view of a texel buffer
    /// descriptor when the device needs it (Device::NeedsTexelBufferPad)
    [[nodiscard]] VkBufferView SizeView(uint32_t offset, uint32_t size,
                                        VideoCore::Surface::PixelFormat format,
                                        const Scheduler& scheduler);

    [[nodiscard]] VkBuffer Handle() const noexcept {
        return *buffer;
    }

    [[nodiscard]] bool IsRegionUsed(uint64_t offset, uint64_t size) const noexcept {
        return tracker.IsUsed(offset, size);
    }

    void MarkUsage(uint64_t offset, uint64_t size) noexcept {
        tracker.Track(offset, size);
        TouchUsageTick();
    }

    /// The commands being recorded use regions that are already marked
    void TouchUsageTick() noexcept {
        if (master_semaphore) {
            last_usage_tick = master_semaphore->CurrentTick();
        }
    }

    /// Tick of the last commands that used the buffer
    [[nodiscard]] uint64_t LastUsageTick() const noexcept {
        return last_usage_tick;
    }

    /// The buffer's memory when the host can read it, null otherwise
    [[nodiscard]] const uint8_t* Mapped() const noexcept {
        return buffer.IsHostVisible() && buffer.IsHostCoherent() ? buffer.Mapped().data() : nullptr;
    }

    void ResetUsageTracking() noexcept {
        tracker.Reset();
    }

    operator VkBuffer() const noexcept {
        return *buffer;
    }

    std::shared_ptr<ReadbackShadow> readback_shadow;

private:
    struct BufferView {
        uint32_t offset;
        uint32_t size;
        VideoCore::Surface::PixelFormat format;
        vk::BufferView handle;
        vk::BufferView size_handle;
        /// Last tick whose commands may use the view
        uint64_t last_use;
    };

    /// Below this many views a buffer keeps them all. A game that cycles through a ring of
    /// offsets comes back to its views: dropping them early recreates them every frame.
    static constexpr size_t MIN_VIEW_SWEEP = 1024;

    [[nodiscard]] const BufferView* FindOrCreateView(uint32_t offset, uint32_t size,
                                                     VideoCore::Surface::PixelFormat format,
                                                     const Scheduler& scheduler);

    const Device* device{};
    const MasterSemaphore* master_semaphore{};
    uint64_t last_usage_tick{};
    vk::Buffer buffer;
    /// Views at offsets that move every frame would pile up for the buffer's whole life and
    /// fill the driver's view table: the ones the GPU has finished with are dropped
    std::vector<BufferView> views;
    VideoCommon::ViewIndex view_index;
    size_t last_view_index{0};
    size_t view_sweep_size{MIN_VIEW_SWEEP};
    VideoCommon::UsageTracker tracker;
    bool is_null{};
};

class QuadIndexBuffer;

class BufferCacheRuntime : public VideoCommon::HostRuntimeCore<HostRuntimeTraits> {
    friend Buffer;

    using PrimitiveTopology = VideoCommon::IR::Topology;
    using IndexFormat = VideoCommon::IR::IndexFormat;

public:
    /// Whether the host can read this much of the buffer without a copy, once its last use is over
    [[nodiscard]] bool CanDirectDownload(const Buffer& buffer, uint64_t size) const noexcept;

    /// The tick to wait for before the host reads the buffer, 0 when it is not known
    [[nodiscard]] uint64_t DirectDownloadTick(const Buffer& buffer) const noexcept;

    void WaitForTick(uint64_t tick);

    explicit BufferCacheRuntime(const Device& device_, MemoryAllocator& memory_manager_,
                                Scheduler& scheduler_, StagingBufferPool& staging_pool_,
                                GuestDescriptorQueue& guest_descriptor_queue,
                                ComputePassDescriptorQueue& compute_pass_descriptor_queue,
                                DescriptorPool& descriptor_pool);

    void TickFrame(Common::SlotVector<Buffer>& slot_buffers) noexcept;

    uint64_t GetDeviceLocalMemory() const;

    uint64_t GetDeviceMemoryUsage() const;

    bool CanReportMemoryUsage() const;

    bool ShouldStreamUniformBuffer(const Buffer& buffer, uint32_t offset, uint32_t size) const;

    bool ShouldStreamComputeUniform(const Buffer& buffer, uint32_t offset, uint32_t size) const {
        using VideoCommon::IR::BufferAccess;
        const BufferAccess read{offset, size, BufferAccess::Mode::Read};
        // SynchronizeBuffer uploads complete dirty pages. Another uniform on
        // either page can force an ordered copy even for disjoint bindings.
        constexpr uint64_t page_size = VideoCommon::BYTES_PER_PAGE;
        const BufferAccess pages = read.CoveringPages(page_size, buffer.SizeBytes());
        return size <= page_size && pages.Valid() && buffer.IsRegionUsed(pages.offset, pages.size);
    }

    /// Prepares the guest RAM backing for on-demand device import (VK_EXT_external_memory_host),
    /// so buffers that only the guest CPU writes can be bound in place without importing or
    /// faulting unused guest RAM up front. Returns false when the device can't.
    /// `on_pin` marks a backing range pinned (true) or released (false) while a driver that pins
    /// its pages has it imported, so guest RAM reclaim leaves it alone.
    bool InitHostMappedGuestMemory(const uint8_t* base, uint64_t size,
                                   std::function<void(uint64_t, uint64_t, bool)> on_pin = {});

    /// Binds `size` bytes at `pointer` (inside the guest RAM backing) as a uniform buffer.
    /// Imports the owning 32 MiB chunk on first use; returns false when the range can't be bound
    /// in place (e.g. crosses a chunk boundary or unaligned).
    bool BindHostMappedUniformBuffer(const uint8_t* pointer, uint32_t size) {
        const uint64_t offset = static_cast<uint64_t>(pointer - host_mapped_base);
        if (offset >= host_mapped_size || host_mapped_size - offset < size ||
            (offset & (host_mapped_ubo_alignment - 1)) != 0) {
            return false;
        }
        const size_t chunk_index = static_cast<size_t>(offset >> HostMappedChunkBits);
        const uint64_t local_offset = offset & (HostMappedChunkSize - 1);
        if (local_offset + size > HostMappedChunkSize) [[unlikely]] {
            return false;
        }
        const HostMappedChunk& chunk = host_mapped_chunks[chunk_index];
        VkBuffer buffer = chunk.buffer;
        if (buffer == VK_NULL_HANDLE) [[unlikely]] {
            if (chunk.failed) {
                return false;
            }
            buffer = ImportHostMappedChunk(chunk_index);
            if (buffer == VK_NULL_HANDLE) {
                return false;
            }
        }
        if (local_offset + size > host_mapped_chunks[chunk_index].size) [[unlikely]] {
            return false;
        }
        BindBuffer(buffer, static_cast<uint32_t>(local_offset), size);
        return true;
    }

    ~BufferCacheRuntime();

    uint32_t GetStorageBufferAlignment() const;

    bool CanReorderUpload(const Buffer& buffer, std::span<const VideoCommon::BufferCopy> copies);

    /// Called once a command is recorded. When the scheduler submitted since start_tick, the
    /// buffers it marked before that are used by a later tick than the one they hold.
    void NotifyRecorded(uint64_t start_tick) noexcept;

    void PreCopyBarrier();

    void CopyBuffer(VkBuffer src_buffer, VkBuffer dst_buffer,
                    std::span<const VideoCommon::BufferCopy> copies, bool barrier,
                    bool can_reorder_upload = false);

    void PostCopyBarrier();

    bool CanDifferentialReadback(const Buffer& buffer, const VideoCommon::BufferCopy& copy) const;
    bool DifferentialReadback(Buffer& buffer, const StagingBufferRef& data,
                              const StagingBufferRef& flags, const VideoCommon::BufferCopy& copy,
                              uint64_t flag_offset);
    bool HasReadbackReferences() const noexcept { return readback_shadows.Any(); }

    /// Bitmap of the device pages written by compute shaders that track their stores
    VkBuffer WriteTrackBitmap();
    bool CanTrackedReadback(const VideoCommon::BufferCopy& copy, DAddr device_addr) const;
    /// Downloads the pages of the copy marked in the bitmap, with one flag word per page
    /// Tracked readbacks of a commit run between these barriers, not each one between its own
    void PreTrackedReadbackBarrier();
    void PostTrackedReadbackBarrier();

    void TrackedReadback(Buffer& buffer, const StagingBufferRef& data,
                         const StagingBufferRef& flags, const VideoCommon::BufferCopy& copy,
                         uint64_t flag_offset, DAddr device_addr);

    void ClearBuffer(VkBuffer dest_buffer, uint32_t offset, size_t size, uint32_t value);

    /// Clears a range of a new buffer that no command uses yet, ahead of the open pass. Records
    /// nothing and returns false when that is not possible: the caller then clears it in order.
    [[nodiscard]] bool ClearNewBuffer(Buffer& buffer, uint32_t offset, size_t size);

    // A direct draw can address a subrange with firstIndex. Indirect arguments,
    // converted indices and compute-emulated vertex stages keep the original binding.
    void BeginIndexBinding(bool direct) noexcept {
        rebase_indices = direct;
        first_index_bias = 0;
    }

    [[nodiscard]] uint32_t FirstIndexBias() const noexcept {
        return first_index_bias;
    }

    void BindIndexBuffer(PrimitiveTopology topology, IndexFormat index_format, uint32_t first_index,
                         uint32_t num_indices, VkBuffer buffer, uint32_t offset, uint32_t size);

    /// Index that starts a new strip or fan in the next draws. nullopt: no restart
    void SetRestartIndex(std::optional<uint32_t> index) noexcept {
        restart_index = index;
    }

    /// Quads of the next draws take their flat values from their last vertex, or from their first.
    /// Only for draws that read flat values: it splits quad lists along the other diagonal.
    void SetQuadProvokingVertex(bool last) noexcept {
        // Without the extension the first vertex of a triangle is always the provoking one
        quads_provoke_last = last && device.IsExtProvokingVertexSupported();
    }

    void BindQuadIndexBuffer(PrimitiveTopology topology, uint32_t first, uint32_t count);

    [[nodiscard]] bool WidensUint8IndicesOnHost() const {
        return !device.IsExtIndexTypeUint8Supported();
    }

    /// Binds uint8 indices widened to uint16 on the host. indices holds the binding's bytes from
    /// skip onwards; the widened buffer keeps that prefix so firstIndex stays valid.
    void BindHostUint8IndexBuffer(std::span<const uint8_t> indices, uint32_t skip, bool primitive_restart);

    /// Binds quad or quad-strip indices expanded into triangles on the host, the same
    /// buffer QuadIndexedPass writes: @p indices are the guest's from the draw's first one.
    void BindHostQuadIndexBuffer(std::span<const uint8_t> indices, IndexFormat index_format,
                                 uint32_t num_indices, bool is_strip);

    void BindVertexBuffer(uint32_t index, VkBuffer buffer, uint32_t offset, uint32_t size, uint32_t stride);

    void BindVertexBuffers(VideoCommon::HostBindings<Buffer>& bindings);

    void NotifyVertexBufferStride(uint32_t index, uint32_t stride,
                                  VideoCommon::IR::DirtyState::Flags& dirty) noexcept;

    [[nodiscard]] bool NeedsVertexInputStrideTracking() const noexcept {
        return track_vertex_input_strides;
    }

    bool SetVertexBindingMap(const std::array<uint32_t, 32>& bindings) {
        if (vertex_binding_map == bindings) {
            return false;
        }
        vertex_binding_map = bindings;
        compact_vertex_bindings = bindings != VertexInputMapping{}.bindings;
        return true;
    }

    void BindTransformFeedbackBuffer(uint32_t index, VkBuffer buffer, uint32_t offset, uint32_t size);

    void BindTransformFeedbackBuffers(VideoCommon::HostBindings<Buffer>& bindings);

    /// Transform feedback buffer as bound by the guest, written by shaders on hosts without
    /// transform feedback
    struct EmulatedTransformFeedbackBuffer {
        VkBuffer buffer{};
        uint32_t offset{};
        uint32_t size{};
        /// Bytes from the offset to the end of the host buffer
        uint64_t capacity{};
        /// Bytes the draws captured since transform feedback started on this buffer
        uint32_t written{};
    };

    [[nodiscard]] std::array<EmulatedTransformFeedbackBuffer, 4>& EmulatedTransformFeedbackBuffers() {
        return emulated_xfb_buffers;
    }

    /// Tracks whether the draws capture. Capture starts from the beginning of the buffers again
    /// when it resumes, while the byte counts stay readable after it stops.
    void SetEmulatedTransformFeedbackEnabled(bool enabled) {
        if (enabled && !emulated_xfb_enabled) {
            for (EmulatedTransformFeedbackBuffer& buffer : emulated_xfb_buffers) {
                buffer.written = 0;
            }
        }
        emulated_xfb_enabled = enabled;
    }

    struct StreamUniformRef {
        VkBuffer buffer{};
        uint32_t offset{};
    };

    std::span<uint8_t> BindMappedUniformBuffer(uint32_t size) {
        const StagingBufferRef ref = staging_pool.Request(size, MemoryUsage::Upload);
        last_stream_uniform = {ref.buffer, static_cast<uint32_t>(ref.offset)};
        RebindStreamUniform(last_stream_uniform, size);
        return ref.mapped_span;
    }

    [[nodiscard]] StreamUniformRef LastStreamUniformRef() const noexcept {
        return last_stream_uniform;
    }

    void RebindStreamUniform(const StreamUniformRef& ref, uint32_t size) {
        BindBuffer(ref.buffer, ref.offset, size);
    }

    void BindUniformBuffer(VkBuffer buffer, uint32_t offset, uint32_t size) {
        BindBuffer(buffer, offset, size);
    }

    bool AllocatePrefetch(uint32_t size, uint32_t& offset, uint8_t*& pointer);
    uint64_t PrefetchPosition() const noexcept {
        return prefetch_ring.Position();
    }
    void ReleasePrefetch(uint64_t position);
    void BindPrefetchedUniform(uint32_t offset, uint32_t size) {
        BindBuffer(*prefetch_buffer, offset, size);
    }

    void BindStorageBuffer(const Buffer& buffer, uint32_t offset, uint32_t size,
                           [[maybe_unused]] bool is_written) {
        // Without null descriptors the dummy buffer needs a nonzero range.
        // One byte gives OpArrayLength zero complete U32 elements.
        if (buffer.is_null) [[unlikely]] {
            BindBuffer(buffer, 0, 1);
            return;
        }
        BindBuffer(buffer, offset, size);
    }

    void BindTextureBuffer(Buffer& buffer, uint32_t offset, uint32_t size,
                           VideoCore::Surface::PixelFormat format) {
        guest_descriptor_queue.AddTexelBuffer(buffer.View(offset, size, format, scheduler));
        if (device.NeedsTexelBufferPad()) {
            guest_descriptor_queue.AddTexelBuffer(buffer.SizeView(offset, size, format, scheduler));
        }
    }

private:
    void BindBuffer(VkBuffer buffer, uint32_t offset, uint32_t size) {
        guest_descriptor_queue.AddBuffer(buffer, offset, size);
    }

    void ReserveNullBuffer();
    vk::Buffer CreateNullBuffer();

    const Device& device;
    MemoryAllocator& memory_allocator;
    /// Every buffer counts as used until this tick is free, see NotifyRecorded
    uint64_t usage_tick_floor{};
    GuestDescriptorQueue& guest_descriptor_queue;
    bool rebase_indices{};
    uint32_t first_index_bias{};
    std::optional<uint32_t> restart_index;
    StreamUniformRef last_stream_uniform{};

    VideoCommon::UniformPrefetchRing<uint64_t{32} << 20> prefetch_ring;
    vk::Buffer prefetch_buffer;

    /// By topology, list or strip, then by provoking vertex, first or last
    std::array<std::array<std::shared_ptr<QuadIndexBuffer>, 2>, 2> quad_index_buffers;
    bool quads_provoke_last{};

    vk::Buffer null_buffer;

    /// Guest RAM imported on demand in disjoint 32 MiB chunks so unused guest DRAM is never
    /// faulted into the working set by a monolithic multi-GiB VK_EXT_external_memory_host import.
    static constexpr size_t HostMappedChunkBits = 25;
    static constexpr uint64_t HostMappedChunkSize = uint64_t{1} << HostMappedChunkBits;
    struct HostMappedChunk {
        VkBuffer buffer{};
        VkDeviceMemory memory{};
        uint64_t size{};
        bool failed{};
    };
    VkBuffer ImportHostMappedChunk(size_t chunk_index);

    std::vector<HostMappedChunk> host_mapped_chunks;
    /// Set only when the driver pins imported pages: called around each chunk's lifetime
    std::function<void(uint64_t, uint64_t, bool)> host_mapped_on_pin;
    PFN_vkGetMemoryHostPointerPropertiesEXT pfn_get_host_pointer_properties{};
    PFN_vkGetBufferMemoryRequirements pfn_get_buffer_memory_requirements{};
    const uint8_t* host_mapped_base{};
    uint64_t host_mapped_size{};
    uint64_t host_mapped_ubo_alignment{256};
    uint64_t host_mapped_min_alignment{4096};
    uint32_t host_mapped_type_bits{};
    size_t host_mapped_imported_chunks{};
    uint64_t host_mapped_imported_bytes{};

    std::array<uint32_t, 32> vertex_binding_map = VertexInputMapping{}.bindings;
    bool compact_vertex_bindings{};
    bool track_vertex_input_strides{};
    uint32_t known_vertex_input_strides{};
    std::array<uint32_t, 32> vertex_input_strides{};
    std::array<EmulatedTransformFeedbackBuffer, 4> emulated_xfb_buffers{};
    bool emulated_xfb_enabled{};

    std::unique_ptr<Uint8Pass> uint8_pass;
    QuadIndexedPass quad_index_pass;
    std::unique_ptr<ReadbackDeltaPass> readback_delta_pass;
    std::unique_ptr<TrackedReadbackPass> tracked_readback_pass;
    vk::Buffer write_track_bitmap;
    VideoCommon::ReadbackShadows readback_shadows;
    ComputePassDescriptorQueue& readback_descriptor_queue;
    DescriptorPool& readback_descriptor_pool;
};

struct BufferCacheParams {
    using Runtime = Vulkan::BufferCacheRuntime;
    using Buffer = Vulkan::Buffer;
    using Async_Buffer = Vulkan::StagingBufferRef;
    using MemoryTracker = VideoCommon::MemoryTrackerBase<Tegra::MaxwellDeviceMemoryManager>;
};

using BufferCache = VideoCommon::BufferCache<BufferCacheParams>;
} // namespace Vulkan
