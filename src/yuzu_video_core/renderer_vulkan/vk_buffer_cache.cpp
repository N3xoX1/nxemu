// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

#include "module_common/assert_format.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/renderer_vulkan/vk_buffer_cache.h"
#include "yuzu_video_core/ir/buffer_transfer_batch.h"
#include "common/alignment.h"
#include "yuzu_video_core/buffer_cache/readback_reference.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"

#include "yuzu_video_core/renderer_vulkan/maxwell_to_vk.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"
#include "video_settings.h"

namespace Vulkan {
struct ReadbackShadowBudget {
    std::atomic<uint64_t> used{};
    uint64_t capacity{};
};
struct ReadbackShadow {
    std::shared_ptr<ReadbackShadowBudget> budget;
    uint64_t bytes;
    vk::Buffer buffer;
    Common::ReadbackReference reference;
    std::shared_ptr<Common::ReadbackCpuReference> cpu_reference;
    ReadbackShadow(std::shared_ptr<ReadbackShadowBudget> budget_, uint64_t bytes_, vk::Buffer buffer_)
        : budget{std::move(budget_)}, bytes{bytes_}, buffer{std::move(buffer_)},
          cpu_reference{std::make_shared<Common::ReadbackCpuReference>(bytes_)} {}
    ~ReadbackShadow() { budget->used.fetch_sub(bytes, std::memory_order_relaxed); }
};
namespace {
VkBufferCopy MakeBufferCopy(const VideoCommon::BufferCopy& copy) {
    return VkBufferCopy{
        .srcOffset = copy.src_offset,
        .dstOffset = copy.dst_offset,
        .size = copy.size,
    };
}

VkIndexType IndexTypeFromNumElements(const Device& device, uint32_t num_elements) {
    if (num_elements <= 0xff && device.IsExtIndexTypeUint8Supported()) {
        return VK_INDEX_TYPE_UINT8_EXT;
    }
    if (num_elements <= 0xffff) {
        return VK_INDEX_TYPE_UINT16;
    }
    return VK_INDEX_TYPE_UINT32;
}

size_t BytesPerIndex(VkIndexType index_type) {
    switch (index_type) {
    case VK_INDEX_TYPE_UINT8_EXT:
        return 1;
    case VK_INDEX_TYPE_UINT16:
        return 2;
    case VK_INDEX_TYPE_UINT32:
        return 4;
    default:
        ASSERT_MSG(false, "Invalid index type={}", index_type);
        return 1;
    }
}

vk::Buffer CreateBuffer(const Device& device, const MemoryAllocator& memory_allocator,
                        StagingBufferPool& staging_pool, uint64_t size) {
    VkBufferUsageFlags flags =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if (device.IsExtTransformFeedbackSupported()) {
        flags |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsExtConditionalRendering()) {
        flags |= VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT;
    }
    const VkBufferCreateInfo buffer_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = size,
        .usage = flags,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (vk::Buffer buffer = memory_allocator.TryCreateBuffer(buffer_ci, MemoryUsage::DeviceLocal)) {
        return buffer;
    }
    // The staging pool holds most of the memory that can be freed now (Lichii #262: 926 MiB of
    // a 3.2 GB heap when a 128 KiB guest buffer had no room after a scene change).
    static uint32_t logged{};
    if (logged++ < 32) {
        LOG_WARNING(Render_Vulkan,
                    "No memory for a {} byte buffer; freeing staging buffers and retrying", size);
    }
    staging_pool.ReleaseMemory();
    return memory_allocator.CreateBuffer(buffer_ci, MemoryUsage::DeviceLocal);
}
} // Anonymous namespace

Buffer::Buffer(BufferCacheRuntime& runtime, VideoCommon::NullBufferParams null_params)
    : VideoCommon::BufferBase(null_params), tracker{4096} {
    if (runtime.device.HasNullDescriptor()) {
        return;
    }
    device = &runtime.device;
    buffer = runtime.CreateNullBuffer();
    is_null = true;
}

Buffer::Buffer(BufferCacheRuntime& runtime, DAddr cpu_addr_, uint64_t size_bytes_)
    : VideoCommon::BufferBase(cpu_addr_, size_bytes_), device{&runtime.device},
      master_semaphore{&runtime.scheduler.GetMasterSemaphore()},
      buffer{CreateBuffer(*device, runtime.memory_allocator, runtime.staging_pool, SizeBytes())}, tracker{SizeBytes()} {
    if (runtime.device.HasDebuggingToolAttached()) {
        buffer.SetObjectNameEXT(fmt::format("Buffer 0x{:x}", CpuAddr()).c_str());
    }
}

VkBufferView Buffer::View(uint32_t offset, uint32_t size, VideoCore::Surface::PixelFormat format,
                          const Scheduler& scheduler) {
    const BufferView* view{FindOrCreateView(offset, size, format, scheduler)};
    return view ? *view->handle : VK_NULL_HANDLE;
}

VkBufferView Buffer::SizeView(uint32_t offset, uint32_t size, VideoCore::Surface::PixelFormat format,
                              const Scheduler& scheduler) {
    const BufferView* view{FindOrCreateView(offset, size, format, scheduler)};
    if (!view) {
        return VK_NULL_HANDLE;
    }
    return view->size_handle ? *view->size_handle : *view->handle;
}

const Buffer::BufferView* Buffer::FindOrCreateView(uint32_t offset, uint32_t size,
                                                   VideoCore::Surface::PixelFormat format,
                                                   const Scheduler& scheduler) {
    if (!device) {
        // Null buffer supported, return a null descriptor
        return nullptr;
    } else if (is_null) {
        // Null buffer not supported, adjust offset and size
        offset = 0;
        size = 0;
    }
    // The view is bound now and its descriptor is recorded in this tick
    const uint64_t tick{scheduler.CurrentTick()};
    if (last_view_index < views.size()) {
        BufferView& cached = views[last_view_index];
        if (cached.offset == offset && cached.size == size && cached.format == format) {
            cached.last_use = tick;
            return &cached;
        }
    }
    const auto hash_of = [this](size_t position) {
        const BufferView& view = views[position];
        return VideoCommon::ViewIndex::Hash(view.offset, view.size, static_cast<uint32_t>(view.format));
    };
    const uint64_t hash = VideoCommon::ViewIndex::Hash(offset, size, static_cast<uint32_t>(format));
    const uint32_t found = view_index.Find(hash, [&](uint32_t position) {
        const BufferView& view = views[position];
        return view.offset == offset && view.size == size && view.format == format;
    });
    if (found != VideoCommon::ViewIndex::NOT_FOUND) {
        views[found].last_use = tick;
        last_view_index = found;
        return &views[found];
    }
    if (views.size() >= view_sweep_size) {
        // A flush may come between the bind and the recorded descriptor update: keep a view
        // until the tick after its last use is done as well
        static constexpr uint64_t SAFETY_TICKS = 2;
        std::erase_if(views, [&](const BufferView& view) {
            return scheduler.IsFree(view.last_use + SAFETY_TICKS);
        });
        last_view_index = 0;
        view_index.Rebuild(views.size(), hash_of);
        // Views still in use stay: grow the limit so a busy buffer is not swept every bind
        view_sweep_size = (std::max)(MIN_VIEW_SWEEP, views.size() * 2);
    }
    MoltenVK::TexelBufferRange range{offset, size, size, true};
    if (device->NeedsTexelBufferPad() && !is_null) {
        range = MoltenVK::AlignedTexelBufferRange(
            static_cast<uint32_t>(device->GetTexelBufferOffsetAlignment()), offset, size,
            VideoCore::Surface::BytesPerBlock(format));
        if (!range.aligned) {
            LOG_WARNING(Render_Vulkan,
                        "Texel buffer view at {} is not aligned to the texel size of format {}",
                        offset, static_cast<uint32_t>(format));
        }
    }
    const auto create_view{[&](uint32_t view_size) {
        return device->GetLogical().CreateBufferView({
            .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .buffer = *buffer,
            .format = MaxwellToVK::SurfaceFormat(*device, FormatType::Buffer, false, format).format,
            .offset = range.offset,
            .range = view_size,
        });
    }};
    view_index.Reserve(views.size(), hash_of);
    views.push_back({
        .offset = offset,
        .size = size,
        .format = format,
        .handle = create_view(range.size),
        // Both views are the same unless the range was moved back to an aligned offset
        .size_handle = range.size_view_size != range.size ? create_view(range.size_view_size)
                                                          : vk::BufferView{},
        .last_use = tick,
    });
    last_view_index = views.size() - 1;
    view_index.Insert(hash, static_cast<uint32_t>(last_view_index));
    return &views.back();
}

class QuadIndexBuffer {
public:
    QuadIndexBuffer(const Device& device_, MemoryAllocator& memory_allocator_,
                    Scheduler& scheduler_, StagingBufferPool& staging_pool_)
        : device{device_}, memory_allocator{memory_allocator_}, scheduler{scheduler_},
          staging_pool{staging_pool_} {}

    virtual ~QuadIndexBuffer() = default;

    void UpdateBuffer(uint32_t num_indices_) {
        while (!retired_buffers.empty() && scheduler.IsFree(retired_buffers.front().first)) {
            retired_buffers.erase(retired_buffers.begin());
        }
        if (num_indices_ <= num_indices) {
            return;
        }

        // Commands recorded so far may still use the old buffer: keep it until the GPU passes
        // this tick instead of stalling the thread on scheduler.Finish().
        if (buffer) {
            retired_buffers.emplace_back(scheduler.CurrentTick(), std::move(buffer));
        }

        // Grow by at least 1.5x so gradually increasing draw counts do not reallocate every draw.
        num_indices = (std::max)(num_indices_, num_indices + num_indices / 2);
        index_type = IndexTypeFromNumElements(device, num_indices);

        const uint32_t num_quads = GetQuadsNum(num_indices);
        const uint32_t num_triangle_indices = num_quads * 6;
        const uint32_t num_first_offset_copies = 4;
        const size_t bytes_per_index = BytesPerIndex(index_type);
        const size_t size_bytes = num_triangle_indices * bytes_per_index * num_first_offset_copies;
        const VkBufferCreateInfo buffer_ci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = size_bytes,
            .usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        };
        buffer = memory_allocator.CreateBuffer(buffer_ci, MemoryUsage::DeviceLocal);
        if (device.HasDebuggingToolAttached()) {
            buffer.SetObjectNameEXT("Quad LUT");
        }

        const bool host_visible = buffer.IsHostVisible();
        const StagingBufferRef staging = [&] {
            if (host_visible) {
                return StagingBufferRef{};
            }
            return staging_pool.Request(size_bytes, MemoryUsage::Upload);
        }();

        uint8_t* staging_data = host_visible ? buffer.Mapped().data() : staging.mapped_span.data();
        const size_t quad_size = bytes_per_index * 6;

        for (uint32_t first = 0; first < num_first_offset_copies; ++first) {
            for (uint32_t quad = 0; quad < num_quads; ++quad) {
                MakeAndUpdateIndices(staging_data, quad_size, quad, first);
                staging_data += quad_size;
            }
        }

        if (!host_visible) {
            scheduler.RequestOutsideRenderPassOperationContext();
            scheduler.Record([src_buffer = staging.buffer, src_offset = staging.offset,
                              dst_buffer = *buffer, size_bytes](vk::CommandBuffer cmdbuf) {
                const VkBufferCopy copy{
                    .srcOffset = src_offset,
                    .dstOffset = 0,
                    .size = size_bytes,
                };
                const VkBufferMemoryBarrier write_barrier{
                    .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_INDEX_READ_BIT,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .buffer = dst_buffer,
                    .offset = 0,
                    .size = size_bytes,
                };
                cmdbuf.CopyBuffer(src_buffer, dst_buffer, copy);
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, write_barrier);
            });
        } else {
            buffer.Flush();
        }
    }

    void BindBuffer(uint32_t first) {
        const VkIndexType index_type_ = index_type;
        const size_t sub_first_offset = static_cast<size_t>(first % 4) * GetQuadsNum(num_indices);
        const size_t offset =
            (sub_first_offset + GetQuadsNum(first)) * 6ULL * BytesPerIndex(index_type);
        scheduler.InvalidateIndexBinding();
        scheduler.Record([buffer_ = *buffer, index_type_, offset](vk::CommandBuffer cmdbuf) {
            cmdbuf.BindIndexBuffer(buffer_, offset, index_type_);
        });
    }

protected:
    virtual uint32_t GetQuadsNum(uint32_t num_indices) const = 0;

    virtual void MakeAndUpdateIndices(uint8_t* staging_data, size_t quad_size, uint32_t quad, uint32_t first) = 0;

    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;
    StagingBufferPool& staging_pool;

    vk::Buffer buffer{};
    std::vector<std::pair<uint64_t, vk::Buffer>> retired_buffers; ///< GPU tick that frees each one
    MemoryCommit memory_commit{};
    VkIndexType index_type{};
    uint32_t num_indices = 0;
};

class QuadArrayIndexBuffer : public QuadIndexBuffer {
public:
    QuadArrayIndexBuffer(const Device& device_, MemoryAllocator& memory_allocator_,
                         Scheduler& scheduler_, StagingBufferPool& staging_pool_)
        : QuadIndexBuffer(device_, memory_allocator_, scheduler_, staging_pool_) {}

    ~QuadArrayIndexBuffer() = default;

private:
    uint32_t GetQuadsNum(uint32_t num_indices_) const override {
        return num_indices_ / 4;
    }

    template <typename T>
    static std::array<T, 6> MakeIndices(uint32_t quad, uint32_t first) {
        std::array<T, 6> indices{0, 1, 2, 0, 2, 3};
        for (T& index : indices) {
            index = static_cast<T>(first + index + quad * 4);
        }
        return indices;
    }

    void MakeAndUpdateIndices(uint8_t* staging_data, size_t quad_size, uint32_t quad, uint32_t first) override {
        switch (index_type) {
        case VK_INDEX_TYPE_UINT8_EXT:
            std::memcpy(staging_data, MakeIndices<uint8_t>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT16:
            std::memcpy(staging_data, MakeIndices<uint16_t>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT32:
            std::memcpy(staging_data, MakeIndices<uint32_t>(quad, first).data(), quad_size);
            break;
        default:
            ASSERT(false);
            break;
        }
    }
};

class QuadStripIndexBuffer : public QuadIndexBuffer {
public:
    QuadStripIndexBuffer(const Device& device_, MemoryAllocator& memory_allocator_,
                         Scheduler& scheduler_, StagingBufferPool& staging_pool_)
        : QuadIndexBuffer(device_, memory_allocator_, scheduler_, staging_pool_) {}

    ~QuadStripIndexBuffer() = default;

private:
    uint32_t GetQuadsNum(uint32_t num_indices_) const override {
        return num_indices_ >= 4 ? (num_indices_ - 2) / 2 : 0;
    }

    template <typename T>
    static std::array<T, 6> MakeIndices(uint32_t quad, uint32_t first) {
        std::array<T, 6> indices{0, 3, 1, 0, 2, 3};
        for (T& index : indices) {
            index = static_cast<T>(first + index + quad * 2);
        }
        return indices;
    }

    void MakeAndUpdateIndices(uint8_t* staging_data, size_t quad_size, uint32_t quad, uint32_t first) override {
        switch (index_type) {
        case VK_INDEX_TYPE_UINT8_EXT:
            std::memcpy(staging_data, MakeIndices<uint8_t>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT16:
            std::memcpy(staging_data, MakeIndices<uint16_t>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT32:
            std::memcpy(staging_data, MakeIndices<uint32_t>(quad, first).data(), quad_size);
            break;
        default:
            ASSERT(false);
            break;
        }
    }
};

void BufferCacheRuntime::NotifyVertexBufferStride(
    uint32_t index, uint32_t stride, Tegra::Engines::Maxwell3D::DirtyState::Flags& dirty) noexcept {
    if (!track_vertex_input_strides) {
        return;
    }
    const uint32_t bit = 1U << index;
    if ((known_vertex_input_strides & bit) != 0 && vertex_input_strides[index] == stride) {
        return;
    }
    known_vertex_input_strides |= bit;
    vertex_input_strides[index] = stride;
    // Configure updates buffers before UpdateDynamicStates. Reuse the engine flag
    // so clean draws pay no extra poll, and channel invalidation stays authoritative.
    dirty[Dirty::VertexInput] = true;
}

BufferCacheRuntime::BufferCacheRuntime(const Device& device_, MemoryAllocator& memory_allocator_,
                                       Scheduler& scheduler_, StagingBufferPool& staging_pool_,
                                       GuestDescriptorQueue& guest_descriptor_queue_,
                                       ComputePassDescriptorQueue& compute_pass_descriptor_queue,
                                       DescriptorPool& descriptor_pool)
    : device{device_}, memory_allocator{memory_allocator_}, scheduler{scheduler_},
      staging_pool{staging_pool_}, guest_descriptor_queue{guest_descriptor_queue_},
      quad_index_pass(device, scheduler, descriptor_pool, staging_pool,
                      compute_pass_descriptor_queue),
      readback_descriptor_queue{compute_pass_descriptor_queue},
      readback_descriptor_pool{descriptor_pool} {
    // vkCmdBindVertexBuffers2EXT already updates strides with extended dynamic state.
    // Without it, vkCmdSetVertexInputEXT must update strides when they actually change.
    track_vertex_input_strides =
        SupportsDirectVertexInput(device) && !device.IsExtExtendedDynamicStateSupported();
    readback_shadow_budget = std::make_shared<ReadbackShadowBudget>();
    readback_shadow_budget->capacity = std::min<uint64_t>(512ULL << 20, GetDeviceLocalMemory() / 16);
    if (device.GetDriverID() != VK_DRIVER_ID_QUALCOMM_PROPRIETARY) {
        // TODO: FixMe: Uint8Pass compute shader does not build on some Qualcomm drivers.
        uint8_pass = std::make_unique<Uint8Pass>(device, scheduler, descriptor_pool, staging_pool,
                                                 compute_pass_descriptor_queue);
    }
    prefetch_buffer = memory_allocator.CreateBuffer(
        VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = PrefetchRingSize,
            .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        },
        MemoryUsage::Stream);
    // The decode thread writes copies without flushing them for the GPU
    if (prefetch_buffer.IsHostCoherent()) {
        prefetch_span = prefetch_buffer.Mapped();
    }
    prefetch_alignment = std::max<uint64_t>(64, device.GetUniformBufferAlignment());
    quad_array_index_buffer = std::make_shared<QuadArrayIndexBuffer>(device_, memory_allocator_,
                                                                     scheduler_, staging_pool_);
    quad_strip_index_buffer = std::make_shared<QuadStripIndexBuffer>(device_, memory_allocator_,
                                                                     scheduler_, staging_pool_);
}

StagingBufferRef BufferCacheRuntime::UploadStagingBuffer(size_t size) {
    return staging_pool.Request(size, MemoryUsage::Upload);
}

StagingBufferRef BufferCacheRuntime::DownloadStagingBuffer(size_t size, bool deferred) {
    return staging_pool.Request(size, MemoryUsage::Download, deferred);
}

bool BufferCacheRuntime::CanDifferentialReadback(const Buffer& buffer,
                                                const VideoCommon::BufferCopy& copy) const {
    if (!differential_readback_enabled) return false;

    if (copy.size < (1ULL << 20) ||
        copy.size > Common::ReadbackReference::MaxCopySize ||
        ((copy.src_offset | copy.dst_offset | copy.size) & 3) != 0 ||
        copy.size + device.GetStorageBufferAlignment() > device.GetMaxStorageBufferRange()) {
        return false;
    }
    if (buffer.SizeBytes() > (128ULL << 20)) {
        return false;
    }
    if (buffer.readback_shadow) return true;
    const uint64_t used = readback_shadow_budget->used.load(std::memory_order_relaxed);
    const bool fits = used <= readback_shadow_budget->capacity &&
                      buffer.SizeBytes() <= readback_shadow_budget->capacity - used;
    return fits;
}

void BufferCacheRuntime::InvalidateReadbackReference(Buffer& buffer, uint64_t offset, uint64_t size) {
    if (buffer.readback_shadow) buffer.readback_shadow->reference.Invalidate(offset, size);
}

std::shared_ptr<Common::ReadbackCpuReference>
BufferCacheRuntime::GetReadbackCpuReference(const Buffer& buffer) const {
    return buffer.readback_shadow->cpu_reference;
}

bool BufferCacheRuntime::DifferentialReadback(Buffer& buffer, const StagingBufferRef& data,
                                             const StagingBufferRef& flags,
                                             const VideoCommon::BufferCopy& copy,
                                             uint64_t flag_offset) {
    if (!CanDifferentialReadback(buffer, copy)) return false;
    try {
        if (!readback_delta_pass) {
            readback_delta_pass = std::make_unique<ReadbackDeltaPass>(
                device, scheduler, readback_descriptor_pool, readback_descriptor_queue);
        }
        if (!buffer.readback_shadow) {
            const uint64_t bytes = buffer.SizeBytes();
            uint64_t used = readback_shadow_budget->used.load(std::memory_order_relaxed);
            do {
                if (used > readback_shadow_budget->capacity ||
                    bytes > readback_shadow_budget->capacity - used) return false;
            } while (!readback_shadow_budget->used.compare_exchange_weak(
                used, used + bytes, std::memory_order_relaxed));
            try {
                buffer.readback_shadow = std::make_shared<ReadbackShadow>(
                    readback_shadow_budget, bytes, CreateBuffer(device, memory_allocator, staging_pool, bytes));
            } catch (...) {
                readback_shadow_budget->used.fetch_sub(bytes, std::memory_order_relaxed);
                throw;
            }
            has_readback_references = true;
        }
        Common::ReadbackReference& reference = buffer.readback_shadow->reference;
        const Common::ReadbackReference::Mask valid = reference.ValidMask(copy.src_offset, copy.size);
        readback_delta_pass->Copy(buffer.Handle(), *buffer.readback_shadow->buffer,
                                 data.buffer, flags.buffer, copy.src_offset, copy.dst_offset,
                                 copy.size, flags.offset + flag_offset,
                                 flags.offset + flags.mapped_span.size(), valid);
        reference.Scheduled(copy.src_offset, copy.size);
        return true;
    } catch (const vk::Exception& exception) {
        LOG_WARNING(Render_Vulkan, "Differential GPU readback disabled: {}", exception.what());
        differential_readback_enabled = false;
        return false;
    } catch (const std::bad_alloc&) {
        LOG_WARNING(Render_Vulkan, "Differential GPU readback disabled: host reference allocation failed");
        differential_readback_enabled = false;
        return false;
    }
}

void BufferCacheRuntime::FreeDeferredStagingBuffer(StagingBufferRef& ref) {
    // The cache only frees readbacks it waited for and copied to guest memory.
    staging_pool.FreeCompleted(ref);
}

BufferCacheRuntime::~BufferCacheRuntime() {
    const vk::DeviceDispatch& dld = device.GetDispatchLoader();
    const VkDevice handle = *device.GetLogical();
    if (host_mapped_imported_chunks > 0) {
        LOG_INFO(Render_Vulkan, "Releasing {} on-demand guest RAM chunks ({} MiB imported)",
                 host_mapped_imported_chunks, host_mapped_imported_bytes >> 20);
    }
    for (size_t index = 0; index < host_mapped_chunks.size(); ++index) {
        const HostMappedChunk& chunk = host_mapped_chunks[index];
        if (chunk.buffer != VK_NULL_HANDLE) {
            dld.vkDestroyBuffer(handle, chunk.buffer, nullptr);
        }
        if (chunk.memory != VK_NULL_HANDLE) {
            dld.vkFreeMemory(handle, chunk.memory, nullptr);
            if (host_mapped_on_pin) {
                host_mapped_on_pin(static_cast<uint64_t>(index) << HostMappedChunkBits, chunk.size,
                                   false);
            }
        }
    }
}
bool BufferCacheRuntime::AllocatePrefetch(uint32_t size, uint32_t& offset, uint8_t*& pointer) {
    if (prefetch_span.empty() || size == 0 || size > PrefetchRingSize / 8) {
        return false;
    }
    uint64_t start = Common::AlignUp(prefetch_head, prefetch_alignment);
    if (start % PrefetchRingSize + size > PrefetchRingSize) {
        start = Common::AlignUp(start, PrefetchRingSize);
    }
    if (start + size - prefetch_tail > PrefetchRingSize) {
        MasterSemaphore& master = scheduler.GetMasterSemaphore();
        master.Refresh();
        std::scoped_lock lock{prefetch_mutex};
        while (!prefetch_releases.empty() && master.IsFree(prefetch_releases.front().tick)) {
            prefetch_tail = std::max(prefetch_tail, prefetch_releases.front().position);
            prefetch_releases.pop_front();
        }
        if (start + size - prefetch_tail > PrefetchRingSize) {
            return false;
        }
    }
    prefetch_head = start + size;
    offset = static_cast<uint32_t>(start % PrefetchRingSize);
    pointer = prefetch_span.data() + offset;
    return true;
}

void BufferCacheRuntime::ReleasePrefetch(uint64_t position) {
    if (position <= prefetch_released) {
        return;
    }
    prefetch_released = position;
    const uint64_t tick = scheduler.CurrentTick();
    std::scoped_lock lock{prefetch_mutex};
    if (!prefetch_releases.empty() && prefetch_releases.back().tick == tick) {
        prefetch_releases.back().position = position;
        return;
    }
    prefetch_releases.push_back({position, tick});
}

namespace {
[[nodiscard]] bool HostImportNeedsPinnedBacking(VkDriverId driver_id) noexcept {
#ifdef __linux__
    // Drivers with kernel MMU notifiers (HMM/userptr) or CPU software rasterizers stay coherent
    // across memfd hole punching (MADV_REMOVE / fallocate). Other Linux/Android drivers (such as
    // NVIDIA proprietary) pin physical pages via get_user_pages and would keep reading stale pages
    // if a hole were punched in an imported chunk.
    switch (driver_id) {
    case VK_DRIVER_ID_MESA_RADV:
    case VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA:
    case VK_DRIVER_ID_MESA_NVK:
    case VK_DRIVER_ID_MESA_LLVMPIPE:
    case VK_DRIVER_ID_GOOGLE_SWIFTSHADER:
        return false;
    default:
        return true;
    }
#else
    (void)driver_id;
    return false;
#endif
}
} // namespace

bool BufferCacheRuntime::InitHostMappedGuestMemory(
    const uint8_t* base, uint64_t size, std::function<void(uint64_t, uint64_t, bool)> on_pin) {
    // MoltenVK can accept the import and then fail Metal command buffers with out-of-memory errors
    if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK ||
        !device.IsExtExternalMemoryHostSupported() || base == nullptr || size == 0) {
        return false;
    }
    const vk::DeviceDispatch& dld = device.GetDispatchLoader();
    const VkDevice handle = *device.GetLogical();
    const PFN_vkGetMemoryHostPointerPropertiesEXT get_properties = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(
        dld.vkGetDeviceProcAddr(handle, "vkGetMemoryHostPointerPropertiesEXT"));
    const PFN_vkGetBufferMemoryRequirements get_requirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(
        dld.vkGetDeviceProcAddr(handle, "vkGetBufferMemoryRequirements"));
    if (!get_properties || !get_requirements) {
        return false;
    }

    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_props{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
        .pNext = nullptr,
        .minImportedHostPointerAlignment = 4096,
    };
    VkPhysicalDeviceProperties2 props2{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &host_props,
        .properties = {},
    };
    device.GetPhysical().GetProperties2(props2);
    const uint64_t min_align =
        std::max<uint64_t>(4096, static_cast<uint64_t>(host_props.minImportedHostPointerAlignment));
    if (!std::has_single_bit(min_align) || min_align > HostMappedChunkSize ||
        (reinterpret_cast<uintptr_t>(base) & (min_align - 1)) != 0) {
        LOG_WARNING(Render_Vulkan,
                    "Guest RAM base alignment incompatible with external memory host alignment {}",
                    min_align);
        return false;
    }

    // The CPU keeps using guest RAM, and writes it without flushing for the GPU.
    constexpr VkMemoryPropertyFlags host_flags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkPhysicalDeviceMemoryProperties memory_properties =
        device.GetPhysical().GetMemoryProperties().memoryProperties;
    uint32_t host_type_bits = 0;
    for (uint32_t type = 0; type < memory_properties.memoryTypeCount; ++type) {
        if ((memory_properties.memoryTypes[type].propertyFlags & host_flags) == host_flags) {
            host_type_bits |= 1U << type;
        }
    }

    // Probe the base pointer without allocating or faulting the full guest backing.
    VkMemoryHostPointerPropertiesEXT pointer_properties{
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
        .pNext = nullptr,
        .memoryTypeBits = 0,
    };
    if (get_properties(handle, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                       const_cast<uint8_t*>(base), &pointer_properties) != VK_SUCCESS ||
        (pointer_properties.memoryTypeBits & host_type_bits) == 0) {
        LOG_WARNING(Render_Vulkan, "Guest RAM can't be imported as host-coherent device memory");
        return false;
    }

    const size_t num_chunks =
        static_cast<size_t>((size + HostMappedChunkSize - 1) >> HostMappedChunkBits);
    host_mapped_chunks.assign(num_chunks, {});
    pfn_get_host_pointer_properties = get_properties;
    pfn_get_buffer_memory_requirements = get_requirements;
    host_mapped_base = base;
    host_mapped_size = size;
    host_mapped_min_alignment = min_align;
    host_mapped_type_bits = host_type_bits;
    if (HostImportNeedsPinnedBacking(device.GetDriverID())) {
        host_mapped_on_pin = std::move(on_pin);
    }
    host_mapped_ubo_alignment =
        std::max<uint64_t>(16, static_cast<uint64_t>(device.GetUniformBufferAlignment()));
    LOG_INFO(Render_Vulkan,
             "Guest RAM ready for on-demand device import: {} MiB ({} x {} MiB chunks)",
             size >> 20, num_chunks, HostMappedChunkSize >> 20);
    return true;
}

VkBuffer BufferCacheRuntime::ImportHostMappedChunk(size_t chunk_index) {
    HostMappedChunk& chunk = host_mapped_chunks[chunk_index];
    if (chunk.buffer != VK_NULL_HANDLE || chunk.failed) {
        return chunk.buffer;
    }
    const uint64_t chunk_offset = static_cast<uint64_t>(chunk_index) << HostMappedChunkBits;
    uint64_t chunk_size = std::min(host_mapped_size - chunk_offset, HostMappedChunkSize);
    chunk_size &= ~(host_mapped_min_alignment - 1);
    if (chunk_size == 0) {
        chunk.failed = true;
        return VK_NULL_HANDLE;
    }

    const vk::DeviceDispatch& dld = device.GetDispatchLoader();
    const VkDevice handle = *device.GetLogical();
    void* const pointer = const_cast<uint8_t*>(host_mapped_base + chunk_offset);

    VkMemoryHostPointerPropertiesEXT pointer_properties{
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
        .pNext = nullptr,
        .memoryTypeBits = 0,
    };
    if (pfn_get_host_pointer_properties(handle, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                        pointer, &pointer_properties) != VK_SUCCESS ||
        (pointer_properties.memoryTypeBits & host_mapped_type_bits) == 0) {
        chunk.failed = true;
        return VK_NULL_HANDLE;
    }

    const VkExternalMemoryBufferCreateInfo external_info{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    const VkBufferCreateInfo buffer_info{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external_info,
        .flags = 0,
        .size = chunk_size,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    VkBuffer buffer{};
    if (dld.vkCreateBuffer(handle, &buffer_info, nullptr, &buffer) != VK_SUCCESS) {
        chunk.failed = true;
        return VK_NULL_HANDLE;
    }

    VkMemoryRequirements requirements{};
    pfn_get_buffer_memory_requirements(handle, buffer, &requirements);
    const uint32_t type_bits =
        pointer_properties.memoryTypeBits & host_mapped_type_bits & requirements.memoryTypeBits;
    if (type_bits == 0 || chunk_size < requirements.size) {
        dld.vkDestroyBuffer(handle, buffer, nullptr);
        chunk.failed = true;
        return VK_NULL_HANDLE;
    }

    const VkImportMemoryHostPointerInfoEXT import_info{
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .pNext = nullptr,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = pointer,
    };
    const VkMemoryAllocateInfo allocate_info{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &import_info,
        .allocationSize = chunk_size,
        .memoryTypeIndex = static_cast<uint32_t>(std::countr_zero(type_bits)),
    };
    // Pinned before the driver takes the pages, released only after Vulkan frees them
    if (host_mapped_on_pin) {
        host_mapped_on_pin(chunk_offset, chunk_size, true);
    }
    const auto unpin = [&] {
        if (host_mapped_on_pin) {
            host_mapped_on_pin(chunk_offset, chunk_size, false);
        }
    };
    VkDeviceMemory memory{};
    if (dld.vkAllocateMemory(handle, &allocate_info, nullptr, &memory) != VK_SUCCESS) {
        dld.vkDestroyBuffer(handle, buffer, nullptr);
        unpin();
        chunk.failed = true;
        LOG_WARNING(Render_Vulkan, "Importing {} MiB guest RAM chunk at offset {:#x} failed",
                    chunk_size >> 20, chunk_offset);
        return VK_NULL_HANDLE;
    }
    if (dld.vkBindBufferMemory(handle, buffer, memory, 0) != VK_SUCCESS) {
        dld.vkDestroyBuffer(handle, buffer, nullptr);
        dld.vkFreeMemory(handle, memory, nullptr);
        unpin();
        chunk.failed = true;
        return VK_NULL_HANDLE;
    }

    chunk.buffer = buffer;
    chunk.memory = memory;
    chunk.size = chunk_size;
    ++host_mapped_imported_chunks;
    host_mapped_imported_bytes += chunk_size;
    if (host_mapped_imported_chunks == 1 ||
        (host_mapped_imported_chunks >= 4 && std::has_single_bit(host_mapped_imported_chunks))) {
        LOG_INFO(Render_Vulkan, "On-demand guest RAM imported: {} chunks ({} MiB of {} MiB)",
                 host_mapped_imported_chunks, host_mapped_imported_bytes >> 20,
                 host_mapped_size >> 20);
    }
    return buffer;
}

uint64_t BufferCacheRuntime::GetDeviceLocalMemory() const {
    return device.GetDeviceLocalMemory();
}

uint64_t BufferCacheRuntime::GetDeviceMemoryUsage() const {
    return device.GetDeviceMemoryUsage();
}

bool BufferCacheRuntime::CanReportMemoryUsage() const {
    return device.CanReportMemoryUsage();
}

bool BufferCacheRuntime::ShouldStreamUniformBuffer(const Buffer& buffer, uint32_t offset, uint32_t size) const {
    // Updating constants already used by this frame otherwise ends the render pass
    // for an ordered upload. Stream a snapshot on drivers that benefit from it.
    // The caller requires CPU-modified data and excludes GPU-modified ranges.
    const VkDriverIdKHR driver = device.GetDriverID();
    return driver == VK_DRIVER_ID_MOLTENVK && buffer.IsRegionUsed(offset, size);
}

uint32_t BufferCacheRuntime::GetStorageBufferAlignment() const {
    return static_cast<uint32_t>(device.GetStorageBufferAlignment());
}

void BufferCacheRuntime::TickFrame(Common::SlotVector<Buffer>& slot_buffers) noexcept {
    slot_buffers.ForEachOccupied([](Buffer& buffer) { buffer.ResetUsageTracking(); });
}

void BufferCacheRuntime::MarkHostWrite(const Buffer& buffer) {
    scheduler.MarkBufferWrite(buffer.Handle());
}

VkBuffer BufferCacheRuntime::WriteTrackBitmap() {
    if (!write_track_bitmap) {
        constexpr uint64_t size = Shader::Backend::SPIRV::WRITE_TRACK_WORDS * sizeof(uint32_t);
        write_track_bitmap = CreateBuffer(device, memory_allocator, staging_pool, size);
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([buffer = *write_track_bitmap](vk::CommandBuffer cmdbuf) {
            cmdbuf.FillBuffer(buffer, 0, VK_WHOLE_SIZE, 0);
            const VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                          VK_ACCESS_TRANSFER_WRITE_BIT,
                                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, barrier);
        });
    }
    return *write_track_bitmap;
}

bool BufferCacheRuntime::CanTrackedReadback(const VideoCommon::BufferCopy& copy,
                                            DAddr device_addr) const {
    // No page has been marked before the first tracking shader bound the bitmap
    return write_track_bitmap && ((device_addr | copy.src_offset | copy.dst_offset | copy.size) & 3) == 0 &&
           copy.size + device.GetStorageBufferAlignment() <= device.GetMaxStorageBufferRange();
}

void BufferCacheRuntime::PreTrackedReadbackBarrier() {
    // Every store of the marking shaders and every earlier write of the sources is visible
    static constexpr VkMemoryBarrier BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
    };
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, BARRIER);
    });
}

void BufferCacheRuntime::PostTrackedReadbackBarrier() {
    static constexpr VkMemoryBarrier BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT |
                         VK_ACCESS_HOST_READ_BIT,
    };
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0,
                               BARRIER);
    });
}

void BufferCacheRuntime::TrackedReadback(Buffer& buffer, const StagingBufferRef& data,
                                         const StagingBufferRef& flags,
                                         const VideoCommon::BufferCopy& copy, uint64_t flag_offset,
                                         DAddr device_addr) {
    if (!tracked_readback_pass) {
        tracked_readback_pass = std::make_unique<TrackedReadbackPass>(
            device, scheduler, readback_descriptor_pool, readback_descriptor_queue);
    }
    tracked_readback_pass->Copy(buffer.Handle(), data.buffer, flags.buffer, *write_track_bitmap,
                                copy.src_offset, copy.dst_offset, copy.size,
                                flags.offset + flag_offset, flags.offset + flags.mapped_span.size(),
                                Shader::Backend::SPIRV::WRITE_TRACK_WORDS * sizeof(uint32_t),
                                device_addr);
}

uint64_t BufferCacheRuntime::CurrentTick() const noexcept {
    return scheduler.CurrentTick();
}

bool BufferCacheRuntime::IsFree(uint64_t tick) const noexcept {
    return scheduler.IsFree(tick);
}

void BufferCacheRuntime::Wait(uint64_t tick) {
    scheduler.Wait(tick);
}

void BufferCacheRuntime::Finish() {
    scheduler.Finish();
}

void BufferCacheRuntime::NotifyRecorded(uint64_t start_tick) noexcept {
    if (const uint64_t tick = scheduler.CurrentTick(); tick != start_tick) [[unlikely]] {
        usage_tick_floor = tick;
    }
}

bool BufferCacheRuntime::CanReorderUpload(const Buffer& buffer,
                                          std::span<const VideoCommon::BufferCopy> copies) {
    if (videoSettings.disable_buffer_reorder) {
        return false;
    }
    // Regions stay marked for the whole frame. Once the GPU has finished with the buffer, an
    // upload can still go first instead of ending the render pass.
    const bool is_idle = scheduler.IsFree(std::max(buffer.LastUsageTick(), usage_tick_floor));
    return std::ranges::all_of(copies, [&](const VideoCommon::BufferCopy& copy) {
        const VideoCommon::IR::BufferAccess dst = copy.Destination();
        return dst.Fits(buffer.SizeBytes()) &&
               (is_idle || !buffer.IsRegionUsed(dst.offset, dst.size));
    });
}

namespace {
struct alignas(VideoCommon::IR::BufferTransferItem<VkBuffer>) VkBufferTransferBatch {
    using Item = VideoCommon::IR::BufferTransferItem<VkBuffer>;
    static constexpr size_t MaxItems = 24;

    uint32_t count{1};
    uint32_t padding{};

    [[nodiscard]] bool CanAppend(const VkBufferTransferBatch&, const Item* existing,
                                 const Item& incoming) const noexcept {
        return VideoCommon::IR::CanAppendBufferTransfer(existing, count, incoming);
    }

    void operator()(vk::CommandBuffer cmdbuf, vk::CommandBuffer, const Item* items,
                    size_t num_items) const {
        static constexpr VkMemoryBarrier READ_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        };
        static constexpr VkMemoryBarrier WRITE_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, READ_BARRIER);
        std::array<VkBufferCopy, MaxItems> vk_copies;
        size_t i = 0;
        while (i < num_items) {
            const Item& item = items[i];
            if (item.kind == Item::Kind::Fill) {
                cmdbuf.FillBuffer(item.dst, item.dst_offset, item.size, item.fill_value);
                ++i;
                continue;
            }
            // Coalesce consecutive Copy items sharing the same (src, dst) pair into one API call.
            size_t run = 0;
            const VkBuffer src = item.src;
            const VkBuffer dst = item.dst;
            while (i < num_items && items[i].kind == Item::Kind::Copy && items[i].src == src &&
                   items[i].dst == dst) {
                const Item& copy = items[i++];
                VkBufferCopy* const previous = run != 0 ? &vk_copies[run - 1] : nullptr;
                if (previous && previous->srcOffset + previous->size == copy.src_offset &&
                    previous->dstOffset + previous->size == copy.dst_offset) {
                    previous->size += copy.size;
                    continue;
                }
                vk_copies[run++] = VkBufferCopy{
                    .srcOffset = copy.src_offset,
                    .dstOffset = copy.dst_offset,
                    .size = copy.size,
                };
            }
            cmdbuf.CopyBuffer(src, dst, vk::Span(vk_copies.data(), run));
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, WRITE_BARRIER);
    }
};
static_assert(std::is_trivially_destructible_v<VkBufferTransferBatch>);
static_assert(std::is_trivially_copyable_v<VkBufferTransferBatch::Item>);
} // Anonymous namespace

void BufferCacheRuntime::CopyBuffer(VkBuffer dst_buffer, VkBuffer src_buffer,
                                    std::span<const VideoCommon::BufferCopy> copies, bool barrier,
                                    bool can_reorder_upload) {
    if (dst_buffer == VK_NULL_HANDLE || src_buffer == VK_NULL_HANDLE || copies.empty()) {
        return;
    }
    static constexpr VkMemoryBarrier READ_BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    static constexpr VkMemoryBarrier WRITE_BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    };

    if (can_reorder_upload) {
        // Measuring a popular game, this number never exceeds the specified size once data is warmed up
        boost::container::small_vector<VkBufferCopy, 8> vk_copies(copies.size());
        std::ranges::transform(copies, vk_copies.begin(), MakeBufferCopy);
        // Upload commands run on current_upload_cmdbuf strictly before current_cmdbuf and end with
        // a TRANSFER -> ALL_COMMANDS barrier, leaving current_cmdbuf execution-idle state intact.
        const bool was_idle = scheduler.IsExecutionIdle();
        Scheduler* const sched = &scheduler;
        scheduler.RecordWithUploadBuffer([sched, src_buffer, dst_buffer, vk_copies](
                                             vk::CommandBuffer, vk::CommandBuffer upload_cmdbuf) {
            sched->EnsureUploadOrder(upload_cmdbuf, dst_buffer, vk_copies);
            upload_cmdbuf.CopyBuffer(src_buffer, dst_buffer, vk_copies);
        });
        if (was_idle) {
            scheduler.MarkExecutionIdle();
        }
        return;
    }

    scheduler.MarkBufferWrite(dst_buffer);
    if (barrier) {
        // The barriers around the copy wait for all earlier commands and publish their writes
        scheduler.ClearPendingComputeBarrier();
    }
    scheduler.RequestOutsideRenderPassOperationContext();
    if (barrier && copies.size() == 1 && copies[0].size != 0) {
        const VkBufferTransferBatch header{};
        const VkBufferTransferBatch::Item item =
            VkBufferTransferBatch::Item::MakeCopy(dst_buffer, src_buffer, copies[0]);
        scheduler.RecordVariableBatch(header, item, VkBufferTransferBatch::MaxItems);
        scheduler.MarkExecutionIdle();
        return;
    }

    boost::container::small_vector<VkBufferCopy, 8> vk_copies(copies.size());
    std::ranges::transform(copies, vk_copies.begin(), MakeBufferCopy);
    scheduler.Record([src_buffer, dst_buffer, vk_copies, barrier](vk::CommandBuffer cmdbuf) {
        if (barrier) {
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, READ_BARRIER);
        }
        cmdbuf.CopyBuffer(src_buffer, dst_buffer, vk_copies);
        if (barrier) {
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, WRITE_BARRIER);
        }
    });
    if (barrier) {
        scheduler.MarkExecutionIdle();
    }
}

void BufferCacheRuntime::PreCopyBarrier() {
    static constexpr VkMemoryBarrier READ_BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, READ_BARRIER);
    });
}

void BufferCacheRuntime::PostCopyBarrier() {
    static constexpr VkMemoryBarrier WRITE_BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    };
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0, WRITE_BARRIER);
    });
    scheduler.MarkExecutionIdle();
}

void BufferCacheRuntime::ClearBuffer(VkBuffer dest_buffer, uint32_t offset, size_t size, uint32_t value) {
    if (dest_buffer == VK_NULL_HANDLE || size == 0) {
        return;
    }
    scheduler.MarkBufferWrite(dest_buffer);
    // The barriers around the fill wait for all earlier commands and publish their writes
    scheduler.ClearPendingComputeBarrier();
    scheduler.RequestOutsideRenderPassOperationContext();
    const VkBufferTransferBatch header{};
    const VkBufferTransferBatch::Item item =
        VkBufferTransferBatch::Item::MakeFill(dest_buffer, offset, size, value);
    scheduler.RecordVariableBatch(header, item, VkBufferTransferBatch::MaxItems);
    scheduler.MarkExecutionIdle();
}

bool BufferCacheRuntime::ClearNewBuffer(Buffer& buffer, uint32_t offset, size_t size) {
    const VkBuffer dst_buffer = buffer.Handle();
    if (dst_buffer == VK_NULL_HANDLE || size == 0) {
        return true;
    }
    if (videoSettings.disable_buffer_reorder || (offset & 3U) != 0 || (size & 3U) != 0) {
        return false;
    }
    const bool was_idle = scheduler.IsExecutionIdle();
    Scheduler* const sched = &scheduler;
    scheduler.RecordWithUploadBuffer([sched, dst_buffer, offset, size](
                                         vk::CommandBuffer, vk::CommandBuffer upload_cmdbuf) {
        const VkBufferCopy range{
            .srcOffset = 0,
            .dstOffset = offset,
            .size = size,
        };
        sched->EnsureUploadOrder(upload_cmdbuf, dst_buffer,
                                 std::span<const VkBufferCopy>(&range, 1));
        upload_cmdbuf.FillBuffer(dst_buffer, offset, size, 0);
    });
    if (was_idle) {
        scheduler.MarkExecutionIdle();
    }
    return true;
}

void BufferCacheRuntime::BindIndexBuffer(PrimitiveTopology topology, IndexFormat index_format,
                                         uint32_t base_vertex, uint32_t num_indices, VkBuffer buffer,
                                         uint32_t offset, uint32_t size) {
    VkIndexType vk_index_type = MaxwellToVK::IndexFormat(index_format);
    VkDeviceSize vk_offset = offset;
    VkBuffer vk_buffer = buffer;
    first_index_bias = 0;
    if (topology == PrimitiveTopology::Quads || topology == PrimitiveTopology::QuadStrip) {
        vk_index_type = VK_INDEX_TYPE_UINT32;
        std::tie(vk_buffer, vk_offset) =
            quad_index_pass.Assemble(index_format, num_indices, base_vertex, buffer, offset,
                                     topology == PrimitiveTopology::QuadStrip);
    } else if (vk_index_type == VK_INDEX_TYPE_UINT8_EXT && !device.IsExtIndexTypeUint8Supported()) {
        vk_index_type = VK_INDEX_TYPE_UINT16;
        if (uint8_pass && size != 0 && buffer != VK_NULL_HANDLE) {
            // The binding includes firstIndex's prefix; DrawIndexed still uses
            // that firstIndex after conversion. Never read beyond the guest range.
            std::tie(vk_buffer, vk_offset) = uint8_pass->Assemble(size, buffer, offset);
        }
    }
    if (rebase_indices && vk_buffer != VK_NULL_HANDLE && vk_buffer == buffer &&
        index_format != IndexFormat::UnsignedByte &&
        topology != PrimitiveTopology::Quads && topology != PrimitiveTopology::QuadStrip &&
        (vk_index_type == VK_INDEX_TYPE_UINT16 || vk_index_type == VK_INDEX_TYPE_UINT32)) {
        const uint32_t stride = vk_index_type == VK_INDEX_TYPE_UINT16 ? 2 : 4;
        if (offset % stride == 0 && uint64_t{base_vertex} + num_indices <= size / stride &&
            uint64_t{offset} + size <= std::numeric_limits<uint32_t>::max()) {
            first_index_bias = offset / stride;
            vk_offset = 0;
        }
    }
    if (vk_buffer == VK_NULL_HANDLE) {
        // Vulkan doesn't support null index buffers. Replace it with our own null buffer.
        ReserveNullBuffer();
        vk_buffer = *null_buffer;
    }
    // A converted range is new memory each time; a guest range bound again needs no command
    if (vk_buffer != buffer) {
        scheduler.InvalidateIndexBinding();
    } else if (!scheduler.UpdateIndexBinding(vk_buffer, vk_offset, vk_index_type)) {
        return;
    }
    scheduler.Record([vk_buffer, vk_offset, vk_index_type](vk::CommandBuffer cmdbuf) {
        cmdbuf.BindIndexBuffer(vk_buffer, vk_offset, vk_index_type);
    });
}

void BufferCacheRuntime::BindHostUint8IndexBuffer(std::span<const uint8_t> indices, uint32_t skip,
                                                  bool primitive_restart) {
    // The staging pool keeps the allocation until the submission using it retires. The draw
    // reads from skip on, so bind before the widened indices rather than staging the prefix.
    const size_t prefix = size_t{skip} * sizeof(uint16_t);
    StagingBufferRef staging = staging_pool.Request(indices.size() * sizeof(uint16_t), MemoryUsage::Upload);
    uint16_t* widened = reinterpret_cast<uint16_t*>(staging.mapped_span.data());
    if (staging.offset >= prefix) {
        staging.offset -= prefix;
    } else {
        staging = staging_pool.Request(prefix + indices.size() * sizeof(uint16_t), MemoryUsage::Upload);
        widened = reinterpret_cast<uint16_t*>(staging.mapped_span.data()) + skip;
    }
    if (primitive_restart) {
        // Vulkan only restarts on the all-ones value of the index type
        std::ranges::transform(indices, widened,
                               [](uint8_t index) { return index == 0xFF ? uint16_t{0xFFFF} : uint16_t{index}; });
    } else {
        std::ranges::copy(indices, widened);
    }
    scheduler.InvalidateIndexBinding();
    scheduler.Record([buffer = staging.buffer, offset = staging.offset](vk::CommandBuffer cmdbuf) {
        cmdbuf.BindIndexBuffer(buffer, offset, VK_INDEX_TYPE_UINT16);
    });
}

void BufferCacheRuntime::BindHostQuadIndexBuffer(std::span<const uint8_t> indices,
                                                 IndexFormat index_format, uint32_t base_vertex,
                                                 uint32_t num_indices, bool is_strip) {
    // Mirrors vulkan_quad_indexed.comp exactly, corner order included: reversing it
    // flips the facing and the quad is culled.
    static constexpr std::array<uint32_t, 6> QUAD_CORNERS{0, 1, 2, 0, 2, 3};
    static constexpr std::array<uint32_t, 6> STRIP_CORNERS{0, 3, 1, 0, 2, 3};
    const uint32_t index_size = index_format == IndexFormat::UnsignedByte    ? 1
                           : index_format == IndexFormat::UnsignedShort ? 2
                                                                        : 4;
    const size_t available_indices = indices.size() / index_size;
    const size_t bounded_indices = std::min<size_t>(num_indices, available_indices);
    const size_t primitives =
        bounded_indices < 4 ? 0 : (is_strip ? (bounded_indices - 2) / 2 : bounded_indices / 4);
    if (primitives == 0) {
        ReserveNullBuffer();
        scheduler.InvalidateIndexBinding();
        scheduler.Record([this](vk::CommandBuffer cmdbuf) {
            cmdbuf.BindIndexBuffer(*null_buffer, 0, VK_INDEX_TYPE_UINT32);
        });
        return;
    }
    const size_t num_tri_vertices = primitives * 6;
    StagingBufferRef staging = staging_pool.Request(num_tri_vertices * sizeof(uint32_t), MemoryUsage::Upload);
    uint32_t* const out = reinterpret_cast<uint32_t*>(staging.mapped_span.data());
    const uint8_t* const src = indices.data();
    const auto read = [src, index_size](size_t at) -> uint32_t {
        switch (index_size) {
        case 1:
            return src[at];
        case 2: {
            uint16_t value;
            std::memcpy(&value, src + at * 2, sizeof(value));
            return value;
        }
        default: {
            uint32_t value;
            std::memcpy(&value, src + at * 4, sizeof(value));
            return value;
        }
        }
    };
    const std::array<uint32_t, 6>& corners = is_strip ? STRIP_CORNERS : QUAD_CORNERS;
    const size_t stride = is_strip ? 2 : 4;
    if (!is_strip && index_size == 4) {
        for (size_t id = 0; id < primitives; ++id) {
            uint32_t q[4];
            std::memcpy(q, src + id * 16, sizeof(q));
            uint32_t* const tri = out + id * 6;
            tri[0] = q[0] + base_vertex;
            tri[1] = q[1] + base_vertex;
            tri[2] = q[2] + base_vertex;
            tri[3] = q[0] + base_vertex;
            tri[4] = q[2] + base_vertex;
            tri[5] = q[3] + base_vertex;
        }
    } else {
        for (size_t id = 0; id < primitives; ++id) {
            for (size_t k = 0; k < 6; ++k) {
                out[id * 6 + k] = read(id * stride + corners[k]) + base_vertex;
            }
        }
    }
    scheduler.InvalidateIndexBinding();
    scheduler.Record([buffer = staging.buffer, offset = staging.offset](vk::CommandBuffer cmdbuf) {
        cmdbuf.BindIndexBuffer(buffer, offset, VK_INDEX_TYPE_UINT32);
    });
}

void BufferCacheRuntime::BindQuadIndexBuffer(PrimitiveTopology topology, uint32_t first, uint32_t count) {
    // Guard in 64-bit against bogus/corrupted guest vertex counts (or first + count
    // overflow) before growing the quad LUT buffer (which stores 4 offset copies).
    static constexpr uint64_t MAX_QUAD_LUT_VERTICES = 4ULL * 1024 * 1024;
    const uint64_t required_vertices = uint64_t{first} + uint64_t{count};
    if (count == 0 || required_vertices > MAX_QUAD_LUT_VERTICES) {
        if (required_vertices > MAX_QUAD_LUT_VERTICES) {
            static std::atomic<uint32_t> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_WARNING(Render_Vulkan,
                            "Refusing quad LUT growth for huge draw (topology={} first={} count={})",
                            static_cast<uint32_t>(topology), first, count);
            }
        }
        ReserveNullBuffer();
        scheduler.InvalidateIndexBinding();
        scheduler.Record([this](vk::CommandBuffer cmdbuf) {
            cmdbuf.BindIndexBuffer(*null_buffer, 0, VK_INDEX_TYPE_UINT32);
        });
        return;
    }

    if (topology == PrimitiveTopology::Quads) {
        quad_array_index_buffer->UpdateBuffer(static_cast<uint32_t>(required_vertices));
        quad_array_index_buffer->BindBuffer(first);
    } else if (topology == PrimitiveTopology::QuadStrip) {
        quad_strip_index_buffer->UpdateBuffer(static_cast<uint32_t>(required_vertices));
        quad_strip_index_buffer->BindBuffer(first);
    }
}

void BufferCacheRuntime::BindVertexBuffer(uint32_t index, VkBuffer buffer, uint32_t offset, uint32_t size,
                                          uint32_t stride) {
    index = vertex_binding_map[index];
    if (index >= device.GetMaxVertexInputBindings()) {
        return;
    }
    scheduler.InvalidateVertexBindings();
    if (device.IsExtExtendedDynamicStateSupported()) {
        scheduler.Record([index, buffer, offset, size, stride](vk::CommandBuffer cmdbuf) {
            const VkDeviceSize vk_offset = buffer != VK_NULL_HANDLE ? offset : 0;
            const VkDeviceSize vk_size = buffer != VK_NULL_HANDLE ? size : VK_WHOLE_SIZE;
            const VkDeviceSize vk_stride = stride;
            cmdbuf.BindVertexBuffers2EXT(index, 1, &buffer, &vk_offset, &vk_size, &vk_stride);
        });
    } else {
        if (!device.HasNullDescriptor() && buffer == VK_NULL_HANDLE) {
            ReserveNullBuffer();
            buffer = *null_buffer;
            offset = 0;
        }
        scheduler.Record([index, buffer, offset](vk::CommandBuffer cmdbuf) {
            cmdbuf.BindVertexBuffer(index, buffer, offset);
        });
    }
}

void BufferCacheRuntime::BindVertexBuffers(VideoCommon::HostBindings<Buffer>& bindings) {
    if (compact_vertex_bindings) {
        std::array<VkBuffer, 32> buffers{};
        std::array<VkDeviceSize, 32> offsets{};
        std::array<VkDeviceSize, 32> sizes{};
        std::array<VkDeviceSize, 32> strides{};
        uint32_t mask{};
        for (uint32_t index = 0; index < bindings.buffers.size(); ++index) {
            const uint32_t host = vertex_binding_map[bindings.min_index + index];
            if (host >= device.GetMaxVertexInputBindings()) {
                continue;
            }
            buffers[host] = bindings.buffers[index]->Handle();
            offsets[host] = bindings.offsets[index];
            sizes[host] = bindings.sizes[index];
            strides[host] = bindings.strides[index];
            if (buffers[host] == VK_NULL_HANDLE) {
                offsets[host] = 0;
                sizes[host] = VK_WHOLE_SIZE;
                if (!device.HasNullDescriptor()) {
                    ReserveNullBuffer();
                    buffers[host] = *null_buffer;
                }
            }
            mask |= 1U << host;
        }
        if (mask != 0) {
            // The identity path deduplicates against what it bound itself
            scheduler.InvalidateVertexBindings();
            scheduler.Record([buffers, offsets, sizes, strides, mask,
                              dynamic = device.IsExtExtendedDynamicStateSupported()]
                             (vk::CommandBuffer cmdbuf) {
                uint32_t remaining = mask;
                while (remaining != 0) {
                    const uint32_t first = static_cast<uint32_t>(std::countr_zero(remaining));
                    const uint32_t count = static_cast<uint32_t>(std::countr_one(remaining >> first));
                    if (dynamic) {
                        cmdbuf.BindVertexBuffers2EXT(first, count, buffers.data() + first,
                                                    offsets.data() + first, sizes.data() + first,
                                                    strides.data() + first);
                    } else {
                        cmdbuf.BindVertexBuffers(first, count, buffers.data() + first,
                                                 offsets.data() + first);
                    }
                    const uint32_t range = count == 32 ? ~0U : ((1U << count) - 1) << first;
                    remaining &= ~range;
                }
            });
        }
        return;
    }
    const uint32_t device_max = device.GetMaxVertexInputBindings();
    const uint32_t min_binding = std::min(bindings.min_index, device_max);
    const uint32_t max_binding = std::min(bindings.max_index, device_max);
    const uint32_t binding_count = max_binding - min_binding;
    if (binding_count == 0) {
        return;
    }
    std::array<VkBuffer, 32> buffer_handles;
    for (uint32_t index = 0; index < binding_count; ++index) {
        VkBuffer handle = bindings.buffers[index]->Handle();
        if (handle == VK_NULL_HANDLE) {
            bindings.offsets[index] = 0;
            bindings.sizes[index] = VK_WHOLE_SIZE;
            if (!device.HasNullDescriptor()) {
                ReserveNullBuffer();
                handle = *null_buffer;
            }
        }
        buffer_handles[index] = handle;
    }
    const bool eds = device.IsExtExtendedDynamicStateSupported();
    if (!scheduler.UpdateVertexBindings(min_binding, binding_count, buffer_handles.data(),
                                        bindings.offsets.data(), bindings.sizes.data(),
                                        bindings.strides.data(), eds)) {
        return;
    }
    const auto record_tiered = [&]<size_t N>() {
        if (eds) {
            std::array<VkBuffer, N> h{};
            std::array<VkDeviceSize, N> o{};
            std::array<VkDeviceSize, N> s{};
            std::array<VkDeviceSize, N> st{};
            std::copy_n(buffer_handles.data(), binding_count, h.data());
            std::copy_n(bindings.offsets.data(), binding_count, o.data());
            std::copy_n(bindings.sizes.data(), binding_count, s.data());
            std::copy_n(bindings.strides.data(), binding_count, st.data());
            scheduler.Record(
                [min_binding, binding_count, h, o, s, st](vk::CommandBuffer cmdbuf) {
                    cmdbuf.BindVertexBuffers2EXT(min_binding, binding_count, h.data(), o.data(),
                                                 s.data(), st.data());
                });
        } else {
            std::array<VkBuffer, N> h{};
            std::array<VkDeviceSize, N> o{};
            std::copy_n(buffer_handles.data(), binding_count, h.data());
            std::copy_n(bindings.offsets.data(), binding_count, o.data());
            scheduler.Record([min_binding, binding_count, h, o](vk::CommandBuffer cmdbuf) {
                cmdbuf.BindVertexBuffers(min_binding, binding_count, h.data(), o.data());
            });
        }
    };
    if (binding_count == 1) {
        if (eds) {
            scheduler.Record([min_binding, h = buffer_handles[0], o = bindings.offsets[0],
                              s = bindings.sizes[0],
                              st = bindings.strides[0]](vk::CommandBuffer cmdbuf) {
                cmdbuf.BindVertexBuffers2EXT(min_binding, 1, &h, &o, &s, &st);
            });
        } else {
            scheduler.Record([min_binding, h = buffer_handles[0],
                              o = bindings.offsets[0]](vk::CommandBuffer cmdbuf) {
                cmdbuf.BindVertexBuffers(min_binding, 1, &h, &o);
            });
        }
    } else if (binding_count <= 4) {
        record_tiered.template operator()<4>();
    } else if (binding_count <= 8) {
        record_tiered.template operator()<8>();
    } else {
        record_tiered.template operator()<32>();
    }
}

void BufferCacheRuntime::BindTransformFeedbackBuffer(uint32_t index, VkBuffer buffer, uint32_t offset,
                                                     uint32_t size) {
    if (!device.IsExtTransformFeedbackSupported()) {
        // Already logged in the rasterizer
        return;
    }
    if (buffer == VK_NULL_HANDLE) {
        // Vulkan doesn't support null transform feedback buffers.
        // Replace it with our own null buffer.
        ReserveNullBuffer();
        buffer = *null_buffer;
        offset = 0;
        size = 0;
    }
    scheduler.Record([index, buffer, offset, size](vk::CommandBuffer cmdbuf) {
        const VkDeviceSize vk_offset = offset;
        const VkDeviceSize vk_size = size;
        cmdbuf.BindTransformFeedbackBuffersEXT(index, 1, &buffer, &vk_offset, &vk_size);
    });
}

void BufferCacheRuntime::BindTransformFeedbackBuffers(VideoCommon::HostBindings<Buffer>& bindings) {
    if (!device.IsExtTransformFeedbackSupported()) {
        // Kept for the shaders writing what transform feedback would capture
        for (size_t index = 0; index < emulated_xfb_buffers.size(); ++index) {
            EmulatedTransformFeedbackBuffer next{};
            if (index < bindings.buffers.size() && bindings.buffers[index] != nullptr) {
                Buffer& buffer{*bindings.buffers[index]};
                const uint64_t offset{bindings.offsets[index]};
                next.buffer = buffer.Handle();
                next.offset = static_cast<uint32_t>(offset);
                next.size = static_cast<uint32_t>(bindings.sizes[index]);
                next.capacity = buffer.SizeBytes() > offset ? buffer.SizeBytes() - offset : 0;
            }
            EmulatedTransformFeedbackBuffer& current{emulated_xfb_buffers[index]};
            // Draws keep capturing after each other while the buffer stays the same
            if (next.buffer == current.buffer && next.offset == current.offset &&
                next.size == current.size) {
                next.written = current.written;
            }
            current = next;
        }
        return;
    }
    boost::container::small_vector<VkBuffer, 4> buffer_handles;
    for (uint32_t index = 0; index < bindings.buffers.size(); ++index) {
        buffer_handles.push_back(bindings.buffers[index]->Handle());
    }
    scheduler.Record([bindings_ = std::move(bindings),
                      buffer_handles_ = std::move(buffer_handles)](vk::CommandBuffer cmdbuf) {
        cmdbuf.BindTransformFeedbackBuffersEXT(0, static_cast<uint32_t>(buffer_handles_.size()),
                                               buffer_handles_.data(), bindings_.offsets.data(),
                                               bindings_.sizes.data());
    });
}

void BufferCacheRuntime::ReserveNullBuffer() {
    if (!null_buffer) {
        null_buffer = CreateNullBuffer();
    }
}

vk::Buffer BufferCacheRuntime::CreateNullBuffer() {
    VkBufferCreateInfo create_info{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = 4,
        .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (device.IsExtTransformFeedbackSupported()) {
        create_info.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    vk::Buffer ret = memory_allocator.CreateBuffer(create_info, MemoryUsage::DeviceLocal);
    if (device.HasDebuggingToolAttached()) {
        ret.SetObjectNameEXT("Null buffer");
    }

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([buffer = *ret](vk::CommandBuffer cmdbuf) {
        cmdbuf.FillBuffer(buffer, 0, VK_WHOLE_SIZE, 0);
    });

    return ret;
}
} // namespace Vulkan
