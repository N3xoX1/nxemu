// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include <boost/container/small_vector.hpp>

#include <array>
#include <cstdint>
#include "yuzu_video_core/renderer_vulkan/native_pipeline_build_queue.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/renderer_vulkan/descriptor_lookup.h"
#include "yuzu_video_core/renderer_vulkan/numeric_type_variants.h"
#include "yuzu_video_core/ir/compute_batch_tracker.h"
#include "yuzu_video_core/ir/compute_command.h"
#include "yuzu_video_core/renderer_vulkan/vk_buffer_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_runtime_texture_set.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCore {
class ShaderNotify;
}

namespace Vulkan {
class Device;
class PipelineStatistics;
class Scheduler;

struct ComputeDispatchAccesses {
    static constexpr size_t MaxBuffers = 48;
    static constexpr size_t MaxImages = 24;
    using BufferSpan = VideoCommon::IR::ComputeBufferSpan<VkBuffer>;
    using ImageSpan = VideoCommon::IR::ComputeImageSpan<VkImage>;

    std::array<BufferSpan, MaxBuffers> buffers{};
    std::array<ImageSpan, MaxImages> images{};
    size_t num_buffers{};
    size_t num_images{};
    bool untracked{};
    bool has_image_writes{};
    bool dynamic_image_reads{};

    void Reset() noexcept {
        num_buffers = 0;
        num_images = 0;
        untracked = false;
        has_image_writes = false;
        dynamic_image_reads = false;
    }

    void PushBuffer(VkBuffer buf, uint64_t off, uint64_t sz, uint64_t dev_addr, uint64_t dev_size,
                    bool is_write) noexcept {
        if (num_buffers >= MaxBuffers) {
            untracked = true;
            return;
        }
        buffers[num_buffers++] = BufferSpan{buf, off, sz, dev_addr, dev_size, is_write};
    }

    void PushImage(VkImage img, uint32_t img_id, bool is_write) noexcept {
        has_image_writes |= is_write;
        if (num_images >= MaxImages) {
            untracked = true;
            return;
        }
        images[num_images++] = ImageSpan{img, img_id, is_write};
    }

    [[nodiscard]] std::span<const BufferSpan> Buffers() const noexcept {
        return std::span<const BufferSpan>(buffers.data(), num_buffers);
    }

    [[nodiscard]] std::span<const ImageSpan> Images() const noexcept {
        return std::span<const ImageSpan>(images.data(), num_images);
    }
};

class ComputePipeline {
public:
    explicit ComputePipeline(const Device& device, vk::PipelineCache& pipeline_cache,
                             DescriptorPool& descriptor_pool,
                             RuntimeTextureSets& runtime_texture_sets,
                             GuestDescriptorQueue& guest_descriptor_queue,
                             NativePipelineBuildQueue* thread_worker,
                             PipelineStatistics* pipeline_statistics,
                             VideoCore::ShaderNotify* shader_notify, const Shader::Info& info,
                             vk::ShaderModule spv_module, StagingBufferPool& staging_pool);

    ComputePipeline& operator=(ComputePipeline&&) noexcept = delete;
    ComputePipeline(ComputePipeline&&) noexcept = delete;

    ComputePipeline& operator=(const ComputePipeline&) = delete;
    ComputePipeline(const ComputePipeline&) = delete;

    [[nodiscard]] ComputePipeline* Configure(const VideoCommon::IR::ComputeCommand& qmd,
                                             Tegra::MemoryManager& gpu_memory,
                                             Scheduler& scheduler, BufferCache& buffer_cache,
                                             TextureCache& texture_cache,
                                             ComputeDispatchAccesses& out_accesses);
    void FinishRuntimeImageWrites(Scheduler& scheduler, TextureCache& texture_cache);

    using NumericVariantBuilder =
        std::function<std::unique_ptr<ComputePipeline>(const VideoCommon::IR::ComputeCommand&)>;

    [[nodiscard]] bool HasNumericTypeBindings() const noexcept {
        return numeric_variants != nullptr;
    }

    void SetNumericVariantBuilder(NumericVariantBuilder builder) {
        if (numeric_variants) {
            numeric_variants->builder = std::move(builder);
        }
    }

    void MarkNumericVariant() noexcept {
        if (numeric_variants) {
            numeric_variants->is_variant = true;
        }
    }

    /// Set once the recipe recorder has seen this pipeline's key in this session.
    bool recipe_recorded{};

    [[nodiscard]] bool IsBuilt() const noexcept {
        return is_built.load(std::memory_order::acquire);
    }

    /// Returns true when the host rejected the pipeline. Only valid once the build has finished.
    [[nodiscard]] bool HasBuildFailed() const noexcept {
        return build_failed.load(std::memory_order::relaxed);
    }

private:
    [[nodiscard]] ComputePipeline* ConfigureSelf(const VideoCommon::IR::ComputeCommand& qmd,
                                                 Tegra::MemoryManager& gpu_memory,
                                                 Scheduler& scheduler, BufferCache& buffer_cache,
                                                 TextureCache& texture_cache,
                                                 ComputeDispatchAccesses& out_accesses,
                                                 bool reject_on_mismatch);
    void UpdateRuntimeTextureTable(TextureCache& texture_cache,
                                   const VideoCommon::RuntimeTextureTable& table);

    const Device& device;
    vk::PipelineCache& pipeline_cache;
    GuestDescriptorQueue& guest_descriptor_queue;
    CompactStageInfo info;
    std::unique_ptr<Shader::Info> build_info;
    StagingBufferPool& staging_pool;
    StagingBufferRef runtime_image_write_mask{};
    std::vector<VideoCommon::ImageViewId> runtime_image_views;
    bool has_runtime_image_candidates{};
    bool needs_exact_image_writes{};

    uint32_t num_textures{};
    uint32_t num_combined_samplers{};
    uint32_t num_image_elements{};
    size_t num_descriptor_entries{};

    std::unique_ptr<DrawDescriptorCache<VideoCommon::SamplerId>> sampler_lookup;

    VideoCommon::ComputeUniformBufferSizes uniform_buffer_sizes{};

    vk::ShaderModule spv_module;
    vk::DescriptorSetLayout descriptor_set_layout;
    DescriptorAllocator descriptor_allocator;
    vk::PipelineLayout pipeline_layout;
    vk::DescriptorUpdateTemplate descriptor_update_template;
    vk::Pipeline pipeline;

    /// Set 1: the TIC/TSC tables indexed by direct textures and runtime samplers
    vk::DescriptorSetLayout texture_table_set_layout;
    DescriptorAllocator texture_table_allocator;
    std::vector<VkDescriptorSetLayoutBinding> texture_table_bindings;
    std::shared_ptr<const std::vector<VkDescriptorImageInfo>> texture_table_data;
    uint64_t texture_table_version{};
    /// Entries of the direct texture descriptors, and the largest one
    uint32_t num_direct_textures{};
    uint32_t max_direct_textures{};
    /// Version of the texture cache table the set 1 data was built from
    uint64_t runtime_table_version{};
    /// Rescaling flag of each direct texture descriptor
    std::vector<uint8_t> runtime_table_scales;
    /// Set 1 shared with the pipelines that declare the same tables, when there is one
    RuntimeTextureSet* runtime_texture_set{};
    // Only used by the worker thread
    VkDescriptorSet texture_table_set{};
    size_t texture_table_set_index{};
    uint64_t texture_table_set_version{};

    std::condition_variable build_condvar;
    std::mutex build_mutex;
    std::atomic_bool is_built{false};
    std::atomic_bool build_failed{false};
    NativePipelineBuildQueue* build_queue{};
    NativePipelineBuildQueue::Handle queued_build;

    struct NumericVariants : NumericTypeVariantCache<ComputePipeline> {
        NumericVariantBuilder builder;
    };
    std::unique_ptr<NumericVariants> numeric_variants;
};
} // namespace Vulkan
