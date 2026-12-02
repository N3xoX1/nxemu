// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "yuzu_common/common_types.h"
#include "yuzu_video_core/deferred_compute_tracker.h"
#include "yuzu_video_core/renderer_vulkan/native_pipeline_build_queue.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/renderer_vulkan/descriptor_lookup.h"
#include "yuzu_video_core/renderer_vulkan/vk_buffer_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/textures/texture.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCore {
class ShaderNotify;
}

namespace Vulkan {
class Device;
class PipelineStatistics;
class Scheduler;

class ComputePipeline;

struct DeferredComputePayload {
    struct ResolvedSSBO {
        DAddr device_addr{};
        u32 size{};
        bool is_written{};
        bool untracked_writes_only{};
    };
    struct ResolvedTexelBuffer {
        DAddr device_addr{};
        u32 size{};
        VideoCore::Surface::PixelFormat format{};
    };
    struct ResolvedTexture {
        bool valid_tic{};
        Tegra::Texture::TICEntry tic{};
        bool valid_tsc{};
        Tegra::Texture::TSCEntry tsc{};
    };

    ComputePipeline* pipeline{};
    std::array<u32, 3> grid_dim{};
    std::vector<std::vector<u8>> ubo_snapshots;
    std::vector<ResolvedSSBO> ssbos;
    std::vector<ResolvedTexelBuffer> texel_buffers;
    std::vector<ResolvedTexture> textures;
};

struct ComputeSyncHazardRanges {
    bool flush_all{};
    std::vector<VideoCommon::DeferredRange> device_reads;
    std::vector<VideoCommon::DeferredRange> device_writes;
    std::vector<VideoCommon::DeferredRange> gpu_reads;
    std::vector<VideoCommon::DeferredRange> gpu_writes;
};

class ComputePipeline {
public:
    explicit ComputePipeline(const Device& device, vk::PipelineCache& pipeline_cache,
                             DescriptorPool& descriptor_pool,
                             GuestDescriptorQueue& guest_descriptor_queue,
                             NativePipelineBuildQueue* thread_worker,
                             PipelineStatistics* pipeline_statistics,
                             VideoCore::ShaderNotify* shader_notify, const Shader::Info& info,
                             vk::ShaderModule spv_module, StagingBufferPool& staging_pool);

    ComputePipeline& operator=(ComputePipeline&&) noexcept = delete;
    ComputePipeline(ComputePipeline&&) noexcept = delete;

    ComputePipeline& operator=(const ComputePipeline&) = delete;
    ComputePipeline(const ComputePipeline&) = delete;

    void Configure(Tegra::Engines::KeplerCompute& kepler_compute, Tegra::MemoryManager& gpu_memory,
                   Scheduler& scheduler, BufferCache& buffer_cache, TextureCache& texture_cache);
    void ConfigureDeferred(const DeferredComputePayload& deferred, Scheduler& scheduler,
                           BufferCache& buffer_cache, TextureCache& texture_cache);
    bool TryPrepareDeferred(Tegra::Engines::KeplerCompute& kepler_compute,
                            Tegra::MemoryManager& gpu_memory, BufferCache& buffer_cache,
                            TextureCache& texture_cache, DeferredComputePayload& out_payload,
                            std::vector<VideoCommon::DeferredRange>& out_written,
                            std::vector<VideoCommon::DeferredRange>& out_read_only);
    void CollectSyncHazardRanges(Tegra::Engines::KeplerCompute& kepler_compute,
                                 Tegra::MemoryManager& gpu_memory, BufferCache& buffer_cache,
                                 TextureCache& texture_cache,
                                 ComputeSyncHazardRanges& out_ranges) const;
    void WaitBuilt();
    void FinishRuntimeImageWrites(Scheduler& scheduler, TextureCache& texture_cache);

    /// Set once the recipe recorder has seen this pipeline's key in this session.
    bool recipe_recorded{};

    [[nodiscard]] bool IsBuilt() const noexcept {
        return is_built.load(std::memory_order::acquire);
    }

    /// Returns true when the host rejected the pipeline. Only valid once the build has finished.
    [[nodiscard]] bool HasBuildFailed() const noexcept {
        return build_failed.load(std::memory_order::relaxed);
    }

    [[nodiscard]] bool WritesImages() const noexcept {
        return writes_images;
    }

    [[nodiscard]] bool HasRuntimeImageWrites() const noexcept {
        return info.runtime_image_write_mask_words != 0;
    }

    [[nodiscard]] bool UsesDirectTextures() const noexcept {
        return num_direct_textures != 0;
    }

private:
    void UpdateRuntimeTextureTable(TextureCache& texture_cache,
                                   const VideoCommon::RuntimeTextureTable& table);

    const Device& device;
    vk::PipelineCache& pipeline_cache;
    GuestDescriptorQueue& guest_descriptor_queue;
    CompactStageInfo info;
    std::unique_ptr<Shader::Info> build_info;
    bool writes_images{};
    StagingBufferPool& staging_pool;
    StagingBufferRef runtime_image_write_mask{};
    std::vector<VideoCommon::ImageViewId> runtime_image_views;
    bool has_runtime_image_candidates{};

    u32 num_textures{};
    u32 num_combined_samplers{};
    u32 num_image_elements{};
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
    u64 texture_table_version{};
    /// Entries of the direct texture descriptors, and the largest one
    u32 num_direct_textures{};
    u32 max_direct_textures{};
    /// Version of the texture cache table the set 1 data was built from
    u64 runtime_table_version{};
    /// Rescaling flag of each direct texture descriptor
    std::vector<u8> runtime_table_scales;
    // Only used by the worker thread
    VkDescriptorSet texture_table_set{};
    size_t texture_table_set_index{};
    u64 texture_table_set_version{};

    std::condition_variable build_condvar;
    std::mutex build_mutex;
    std::atomic_bool is_built{false};
    std::atomic_bool build_failed{false};
    NativePipelineBuildQueue* build_queue{};
    NativePipelineBuildQueue::Handle queued_build;
};
} // namespace Vulkan
