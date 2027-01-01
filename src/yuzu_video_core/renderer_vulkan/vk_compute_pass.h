// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <span>
#include <utility>

#include <boost/container/small_vector.hpp>

#include <cstdint>
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/texture_cache/types.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCommon {
struct ImageInfo;
struct SwizzleParameters;
}

namespace Vulkan {

class Device;
class StagingBufferPool;
class Scheduler;
class Image;
struct StagingBufferRef;

class ComputePass {
public:
    explicit ComputePass(const Device& device, DescriptorPool& descriptor_pool,
                         vk::Span<VkDescriptorSetLayoutBinding> bindings,
                         vk::Span<VkDescriptorUpdateTemplateEntry> templates,
                         const DescriptorBankInfo& bank_info,
                         vk::Span<VkPushConstantRange> push_constants, std::span<const uint32_t> code,
                         std::optional<uint32_t> optional_subgroup_size = std::nullopt);
    ~ComputePass();

protected:
    const Device& device;
    vk::DescriptorUpdateTemplate descriptor_template;
    vk::PipelineLayout layout;
    vk::Pipeline pipeline;
    vk::DescriptorSetLayout descriptor_set_layout;
    DescriptorAllocator descriptor_allocator;

private:
    vk::ShaderModule module;
};

class ReadbackDeltaPass final : public ComputePass {
public:
    ReadbackDeltaPass(const Device& device, Scheduler& scheduler, DescriptorPool& pool,
                     ComputePassDescriptorQueue& queue);
    void Copy(VkBuffer source, VkBuffer reference, VkBuffer destination, VkBuffer flags,
              uint64_t source_offset, uint64_t destination_offset, uint64_t size, uint64_t flag_offset,
              uint64_t flags_size, const std::array<uint32_t, 4>& valid_mask);
private:
    Scheduler& scheduler;
    ComputePassDescriptorQueue& queue;
};

// Copies the pages of a buffer range that compute shaders marked in the write tracking bitmap
class TrackedReadbackPass final : public ComputePass {
public:
    TrackedReadbackPass(const Device& device, Scheduler& scheduler, DescriptorPool& pool,
                        ComputePassDescriptorQueue& queue);
    void Copy(VkBuffer source, VkBuffer destination, VkBuffer flags, VkBuffer bitmap,
              uint64_t source_offset, uint64_t destination_offset, uint64_t size, uint64_t flag_offset,
              uint64_t flags_size, uint64_t bitmap_size, uint64_t device_addr);
private:
    Scheduler& scheduler;
    ComputePassDescriptorQueue& queue;
};

// Prepares indexed indirect counts on the upload command buffer. The caller
// must exclude inputs written by the current main command buffer.
class IndirectCountPass final : public ComputePass {
public:
    IndirectCountPass(const Device& device, Scheduler& scheduler, DescriptorPool& pool);
    void Convert(VkBuffer source, uint64_t source_offset, VkBuffer count, uint64_t count_offset,
                 VkBuffer destination, uint64_t destination_offset, uint32_t max_draws, uint32_t stride);

private:
    Scheduler& scheduler;
};

/// Prepares an indirect draw whose vertex and geometry stages run as compute
class VtgIndirectPass final : public ComputePass {
public:
    VtgIndirectPass(const Device& device, DescriptorPool& pool);

    /// Records the preparation. The buffers are the draw arguments, the draw information read by
    /// the stages, the dispatch and draw commands, and the capacity feedback. The parameters are
    /// the first argument word, the topology, the capacity in vertices, the indices per
    /// primitive and the mask the guest macro applies to the instance count.
    void Record(vk::CommandBuffer cmdbuf, const std::array<VkDescriptorBufferInfo, 4>& buffers,
                const std::array<uint32_t, 5>& parameters);
};

/// Packs a D24S8 download read as separate depth (32-bit words) and stencil (bytes) planes into
/// the guest's 32-bit texels, in place over the depth plane.
class DepthStencilPackPass final : public ComputePass {
public:
    explicit DepthStencilPackPass(const Device& device_, Scheduler& scheduler_,
                                  DescriptorPool& descriptor_pool_,
                                  ComputePassDescriptorQueue& compute_pass_descriptor_queue_);

    void Pack(VkBuffer buffer, VkDeviceSize depth_offset, VkDeviceSize stencil_offset,
              VkDeviceSize texels, bool float_depth, bool stencil_low);

private:
    Scheduler& scheduler;
    ComputePassDescriptorQueue& compute_pass_descriptor_queue;
};

class Uint8Pass final : public ComputePass {
public:
    explicit Uint8Pass(const Device& device_, Scheduler& scheduler_,
                       DescriptorPool& descriptor_pool_, StagingBufferPool& staging_buffer_pool_,
                       ComputePassDescriptorQueue& compute_pass_descriptor_queue_);
    ~Uint8Pass();

    /// Assemble uint8 indices into an uint16 index buffer
    /// Returns a pair with the staging buffer, and the offset where the assembled data is
    std::pair<VkBuffer, VkDeviceSize> Assemble(uint32_t num_vertices, VkBuffer src_buffer,
                                               uint32_t src_offset);

private:
    Scheduler& scheduler;
    StagingBufferPool& staging_buffer_pool;
    ComputePassDescriptorQueue& compute_pass_descriptor_queue;
};

class QuadIndexedPass final : public ComputePass {
public:
    explicit QuadIndexedPass(const Device& device_, Scheduler& scheduler_,
                             DescriptorPool& descriptor_pool_,
                             StagingBufferPool& staging_buffer_pool_,
                             ComputePassDescriptorQueue& compute_pass_descriptor_queue_);
    ~QuadIndexedPass();

    std::pair<VkBuffer, VkDeviceSize> Assemble(
        VideoCommon::IR::IndexFormat index_format, uint32_t num_vertices,
        uint32_t first_index, VkBuffer src_buffer, uint32_t src_offset, uint32_t src_size,
        bool is_strip, bool provoking_last);

private:
    Scheduler& scheduler;
    StagingBufferPool& staging_buffer_pool;
    ComputePassDescriptorQueue& compute_pass_descriptor_queue;
};

class ConditionalRenderingResolvePass final : public ComputePass {
public:
    explicit ConditionalRenderingResolvePass(
        const Device& device_, Scheduler& scheduler_, DescriptorPool& descriptor_pool_,
        ComputePassDescriptorQueue& compute_pass_descriptor_queue_);

    void Resolve(VkBuffer dst_buffer, VkBuffer src_buffer, uint32_t src_offset, bool compare_to_zero);

private:
    Scheduler& scheduler;
    ComputePassDescriptorQueue& compute_pass_descriptor_queue;
};

class QueriesPrefixScanPass final : public ComputePass {
public:
    explicit QueriesPrefixScanPass(const Device& device_, Scheduler& scheduler_,
                                   DescriptorPool& descriptor_pool_,
                                   ComputePassDescriptorQueue& compute_pass_descriptor_queue_);

    void Run(VkBuffer accumulation_buffer, VkBuffer dst_buffer, VkBuffer src_buffer,
             size_t number_of_sums, size_t min_accumulation_limit, size_t max_accumulation_limit);

private:
    Scheduler& scheduler;
    ComputePassDescriptorQueue& compute_pass_descriptor_queue;
};

class ASTCDecoderPass final : public ComputePass {
public:
    explicit ASTCDecoderPass(const Device& device_, Scheduler& scheduler_,
                             DescriptorPool& descriptor_pool_,
                             StagingBufferPool& staging_buffer_pool_,
                             ComputePassDescriptorQueue& compute_pass_descriptor_queue_,
                             MemoryAllocator& memory_allocator_);
    ~ASTCDecoderPass();

    /// Where a decode writes: an RGBA8 image with one storage view for each entry of the swizzles
    struct Target {
        VkImage image;
        VkImageAspectFlags aspect_mask;
        bool is_initialized;
        std::span<const VkImageView> views;
    };

    /// Decodes the ASTC data in map into target
    void AssembleInto(const VideoCommon::ImageInfo& info, size_t guest_size_bytes,
                      const Target& target, const StagingBufferRef& map,
                      std::span<const VideoCommon::SwizzleParameters> swizzles);

    void Assemble(Image& image, const StagingBufferRef& map,
                  std::span<const VideoCommon::SwizzleParameters> swizzles);

private:
    Scheduler& scheduler;
    StagingBufferPool& staging_buffer_pool;
    ComputePassDescriptorQueue& compute_pass_descriptor_queue;
    MemoryAllocator& memory_allocator;
};

/// Compresses one level of an RGBA8 image to BC1 or BC3 blocks in a buffer, or with bc7 to BC7 only
class BcEncoderPass final : public ComputePass {
public:
    explicit BcEncoderPass(const Device& device_, Scheduler& scheduler_,
                           DescriptorPool& descriptor_pool_,
                           ComputePassDescriptorQueue& compute_pass_descriptor_queue_, bool bc7);
    ~BcEncoderPass();

    /// Writes the blocks of every layer, row by row, out_offset bytes after the start of buffer
    void Encode(VkImageView source, uint32_t width, uint32_t height, uint32_t layers, bool bc3,
                VkBuffer buffer, VkDeviceSize buffer_size, VkDeviceSize out_offset);

private:
    Scheduler& scheduler;
    ComputePassDescriptorQueue& compute_pass_descriptor_queue;
};

class BlockLinearUnswizzle2DBufferPass final : public ComputePass {
public:
    BlockLinearUnswizzle2DBufferPass(const Device& device, Scheduler& scheduler,
                                    DescriptorPool& pool, StagingBufferPool& staging,
                                    ComputePassDescriptorQueue& queue);
    ~BlockLinearUnswizzle2DBufferPass();

    static bool IsSupported(const Image& image);

    std::pair<VkBuffer, boost::container::small_vector<VkBufferImageCopy, 16>> Unswizzle(
        Image& image, VkBuffer source, VkDeviceSize source_offset);

private:
    Scheduler& scheduler;
    StagingBufferPool& staging_buffer_pool;
    ComputePassDescriptorQueue& descriptor_queue;
};

class MSAACopyPass final : public ComputePass {
public:
    explicit MSAACopyPass(const Device& device_, Scheduler& scheduler_,
                          DescriptorPool& descriptor_pool_, StagingBufferPool& staging_buffer_pool_,
                          ComputePassDescriptorQueue& compute_pass_descriptor_queue_);
    ~MSAACopyPass();

    void CopyImage(Image& dst_image, Image& src_image,
                   std::span<const VideoCommon::ImageCopy> copies, bool msaa_to_non_msaa);

private:
    Scheduler& scheduler;
    StagingBufferPool& staging_buffer_pool;
    ComputePassDescriptorQueue& compute_pass_descriptor_queue;
    std::array<vk::ShaderModule, 2> modules;
    std::array<vk::Pipeline, 2> pipelines;
};

} // namespace Vulkan
