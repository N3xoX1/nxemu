// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/shader_profile_runtime.h"
#include <algorithm>
#include "yuzu_video_core/shader_profile_metrics.h"
#include <cstring>
#include <exception>
#include <vector>

#include "yuzu_video_core/renderer_vulkan/pipeline_helper.h"
#include "yuzu_video_core/renderer_vulkan/pipeline_statistics.h"
#include "yuzu_video_core/renderer_vulkan/vk_buffer_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/shader_notify.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {
namespace Timing = VideoCommon::ShaderProfile::Timing;
using Shader::ImageBufferDescriptor;
using Shader::Backend::SPIRV::RESCALING_LAYOUT_WORDS_OFFSET;
using Tegra::Texture::TexturePair;

ComputePipeline::ComputePipeline(const Device& device_, vk::PipelineCache& pipeline_cache_,
                                 DescriptorPool& descriptor_pool,
                                 RuntimeTextureSets& runtime_texture_sets,
                                 GuestDescriptorQueue& guest_descriptor_queue_,
                                 NativePipelineBuildQueue* thread_worker,
                                 PipelineStatistics* pipeline_statistics,
                                 VideoCore::ShaderNotify* shader_notify, const Shader::Info& info_,
                                 vk::ShaderModule spv_module_, StagingBufferPool& staging_pool_)
    : device{device_},
      pipeline_cache(pipeline_cache_), guest_descriptor_queue{guest_descriptor_queue_}, info{info_},
      build_info{std::make_unique<Shader::Info>(info_)}, staging_pool{staging_pool_},
      spv_module(std::move(spv_module_)) {
    num_descriptor_entries = NumDescriptorUpdateEntries(device, *build_info);
    num_textures = Shader::NumDescriptors(info.texture_descriptors);
    num_combined_samplers = NumCombinedSamplers(info);
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        if (desc.is_direct) {
            num_direct_textures += desc.count;
            max_direct_textures = std::max(max_direct_textures, desc.count);
        }
    }
    // Compute has no texture arrays in set 1, and runtime samplers come with direct textures
    ASSERT(num_combined_samplers + num_direct_textures == num_textures);
    ASSERT(info.runtime_sampler_count == 0 || num_direct_textures != 0);
    // Direct texture entries come from the texture cache table, not from the view list
    num_image_elements = num_textures - num_direct_textures +
                         Shader::NumDescriptors(info.texture_buffer_descriptors) +
                         Shader::NumDescriptors(info.image_buffer_descriptors) +
                         Shader::NumDescriptors(info.image_descriptors);
    {
        boost::container::small_vector<NumericTypeBinding, 4> bindings;
        uint32_t view_index{};
        CollectNumericTypeBindings(info, true, view_index, bindings);
        ASSERT(view_index == num_image_elements);
        if (!bindings.empty()) {
            numeric_variants = std::make_unique<NumericVariants>();
            numeric_variants->bindings = std::move(bindings);
        }
    }
    if (num_direct_textures != 0) {
        // Pipelines that declare the tables the same way share one set
        std::vector<RuntimeTextureSet::Binding> bindings;
        AddRuntimeTextureBindings(bindings, *build_info, VK_SHADER_STAGE_COMPUTE_BIT);
        runtime_texture_set = runtime_texture_sets.Get(std::move(bindings));
    }
    if (shader_notify) {
        shader_notify->MarkShaderBuilding();
    }
    std::copy_n(build_info->constant_buffer_used_sizes.begin(), uniform_buffer_sizes.size(),
                uniform_buffer_sizes.begin());

    auto func{[this, &descriptor_pool, shader_notify, pipeline_statistics, runtime_event=VideoCommon::ShaderProfile::Runtime::current] {
        VideoCommon::ShaderProfile::Runtime::Span runtime_timer(runtime_event,VideoCommon::ShaderProfile::Runtime::Work::Native);
        try {
            const Shader::Info& stage_info{*build_info};
            DescriptorLayoutBuilder builder{device};
            builder.Add(stage_info, VK_SHADER_STAGE_COMPUTE_BIT);

            descriptor_set_layout = builder.CreateDescriptorSetLayout(false);
            if (builder.HasTextureTable() && !runtime_texture_set) {
                const std::span<const VkDescriptorSetLayoutBinding> table_bindings{builder.TextureTableBindings()};
                texture_table_bindings.assign(table_bindings.begin(), table_bindings.end());
                DescriptorBankInfo bank{};
                for (const VkDescriptorSetLayoutBinding& binding : table_bindings) {
                    switch (binding.descriptorType) {
                    case VK_DESCRIPTOR_TYPE_SAMPLER:
                        bank.samplers += binding.descriptorCount;
                        break;
                    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
                        bank.textures += binding.descriptorCount;
                        break;
                    default:
                        bank.sampled_images += binding.descriptorCount;
                        break;
                    }
                }
                bank.score = static_cast<int32_t>(bank.textures + bank.sampled_images + bank.samplers);
                texture_table_set_layout = builder.CreateTextureTableSetLayout();
                texture_table_allocator =
                    descriptor_pool.Allocator(*texture_table_set_layout, bank);
            }
            pipeline_layout = builder.CreatePipelineLayout(
                *descriptor_set_layout,
                runtime_texture_set ? runtime_texture_set->Layout() : *texture_table_set_layout);
            descriptor_update_template =
                builder.CreateTemplate(*descriptor_set_layout, *pipeline_layout, false);
            descriptor_allocator = descriptor_pool.Allocator(*descriptor_set_layout, stage_info);
            const VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT subgroup_size_ci{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT,
                .pNext = nullptr,
                .requiredSubgroupSize = GuestWarpSize,
            };
            VkPipelineCreateFlags flags{};
            if (device.IsKhrPipelineExecutablePropertiesEnabled()) {
                flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
            }
            pipeline = Timing::Measure(Timing::current, Timing::Phase::NativeCompute, [&] { return device.GetLogical().CreateComputePipeline(
                {
                    .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = flags,
                    .stage{
                        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                        .pNext =
                            device.CanRequestComputeSubgroupSize() ? &subgroup_size_ci : nullptr,
                        .flags = 0,
                        .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                        .module = *spv_module,
                        .pName = "main",
                        .pSpecializationInfo = nullptr,
                    },
                    .layout = *pipeline_layout,
                    .basePipelineHandle = 0,
                    .basePipelineIndex = 0,
                },
                *pipeline_cache); });

            if (pipeline_statistics) {
                pipeline_statistics->Collect(*pipeline);
            }
        } catch (const std::exception& exception) {
            LOG_ERROR(Render_Vulkan, "Compute pipeline build failed: {}", exception.what());
            build_failed = true;
        }
        // The module and full compile-time Shader::Info are not required after
        // vkCreateComputePipelines returns. Release them on both success and failure.
        spv_module.reset();
        build_info.reset();
        VideoCommon::ShaderProfile::Runtime::NativeResult(runtime_event,!build_failed);
        std::scoped_lock lock{build_mutex};
        is_built = true;
        build_condvar.notify_one();
        if (shader_notify) {
            shader_notify->MarkShaderComplete();
        }
    }};
    if (thread_worker) {
        build_queue = thread_worker;
        queued_build = thread_worker->QueueWork(std::move(func));
    } else {
        func();
    }
}

static_assert(Shader::Backend::SPIRV::MAX_WRITE_TRACK_SLOTS ==
              BufferCache::MAX_WRITE_TRACK_SLOTS);
static_assert(Shader::Backend::SPIRV::WRITE_TRACK_PAGE_BITS == BufferCache::WRITE_TRACK_PAGE_BITS);

ComputePipeline* ComputePipeline::Configure(const VideoCommon::IR::ComputeCommand& qmd,
                                            Tegra::MemoryManager& gpu_memory, Scheduler& scheduler,
                                            BufferCache& buffer_cache, TextureCache& texture_cache,
                                            ComputeDispatchAccesses& out_accesses) {
    if (numeric_variants && numeric_variants->active) [[unlikely]] {
        ComputePipeline* const active = numeric_variants->active;
        if (ComputePipeline* const result = active->ConfigureSelf(
                qmd, gpu_memory, scheduler, buffer_cache, texture_cache, out_accesses, true)) {
            return result;
        }
        numeric_variants->active = nullptr;
    }
    return ConfigureSelf(qmd, gpu_memory, scheduler, buffer_cache, texture_cache, out_accesses,
                         false);
}

ComputePipeline* ComputePipeline::ConfigureSelf(const VideoCommon::IR::ComputeCommand& qmd,
                                                Tegra::MemoryManager& gpu_memory,
                                                Scheduler& scheduler, BufferCache& buffer_cache,
                                                TextureCache& texture_cache,
                                                ComputeDispatchAccesses& out_accesses,
                                                bool reject_on_mismatch) {
    out_accesses.Reset();

    buffer_cache.SetComputeUniformBufferState(info.constant_buffer_mask, &uniform_buffer_sizes);
    buffer_cache.UnbindComputeStorageBuffers();
    size_t ssbo_index{};
    for (const Shader::StorageBufferDescriptor& desc : info.storage_buffers_descriptors) {
        ASSERT(desc.count == 1);
        buffer_cache.BindComputeStorageBuffer(qmd, ssbo_index, desc.cbuf_index, desc.cbuf_offset,
                                              desc.is_written, desc.untracked_writes_only,
                                              desc.indirect_offset);
        ++ssbo_index;
    }

    texture_cache.SynchronizeComputeDescriptors(qmd);

    thread_local std::vector<VideoCommon::ImageViewInOut> scratch_views;
    thread_local std::vector<VideoCommon::SamplerId> scratch_samplers;
    scratch_views.resize(num_image_elements);
    scratch_samplers.resize(num_combined_samplers);
    std::vector<VideoCommon::ImageViewInOut>& views = scratch_views;
    std::vector<VideoCommon::SamplerId>& samplers = scratch_samplers;
    size_t view_index{};
    size_t sampler_index{};
    if (num_textures > 64) {
        if (!sampler_lookup) {
            sampler_lookup = std::make_unique<DrawDescriptorCache<VideoCommon::SamplerId>>();
        }
        sampler_lookup->Reset();
    }
    const bool memoize_samplers = sampler_lookup && sampler_lookup->Enabled();
    const auto lookup_sampler = [&](uint32_t index) {
        return texture_cache.GetComputeSamplerId(index);
    };

    DescriptorCbufReader<8> cbuf_reader;
    const auto bind_cbuf = [&](uint32_t bank, uint32_t count) {
        if (!qmd.Enabled(bank)) [[unlikely]] {
            return cbuf_reader.Bind(gpu_memory, 0, 0, 0, 0);
        }
        return cbuf_reader.Bind(gpu_memory, bank, qmd.constant_buffer_addresses[bank],
                                qmd.constant_buffer_sizes[bank], count);
    };
    const bool via_header_index{qmd.linked_samplers};
    const auto prepare_handle{[&](const auto& desc) {
        ASSERT(qmd.Enabled(desc.cbuf_index));
        const DescriptorCbufReader<8>::BoundBuffer<Tegra::MemoryManager> primary = bind_cbuf(desc.cbuf_index, desc.count);
        uint32_t uniform_offset{};
        bool invalid_uniform_index{};
        if constexpr (requires { desc.has_index_cbuf; }) {
            if (desc.has_index_cbuf) {
                ASSERT(qmd.Enabled(desc.index_cbuf_index));
                const DescriptorCbufReader<8>::BoundBuffer<Tegra::MemoryManager> index_buffer = bind_cbuf(desc.index_cbuf_index, 1);
                invalid_uniform_index = index_buffer.size < sizeof(uint32_t) ||
                    desc.index_cbuf_offset > index_buffer.size - sizeof(uint32_t);
                if (!invalid_uniform_index) {
                    uniform_offset = index_buffer.Read(desc.index_cbuf_offset) << desc.index_shift;
                }
            }
        }
        DescriptorCbufReader<8>::BoundBuffer<Tegra::MemoryManager> secondary = primary;
        bool has_secondary{};
        uint32_t secondary_offset{};
        if constexpr (requires { desc.has_secondary; }) {
            if (desc.has_secondary) {
                ASSERT(qmd.Enabled(desc.secondary_cbuf_index));
                secondary = bind_cbuf(desc.secondary_cbuf_index, desc.count);
                has_secondary = true;
                secondary_offset = desc.secondary_cbuf_offset;
            }
        }
        uint32_t extra_or{};
        if constexpr (requires { desc.extra_terms; }) {
            if (!desc.extra_terms.empty()) [[unlikely]] {
                for (const Shader::TextureHandleTerm& term : desc.extra_terms) {
                    ASSERT(qmd.Enabled(term.cbuf_index));
                    const uint32_t word = bind_cbuf(term.cbuf_index, 1).Read(term.cbuf_offset);
                    extra_or |= (word << term.shift_left) & term.mask;
                }
            }
        }
        return [=](uint32_t index) {
            const uint32_t delta = index * desc.stride;
            const uint32_t offset = desc.cbuf_offset + delta + uniform_offset;
            if constexpr (requires { desc.has_index_cbuf; }) {
                if (desc.has_index_cbuf &&
                    (invalid_uniform_index || primary.size < sizeof(uint32_t) ||
                     offset > primary.size - sizeof(uint32_t))) {
                    return TexturePair(0, via_header_index);
                }
            }
            const uint32_t raw = primary.Read(offset);
            return TexturePair(Tegra::Texture::ComposeTextureHandle(
                                   desc, raw, has_secondary ? secondary.Read(secondary_offset) : 0,
                                   extra_or),
                               via_header_index);
        };
    }};
    const auto add_image{[&](const auto& desc, bool blacklist) {
        if constexpr (requires { desc.is_direct; }) {
            if (desc.is_direct) {
                for (uint32_t index = 0; index < desc.count; ++index) {
                    views[view_index++] = {
                        .index = texture_cache.IsCompute3DImage(index, desc.is_integer, desc.is_signed)
                                     ? index : UINT32_MAX,
                        .blacklist = blacklist,
                        .id = {},
                    };
                }
                return;
            }
        }
        const auto read_handle = prepare_handle(desc);
        for (uint32_t index = 0; index < desc.count; ++index) {
            const std::pair<uint32_t, uint32_t> handle{read_handle(index)};
            views[view_index++] = {
                .index = handle.first,
                .blacklist = blacklist,
                .id = {},
            };
        }
    }};
    for (const Shader::TextureBufferDescriptor& desc : info.texture_buffer_descriptors) {
        if (desc.sources.empty())
            add_image(desc, false);
        else
            for (const Shader::TextureHandleSource & source : desc.sources)
                add_image(source, false);
    }
    for (const Shader::ImageBufferDescriptor& desc : info.image_buffer_descriptors) {
        add_image(desc, false);
    }
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        if (desc.is_direct) {
            // The shader indexes the texture table itself. It comes from the texture cache.
            continue;
        }
        const auto add_texture = [&](const auto & source) {
            const auto read_handle = prepare_handle(source);
            for (uint32_t index = 0; index < source.count; ++index)
            {
                const std::pair<uint32_t, uint32_t> handle{read_handle(index)};
                views[view_index++] = {.index = handle.first, .depth_compare = desc.is_depth};

                const VideoCommon::SamplerId sampler = memoize_samplers
                                                           ? sampler_lookup->Get(handle.second, lookup_sampler)
                                                           : lookup_sampler(handle.second);
                samplers[sampler_index++] = sampler;
            }
        };
        if (desc.sources.empty())
            add_texture(desc);
        else
            for (const Shader::TextureHandleSource & source : desc.sources)
                add_texture(source);
    }
    for (const Shader::ImageDescriptor & desc : info.image_descriptors)
    {
        add_image(desc, desc.is_written);
    }
    ASSERT(view_index == views.size());
    ASSERT(sampler_index == samplers.size());
    texture_cache.FillComputeImageViews(std::span(views.data(), views.size()));
    if (num_direct_textures != 0) {
        for (;;) {
            const uint64_t view_epoch = texture_cache.ImageViewEpoch();
            const VideoCommon::RuntimeTextureTable& table = texture_cache.PrepareComputeTextureTable(
                qmd, max_direct_textures, info.runtime_sampler_count);
            if (views.empty() || view_epoch == texture_cache.ImageViewEpoch()) {
                UpdateRuntimeTextureTable(texture_cache, table);
                break;
            }
            // Resolving a table entry can replace a view used by a regular binding
            texture_cache.FillComputeImageViews(std::span(views.data(), views.size()));
        }
    }
    if (numeric_variants) [[unlikely]] {
        const auto type_at = [&](uint32_t idx, Shader::TextureNumericType expected) noexcept {
            const VideoCommon::ImageViewId id = views[idx].id;
            if (id == VideoCommon::NULL_IMAGE_VIEW_ID) {
                return expected;
            }
            return PixelFormatNumericType(texture_cache.GetImageView(id).format);
        };
        if (!numeric_variants->Matches(type_at)) {
            if (reject_on_mismatch) {
                return nullptr;
            }
            if (!numeric_variants->is_variant && numeric_variants->builder) {
                ComputePipeline* const variant = numeric_variants->FindOrBuild(
                    type_at, [&] { return numeric_variants->builder(qmd); });
                if (!variant || variant->HasBuildFailed()) {
                    return nullptr;
                }
                // A variant built from newer handles is not the one to try first
                const bool matches =
                    !variant->numeric_variants || variant->numeric_variants->Matches(type_at);
                numeric_variants->active = matches ? variant : nullptr;
                return variant->ConfigureSelf(qmd, gpu_memory, scheduler, buffer_cache,
                                              texture_cache, out_accesses, false);
            }
        }
    }

    guest_descriptor_queue.Acquire(num_descriptor_entries);
    buffer_cache.UnbindComputeTextureBuffers();
    size_t index{};
    const auto add_buffer{[&](const auto& desc) {
        constexpr bool is_image = std::is_same_v<decltype(desc), const ImageBufferDescriptor&>;
        for (uint32_t i = 0; i < desc.count; ++i) {
            ImageView& image_view = texture_cache.GetImageView(views[index].id);
            VideoCore::Surface::PixelFormat format{image_view.format};
            bool is_written{false};
            if constexpr (is_image) {
                is_written = desc.is_written;
                if (desc.is_integer) {
                    format = VideoCore::Surface::UnsignedFormat32(format);
                }
            }
            buffer_cache.BindComputeTextureBuffer(index, image_view.GpuAddr(),
                                                  image_view.BufferSize(), format, is_written);
            ++index;
        }
    }};
    std::ranges::for_each(info.texture_buffer_descriptors, add_buffer);
    std::ranges::for_each(info.image_buffer_descriptors, add_buffer);

    buffer_cache.UpdateComputeBuffers(qmd);
    buffer_cache.SetComputeWriteTracking(info.write_tracking_slots);
    buffer_cache.BindHostComputeBuffers(qmd);
    if (buffer_cache.DependenciesEnabled()) [[unlikely]] {
        texture_cache.RecordComputeImageAccesses(
            std::span<const VideoCommon::ImageViewInOut>(views.data(), views.size()),
            num_direct_textures != 0);
    }
    out_accesses.dynamic_image_reads = num_direct_textures != 0;
    out_accesses.untracked = info.runtime_image_write_mask_words != 0;
    buffer_cache.ForEachBoundComputeBuffer(
        out_accesses.untracked,
        [&out_accesses](VkBuffer buf, uint64_t off, uint64_t sz, DAddr da, uint32_t dsz, bool is_w) {
            out_accesses.PushBuffer(buf, off, sz, da, dsz, is_w);
        });
    // The write tracking bitmap is left out: shaders only set its bits with atomics, in any order,
    // and its readback starts with a full barrier.
    for (const VideoCommon::ImageViewInOut& vw : views) {
        if (vw.id != VideoCommon::NULL_IMAGE_VIEW_ID) {
            const ImageView& iv = texture_cache.GetImageView(vw.id);
            out_accesses.PushImage(iv.ImageHandle(), iv.image_id.index, vw.blacklist);
        }
    }
    std::array<uint32_t, Shader::Backend::SPIRV::MAX_WRITE_TRACK_SLOTS * 2> write_tracking{};
    const std::span<const uint32_t> tracking_words = buffer_cache.ComputeWriteTracking();
    std::ranges::copy(tracking_words, write_tracking.begin());

    RescalingPushConstant rescaling;
    const VideoCommon::SamplerId* samplers_it{samplers.data()};
    const VideoCommon::ImageViewInOut* views_it{views.data()};
    // Set 1 was already built from the texture cache table
    std::span<const uint8_t> cached_table_scales{runtime_table_scales};
    texture_cache.SetComputeBinding(true);
    PushImageDescriptors(texture_cache, guest_descriptor_queue, info, rescaling, samplers_it,
                         views_it, nullptr,
                         num_direct_textures != 0 ? &cached_table_scales : nullptr);
    texture_cache.SetComputeBinding(false);
    if (info.runtime_image_write_mask_words != 0) {
        const uint32_t mask_bytes = info.runtime_image_write_mask_words * sizeof(uint32_t);
        runtime_image_write_mask = staging_pool.Request(mask_bytes, MemoryUsage::Download);
        guest_descriptor_queue.AddBuffer(runtime_image_write_mask.buffer,
                                         runtime_image_write_mask.offset, mask_bytes);
        runtime_image_views.assign(info.runtime_image_write_mask_words * 32U,
                                   VideoCommon::NULL_IMAGE_VIEW_ID);
        has_runtime_image_candidates = false;
        needs_exact_image_writes = false;
        size_t image_index = num_textures - num_direct_textures +
                             Shader::NumDescriptors(info.texture_buffer_descriptors) +
                             Shader::NumDescriptors(info.image_buffer_descriptors);
        for (const Shader::ImageDescriptor& desc : info.image_descriptors) {
            for (uint32_t handle = 0; handle < desc.count; ++handle) {
                const VideoCommon::ImageViewId id = views[image_index++].id;
                if (desc.is_direct && id != VideoCommon::NULL_IMAGE_VIEW_ID) {
                    runtime_image_views[handle] = id;
                    has_runtime_image_candidates = true;
                    const VideoCommon::ImageId image_id = texture_cache.GetImageView(id).image_id;
                    needs_exact_image_writes |= texture_cache.NeedsExactWrites(image_id);
                }
            }
        }
    }
    if (info.write_tracking_slots != 0) {
        guest_descriptor_queue.AddBuffer(buffer_cache.WriteTrackBitmap(), 0,
                                         Shader::Backend::SPIRV::WRITE_TRACK_WORDS * sizeof(uint32_t));
    }
    // Without a bound image the stores are discarded by null descriptors, and the mask
    // cannot mark anything. Only clear and read back the mask when at least one candidate
    // image shares its guest memory or is always read back, which needs the exact images written.
    if (needs_exact_image_writes) {
        const uint32_t mask_bytes = info.runtime_image_write_mask_words * sizeof(uint32_t);
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([mask = runtime_image_write_mask, mask_bytes](vk::CommandBuffer cmdbuf) {
            cmdbuf.FillBuffer(mask.buffer, mask.offset, mask_bytes, 0U);
            const VkBufferMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = mask.buffer, .offset = mask.offset, .size = mask_bytes,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, barrier);
        });
    }

    if (!is_built.load(std::memory_order::relaxed)) {
        // Wait for the pipeline to be built
        scheduler.RecordNonExecuting([this](vk::CommandBuffer) {
            if (build_queue) {
                build_queue->RunNow(queued_build);
            }
            std::unique_lock lock{build_mutex};
            build_condvar.wait(lock, [this] { return is_built.load(std::memory_order::relaxed); });
        });
    }
    const void* const descriptor_data{guest_descriptor_queue.UpdateData()};
    const bool is_rescaling = !info.texture_descriptors.empty() || !info.image_descriptors.empty();
    const uint32_t tracking_bytes = static_cast<uint32_t>(tracking_words.size_bytes());
    const uint64_t descriptor_tick{scheduler.CurrentTick()};
    scheduler.RecordNonExecuting([this, descriptor_data, is_rescaling, rescaling_data = rescaling.Data(),
                      write_tracking, tracking_bytes, descriptor_tick,
                      table_data = texture_table_data,
                      table_version = texture_table_version](vk::CommandBuffer cmdbuf) {
        if (build_failed) {
            return;
        }
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
        if (!descriptor_set_layout) {
            return;
        }
        if (is_rescaling) {
            cmdbuf.PushConstants(*pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                                 RESCALING_LAYOUT_WORDS_OFFSET, sizeof(rescaling_data),
                                 rescaling_data.data());
        }
        if (tracking_bytes != 0) {
            cmdbuf.PushConstants(*pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                                 Shader::Backend::SPIRV::WRITE_TRACK_OFFSET, tracking_bytes,
                                 write_tracking.data());
        }
        const VkDescriptorSet descriptor_set{descriptor_allocator.Commit()};
        const vk::Device& dev{device.GetLogical()};
        dev.UpdateDescriptorSet(descriptor_set, *descriptor_update_template, descriptor_data);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline_layout, 0,
                                  descriptor_set, nullptr);
        if (runtime_texture_set) {
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline_layout, 1,
                                      runtime_texture_set->Commit(descriptor_tick), nullptr);
        } else if (table_data) {
            if (texture_table_set_version != table_version) {
                texture_table_set = texture_table_allocator.Commit(texture_table_set_index);
                boost::container::small_vector<VkWriteDescriptorSet, 4> writes;
                const VkDescriptorImageInfo* entries{table_data->data()};
                for (const VkDescriptorSetLayoutBinding& binding : texture_table_bindings) {
                    writes.push_back({
                        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                        .pNext = nullptr,
                        .dstSet = texture_table_set,
                        .dstBinding = binding.binding,
                        .dstArrayElement = 0,
                        .descriptorCount = binding.descriptorCount,
                        .descriptorType = binding.descriptorType,
                        .pImageInfo = entries,
                        .pBufferInfo = nullptr,
                        .pTexelBufferView = nullptr,
                    });
                    entries += binding.descriptorCount;
                }
                dev.UpdateDescriptorSets(writes, {});
                texture_table_set_version = table_version;
            }
            // The set is reused while its entries stay the same
            texture_table_allocator.MarkUsed(texture_table_set_index, descriptor_tick);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline_layout, 1,
                                      texture_table_set, nullptr);
        }
    });
    return this;
}

void ComputePipeline::UpdateRuntimeTextureTable(TextureCache& texture_cache,
                                                const VideoCommon::RuntimeTextureTable& table) {
    if (runtime_texture_set) {
        if (runtime_table_version == table.version && !runtime_table_scales.empty()) {
            return;
        }
        runtime_texture_set->Update(texture_cache, table);
        const std::span<const uint8_t> scales = runtime_texture_set->Scales();
        runtime_table_scales.assign(scales.begin(), scales.end());
        runtime_table_version = table.version;
        return;
    }
    if (texture_table_data && runtime_table_version == table.version) {
        return;
    }
    std::shared_ptr<std::vector<VkDescriptorImageInfo>> entries = std::make_shared<std::vector<VkDescriptorImageInfo>>();
    entries->reserve(num_direct_textures + static_cast<size_t>(info.runtime_sampler_count));
    runtime_table_scales.clear();
    ImageView& null_view = texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID);
    // Same layout as the shader: direct textures in order, then the runtime samplers
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        if (!desc.is_direct) {
            continue;
        }
        const size_t start = entries->size();
        entries->resize(start + desc.count, VkDescriptorImageInfo{
                                                .imageView = null_view.Handle(desc.type),
                                                .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                            });
        bool is_rescaled = false;
        for (const auto& [index, id, serial] : table.images) {
            if (index >= desc.count) {
                break;
            }
            const ImageView& view = texture_cache.GetImageView(id);
            const VkImageView handle = view.Handle(desc.type);
            // Entries that the image type of the shader cannot view keep the null view
            if (handle != VK_NULL_HANDLE &&
                !VideoCore::Surface::IsPixelFormatInteger(view.format)) {
                (*entries)[start + index].imageView = handle;
                is_rescaled |= texture_cache.IsRescaling(view);
            }
        }
        runtime_table_scales.push_back(is_rescaled);
    }
    for (uint32_t index = 0; index < info.runtime_sampler_count; ++index) {
        const VideoCommon::SamplerId id = index < table.samplers.size() ? table.samplers[index]
                                                      : VideoCommon::NULL_SAMPLER_ID;
        const Sampler& sampler = texture_cache.GetSampler(id);
        // The sampled image is unknown here, so the guest anisotropy is kept as is
        entries->push_back({
            .sampler = sampler.HasAddedAnisotropy() ? sampler.HandleWithDefaultAnisotropy()
                                                    : sampler.Handle(),
            .imageLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        });
    }
    texture_table_data = std::move(entries);
    runtime_table_version = table.version;
    ++texture_table_version;
}

void ComputePipeline::FinishRuntimeImageWrites(Scheduler& scheduler, TextureCache& texture_cache) {
    // No bound image can have been written, so there is nothing to wait for
    if (info.runtime_image_write_mask_words == 0 || !has_runtime_image_candidates) {
        return;
    }
    if (!needs_exact_image_writes) {
        texture_cache.SetComputeBinding(true);
        for (const VideoCommon::ImageViewId id : runtime_image_views) {
            if (id != VideoCommon::NULL_IMAGE_VIEW_ID) {
                texture_cache.MarkModification(texture_cache.GetImageView(id).image_id);
            }
        }
        texture_cache.SetComputeBinding(false);
        return;
    }
    scheduler.Record([mask = runtime_image_write_mask,
                      bytes = info.runtime_image_write_mask_words * sizeof(uint32_t)](vk::CommandBuffer cmdbuf) {
        const VkBufferMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = mask.buffer, .offset = mask.offset, .size = bytes,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_HOST_BIT, 0, barrier);
    });
    // Images that share guest memory must see precisely the images written before their next use.
    // This bounded readback is only needed by shaders with untrackable runtime handles.
    scheduler.Finish();
    for (uint32_t word = 0; word < info.runtime_image_write_mask_words; ++word) {
        uint32_t bits;
        std::memcpy(&bits, runtime_image_write_mask.mapped_span.data() + word * sizeof(uint32_t), sizeof(bits));
        for (uint32_t bit = 0; bit < 32; ++bit) {
            if ((bits & (1U << bit)) == 0) continue;
            const VideoCommon::ImageViewId id = runtime_image_views[word * 32U + bit];
            if (id == VideoCommon::NULL_IMAGE_VIEW_ID) continue;
            texture_cache.SetComputeBinding(true);
            texture_cache.MarkModification(texture_cache.GetImageView(id).image_id);
            texture_cache.SetComputeBinding(false);
        }
    }
}
} // namespace Vulkan
