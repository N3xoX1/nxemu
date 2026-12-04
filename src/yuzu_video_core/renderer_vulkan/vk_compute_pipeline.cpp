// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/shader_profile_runtime.h"
#include <algorithm>
#include "yuzu_video_core/shader_profile_metrics.h"
#include <cstring>
#include <exception>
#include <vector>

#include "yuzu_common/alignment.h"
#include "yuzu_common/bit_util.h"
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
    for (const auto& desc : info.texture_descriptors) {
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
    if (shader_notify) {
        shader_notify->MarkShaderBuilding();
    }
    std::copy_n(build_info->constant_buffer_used_sizes.begin(), uniform_buffer_sizes.size(),
                uniform_buffer_sizes.begin());
    const auto is_written = [](const auto& desc) { return desc.is_written; };
    writes_images = std::ranges::any_of(info.image_descriptors, is_written) ||
                    std::ranges::any_of(info.image_buffer_descriptors, is_written);

    auto func{[this, &descriptor_pool, shader_notify, pipeline_statistics, runtime_event=VideoCommon::ShaderProfile::Runtime::current] {
        VideoCommon::ShaderProfile::Runtime::Span runtime_timer(runtime_event,VideoCommon::ShaderProfile::Runtime::Work::Native);
        try {
            const Shader::Info& stage_info{*build_info};
            DescriptorLayoutBuilder builder{device};
            builder.Add(stage_info, VK_SHADER_STAGE_COMPUTE_BIT);

            descriptor_set_layout = builder.CreateDescriptorSetLayout(false);
            if (builder.HasTextureTable()) {
                const auto table_bindings{builder.TextureTableBindings()};
                texture_table_bindings.assign(table_bindings.begin(), table_bindings.end());
                DescriptorBankInfo bank{};
                for (const auto& binding : table_bindings) {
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
                bank.score = static_cast<s32>(bank.textures + bank.sampled_images + bank.samplers);
                texture_table_set_layout = builder.CreateTextureTableSetLayout();
                texture_table_allocator =
                    descriptor_pool.Allocator(*texture_table_set_layout, bank);
            }
            pipeline_layout =
                builder.CreatePipelineLayout(*descriptor_set_layout, *texture_table_set_layout);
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
        is_built.store(true, std::memory_order::release);
        build_condvar.notify_all();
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

void ComputePipeline::Configure(Tegra::Engines::KeplerCompute& kepler_compute,
                                Tegra::MemoryManager& gpu_memory, Scheduler& scheduler,
                                BufferCache& buffer_cache, TextureCache& texture_cache) {
    guest_descriptor_queue.Acquire(num_descriptor_entries);

    buffer_cache.SetComputeUniformBufferState(info.constant_buffer_mask, &uniform_buffer_sizes);
    buffer_cache.UnbindComputeStorageBuffers();
    size_t ssbo_index{};
    for (const auto& desc : info.storage_buffers_descriptors) {
        ASSERT(desc.count == 1);
        buffer_cache.BindComputeStorageBuffer(ssbo_index, desc.cbuf_index, desc.cbuf_offset,
                                              desc.is_written, desc.untracked_writes_only);
        ++ssbo_index;
    }

    texture_cache.SynchronizeComputeDescriptors();

    thread_local std::vector<VideoCommon::ImageViewInOut> scratch_views;
    thread_local std::vector<VideoCommon::SamplerId> scratch_samplers;
    scratch_views.resize(num_image_elements);
    scratch_samplers.resize(num_combined_samplers);
    auto& views = scratch_views;
    auto& samplers = scratch_samplers;
    size_t view_index{};
    size_t sampler_index{};
    if (num_textures > 64) {
        if (!sampler_lookup) {
            sampler_lookup = std::make_unique<DrawDescriptorCache<VideoCommon::SamplerId>>();
        }
        sampler_lookup->Reset();
    }
    const bool memoize_samplers = sampler_lookup && sampler_lookup->Enabled();
    const auto lookup_sampler = [&](u32 index) {
        return texture_cache.GetComputeSamplerId(index);
    };

    const auto& qmd{kepler_compute.launch_description};
    const auto& cbufs{qmd.const_buffer_config};
    DescriptorCbufReader<8> cbuf_reader;
    const auto bind_cbuf = [&](u32 bank, u32 count) {
        return cbuf_reader.Bind(gpu_memory, bank, cbufs[bank].Address(), cbufs[bank].size.Value(), count);
    };
    const bool via_header_index{qmd.linked_tsc != 0};
    const auto prepare_handle{[&](const auto& desc) {
        ASSERT(((qmd.const_buffer_enable_mask >> desc.cbuf_index) & 1) != 0);
        const auto primary = bind_cbuf(desc.cbuf_index, desc.count);
        u32 uniform_offset{};
        bool invalid_uniform_index{};
        if constexpr (requires { desc.has_index_cbuf; }) {
            if (desc.has_index_cbuf) {
                ASSERT(((qmd.const_buffer_enable_mask >> desc.index_cbuf_index) & 1) != 0);
                const auto index_buffer = bind_cbuf(desc.index_cbuf_index, 1);
                invalid_uniform_index = index_buffer.size < sizeof(u32) ||
                    desc.index_cbuf_offset > index_buffer.size - sizeof(u32);
                if (!invalid_uniform_index) {
                    uniform_offset = index_buffer.Read(desc.index_cbuf_offset) << desc.index_shift;
                }
            }
        }
        auto secondary = primary;
        bool has_secondary{};
        u32 secondary_offset{};
        if constexpr (requires { desc.has_secondary; }) {
            if (desc.has_secondary) {
                ASSERT(((qmd.const_buffer_enable_mask >> desc.secondary_cbuf_index) & 1) != 0);
                secondary = bind_cbuf(desc.secondary_cbuf_index, desc.count);
                has_secondary = true;
                secondary_offset = desc.secondary_cbuf_offset;
            }
        }
        u32 extra_or{};
        if constexpr (requires { desc.extra_terms; }) {
            if (!desc.extra_terms.empty()) [[unlikely]] {
                for (const auto& term : desc.extra_terms) {
                    ASSERT(((qmd.const_buffer_enable_mask >> term.cbuf_index) & 1) != 0);
                    const u32 word = bind_cbuf(term.cbuf_index, 1).Read(term.cbuf_offset);
                    extra_or |= (word << term.shift_left) & term.mask;
                }
            }
        }
        return [=](u32 index) {
            const u32 delta = index * desc.stride;
            const u32 offset = desc.cbuf_offset + delta + uniform_offset;
            if constexpr (requires { desc.has_index_cbuf; }) {
                if (desc.has_index_cbuf &&
                    (invalid_uniform_index || primary.size < sizeof(u32) ||
                     offset > primary.size - sizeof(u32))) {
                    return TexturePair(0, via_header_index);
                }
            }
            const u32 raw = primary.Read(offset);
            return TexturePair(Tegra::Texture::ComposeTextureHandle(
                                   desc, raw, has_secondary ? secondary.Read(secondary_offset) : 0,
                                   extra_or),
                               via_header_index);
        };
    }};
    const auto add_image{[&](const auto& desc, bool blacklist) {
        if constexpr (requires { desc.is_direct; }) {
            if (desc.is_direct) {
                for (u32 index = 0; index < desc.count; ++index) {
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
        for (u32 index = 0; index < desc.count; ++index) {
            const auto handle{read_handle(index)};
            views[view_index++] = {
                .index = handle.first,
                .blacklist = blacklist,
                .id = {},
            };
        }
    }};
    for (const auto& desc : info.texture_buffer_descriptors) {
        if (desc.sources.empty())
            add_image(desc, false);
        else
            for (const auto & source : desc.sources)
                add_image(source, false);
    }
    for (const auto& desc : info.image_buffer_descriptors) {
        add_image(desc, false);
    }
    for (const auto& desc : info.texture_descriptors) {
        if (desc.is_direct) {
            // The shader indexes the texture table itself. It comes from the texture cache.
            continue;
        }
        const auto add_texture = [&](const auto & source) {
            const auto read_handle = prepare_handle(source);
            for (u32 index = 0; index < source.count; ++index)
            {
                const auto handle{read_handle(index)};
                views[view_index++] = {handle.first};

                const VideoCommon::SamplerId sampler = memoize_samplers
                                                           ? sampler_lookup->Get(handle.second, lookup_sampler)
                                                           : lookup_sampler(handle.second);
                samplers[sampler_index++] = sampler;
            }
        };
        if (desc.sources.empty())
            add_texture(desc);
        else
            for (const auto & source : desc.sources)
                add_texture(source);
    }
    for (const auto & desc : info.image_descriptors)
    {
        add_image(desc, desc.is_written);
    }
    ASSERT(view_index == views.size());
    ASSERT(sampler_index == samplers.size());
    texture_cache.FillComputeImageViews(std::span(views.data(), views.size()));
    if (num_direct_textures != 0) {
        for (;;) {
            const u64 view_epoch = texture_cache.ImageViewEpoch();
            const auto& table = texture_cache.PrepareComputeTextureTable(
                max_direct_textures, info.runtime_sampler_count);
            if (views.empty() || view_epoch == texture_cache.ImageViewEpoch()) {
                UpdateRuntimeTextureTable(texture_cache, table);
                break;
            }
            // Resolving a table entry can replace a view used by a regular binding
            texture_cache.FillComputeImageViews(std::span(views.data(), views.size()));
        }
    }

    buffer_cache.UnbindComputeTextureBuffers();
    size_t index{};
    const auto add_buffer{[&](const auto& desc) {
        constexpr bool is_image = std::is_same_v<decltype(desc), const ImageBufferDescriptor&>;
        for (u32 i = 0; i < desc.count; ++i) {
            bool is_written{false};
            if constexpr (is_image) {
                is_written = desc.is_written;
            }
            ImageView& image_view = texture_cache.GetImageView(views[index].id);
            buffer_cache.BindComputeTextureBuffer(index, image_view.GpuAddr(),
                                                  image_view.BufferSize(), image_view.format,
                                                  is_written, is_image);
            ++index;
        }
    }};
    std::ranges::for_each(info.texture_buffer_descriptors, add_buffer);
    std::ranges::for_each(info.image_buffer_descriptors, add_buffer);

    buffer_cache.UpdateComputeBuffers();
    buffer_cache.SetComputeWriteTracking(info.write_tracking_slots);
    buffer_cache.BindHostComputeBuffers();
    std::array<u32, Shader::Backend::SPIRV::MAX_WRITE_TRACK_SLOTS * 2> write_tracking{};
    const std::span<const u32> tracking_words = buffer_cache.ComputeWriteTracking();
    std::ranges::copy(tracking_words, write_tracking.begin());

    RescalingPushConstant rescaling;
    const VideoCommon::SamplerId* samplers_it{samplers.data()};
    const VideoCommon::ImageViewInOut* views_it{views.data()};
    // Set 1 was already built from the texture cache table
    std::span<const u8> cached_table_scales{runtime_table_scales};
    texture_cache.SetComputeBinding(true);
    PushImageDescriptors(texture_cache, guest_descriptor_queue, info, rescaling, samplers_it,
                         views_it, nullptr,
                         num_direct_textures != 0 ? &cached_table_scales : nullptr);
    texture_cache.SetComputeBinding(false);
    if (info.runtime_image_write_mask_words != 0) {
        const u32 mask_bytes = info.runtime_image_write_mask_words * sizeof(u32);
        runtime_image_write_mask = staging_pool.Request(mask_bytes, MemoryUsage::Download);
        guest_descriptor_queue.AddBuffer(runtime_image_write_mask.buffer,
                                         runtime_image_write_mask.offset, mask_bytes);
        runtime_image_views.assign(info.runtime_image_write_mask_words * 32U,
                                   VideoCommon::NULL_IMAGE_VIEW_ID);
        has_runtime_image_candidates = false;
        size_t image_index = num_textures - num_direct_textures +
                             Shader::NumDescriptors(info.texture_buffer_descriptors) +
                             Shader::NumDescriptors(info.image_buffer_descriptors);
        for (const auto& desc : info.image_descriptors) {
            for (u32 handle = 0; handle < desc.count; ++handle) {
                const auto id = views[image_index++].id;
                if (desc.is_direct && id != VideoCommon::NULL_IMAGE_VIEW_ID) {
                    runtime_image_views[handle] = id;
                    has_runtime_image_candidates = true;
                }
            }
        }
    }
    if (info.write_tracking_slots != 0) {
        guest_descriptor_queue.AddBuffer(buffer_cache.WriteTrackBitmap(), 0,
                                         Shader::Backend::SPIRV::WRITE_TRACK_WORDS * sizeof(u32));
    }
    // Without a bound image the stores are discarded by null descriptors, and the mask
    // cannot mark anything. It stays bound for the shader but is never read back.
    if (has_runtime_image_candidates) {
        const u32 mask_bytes = info.runtime_image_write_mask_words * sizeof(u32);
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

    if (!IsBuilt()) {
        // Wait for the pipeline to be built
        scheduler.Record([this](vk::CommandBuffer) { WaitBuilt(); });
    }
    const void* const descriptor_data{guest_descriptor_queue.UpdateData()};
    const bool is_rescaling = !info.texture_descriptors.empty() || !info.image_descriptors.empty();
    const u32 tracking_bytes = static_cast<u32>(tracking_words.size_bytes());
    const u64 descriptor_tick{scheduler.CurrentTick()};
    scheduler.Record([this, descriptor_data, is_rescaling, rescaling_data = rescaling.Data(),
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
        if (table_data) {
            if (texture_table_set_version != table_version) {
                texture_table_set = texture_table_allocator.Commit(texture_table_set_index);
                boost::container::small_vector<VkWriteDescriptorSet, 4> writes;
                const VkDescriptorImageInfo* entries{table_data->data()};
                for (const auto& binding : texture_table_bindings) {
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
}

void ComputePipeline::WaitBuilt() {
    if (IsBuilt()) {
        return;
    }
    if (build_queue) {
        build_queue->RunNow(queued_build);
    }
    std::unique_lock lock{build_mutex};
    build_condvar.wait(lock, [this] { return IsBuilt(); });
}

bool ComputePipeline::TryPrepareDeferred(Tegra::Engines::KeplerCompute& kepler_compute,
                                         Tegra::MemoryManager& gpu_memory, BufferCache& buffer_cache,
                                         TextureCache& texture_cache,
                                         DeferredComputePayload& out_payload,
                                         std::vector<VideoCommon::DeferredRange>& out_written,
                                         std::vector<VideoCommon::DeferredRange>& out_read_only) {
    static constexpr u32 MAX_UBO_SNAPSHOT_BYTES = 64U * 1024U;
    static constexpr u32 MAX_TOTAL_UBO_SNAPSHOT_BYTES = 256U * 1024U;

    if (writes_images || info.runtime_image_write_mask_words != 0 || num_direct_textures != 0 ||
        !info.image_descriptors.empty() || !info.image_buffer_descriptors.empty() ||
        info.storage_buffers_descriptors.empty()) {
        return false;
    }

    const auto& qmd{kepler_compute.launch_description};
    const auto& cbufs{qmd.const_buffer_config};

    out_payload = {};
    out_written.clear();
    out_read_only.clear();

    // Snapshot all enabled compute UBOs so later per-frame UBO writes never corrupt a deferred
    // replay. If any UBO is GPU-modified, unmapped, discontiguous, or oversized, fall back to
    // synchronous execution.
    u32 total_ubo_bytes = 0;
    u32 ubo_mask = info.constant_buffer_mask;
    while (ubo_mask != 0) {
        const u32 bank = static_cast<u32>(std::countr_zero(ubo_mask));
        ubo_mask &= ubo_mask - 1;
        if (((qmd.const_buffer_enable_mask >> bank) & 1U) == 0) {
            return false;
        }
        const GPUVAddr gpu_addr = cbufs[bank].Address();
        const u32 size = std::min(cbufs[bank].size.Value(), uniform_buffer_sizes[bank]);
        if (size == 0 || size > MAX_UBO_SNAPSHOT_BYTES ||
            total_ubo_bytes + size > MAX_TOTAL_UBO_SNAPSHOT_BYTES) {
            return false;
        }
        if (gpu_memory.MaxContinuousRange(gpu_addr, size) < size) {
            return false;
        }
        const auto cpu_addr = gpu_memory.GpuToCpuAddress(gpu_addr);
        if (!cpu_addr || buffer_cache.IsRegionGpuModified(*cpu_addr, size)) {
            return false;
        }
        std::vector<u8> bytes(size);
        gpu_memory.ReadBlockUnsafe(gpu_addr, bytes.data(), size);
        out_payload.ubo_snapshots.push_back(std::move(bytes));
        total_ubo_bytes += size;
    }

    // Resolve SSBO bindings from the live launch description and constant buffers.
    buffer_cache.UnbindComputeStorageBuffers();
    size_t ssbo_index{};
    for (const auto& desc : info.storage_buffers_descriptors) {
        ASSERT(desc.count == 1);
        buffer_cache.BindComputeStorageBuffer(ssbo_index, desc.cbuf_index, desc.cbuf_offset,
                                              desc.is_written, desc.untracked_writes_only);
        ++ssbo_index;
    }

    // Resolve TIC/TSC entries for texture buffers and combined textures at dispatch time so
    // replay never re-reads mutated guest descriptor tables.
    texture_cache.SynchronizeComputeDescriptors();
    thread_local std::vector<VideoCommon::ImageViewInOut> scratch_views;
    scratch_views.resize(num_image_elements);
    out_payload.textures.reserve(num_combined_samplers);

    DescriptorCbufReader<8> cbuf_reader;
    const auto bind_cbuf = [&](u32 bank, u32 count) {
        return cbuf_reader.Bind(gpu_memory, bank, cbufs[bank].Address(), cbufs[bank].size.Value(),
                                count);
    };
    const bool via_header_index{qmd.linked_tsc != 0};
    const auto prepare_handle{[&](const auto& desc) {
        ASSERT(((qmd.const_buffer_enable_mask >> desc.cbuf_index) & 1) != 0);
        const auto primary = bind_cbuf(desc.cbuf_index, desc.count);
        u32 uniform_offset{};
        bool invalid_uniform_index{};
        if constexpr (requires { desc.has_index_cbuf; }) {
            if (desc.has_index_cbuf) {
                ASSERT(((qmd.const_buffer_enable_mask >> desc.index_cbuf_index) & 1) != 0);
                const auto index_buffer = bind_cbuf(desc.index_cbuf_index, 1);
                invalid_uniform_index = index_buffer.size < sizeof(u32) ||
                                        desc.index_cbuf_offset > index_buffer.size - sizeof(u32);
                if (!invalid_uniform_index) {
                    uniform_offset = index_buffer.Read(desc.index_cbuf_offset) << desc.index_shift;
                }
            }
        }
        auto secondary = primary;
        bool has_secondary{};
        u32 secondary_offset{};
        if constexpr (requires { desc.has_secondary; }) {
            if (desc.has_secondary) {
                ASSERT(((qmd.const_buffer_enable_mask >> desc.secondary_cbuf_index) & 1) != 0);
                secondary = bind_cbuf(desc.secondary_cbuf_index, desc.count);
                has_secondary = true;
                secondary_offset = desc.secondary_cbuf_offset;
            }
        }
        u32 extra_or{};
        if constexpr (requires { desc.extra_terms; }) {
            if (!desc.extra_terms.empty()) [[unlikely]] {
                for (const auto& term : desc.extra_terms) {
                    ASSERT(((qmd.const_buffer_enable_mask >> term.cbuf_index) & 1) != 0);
                    const u32 word = bind_cbuf(term.cbuf_index, 1).Read(term.cbuf_offset);
                    extra_or |= (word << term.shift_left) & term.mask;
                }
            }
        }
        return [=](u32 index) {
            const u32 delta = index * desc.stride;
            const u32 offset = desc.cbuf_offset + delta + uniform_offset;
            if constexpr (requires { desc.has_index_cbuf; }) {
                if (desc.has_index_cbuf &&
                    (invalid_uniform_index || primary.size < sizeof(u32) ||
                     offset > primary.size - sizeof(u32))) {
                    return TexturePair(0, via_header_index);
                }
            }
            const u32 raw = primary.Read(offset);
            return TexturePair(Tegra::Texture::ComposeTextureHandle(
                                   desc, raw, has_secondary ? secondary.Read(secondary_offset) : 0,
                                   extra_or),
                               via_header_index);
        };
    }};

    size_t view_index{};
    const auto add_texbuf = [&](const auto& desc) {
        const auto read_handle = prepare_handle(desc);
        for (u32 index = 0; index < desc.count; ++index) {
            const auto handle{read_handle(index)};
            scratch_views[view_index++] = {.index = handle.first, .blacklist = false, .id = {}};
        }
    };
    for (const auto& desc : info.texture_buffer_descriptors) {
        if (desc.sources.empty()) {
            add_texbuf(desc);
        } else {
            for (const auto& source : desc.sources) {
                add_texbuf(source);
            }
        }
    }
    const size_t num_texbufs = view_index;
    const auto add_texture = [&](const auto& source) {
        const auto read_handle = prepare_handle(source);
        for (u32 index = 0; index < source.count; ++index) {
            const auto handle{read_handle(index)};
            scratch_views[view_index++] = {.index = handle.first, .blacklist = false, .id = {}};
            DeferredComputePayload::ResolvedTexture snap{};
            if (const auto tic = texture_cache.ReadComputeTICEntry(handle.first)) {
                snap.valid_tic = true;
                snap.tic = *tic;
            }
            if (const auto tsc = texture_cache.ReadComputeTSCEntry(handle.second)) {
                snap.valid_tsc = true;
                snap.tsc = *tsc;
            }
            out_payload.textures.push_back(snap);
        }
    };
    for (const auto& desc : info.texture_descriptors) {
        if (desc.sources.empty()) {
            add_texture(desc);
        } else {
            for (const auto& source : desc.sources) {
                add_texture(source);
            }
        }
    }
    ASSERT(view_index == scratch_views.size());
    texture_cache.FillComputeImageViews(std::span(scratch_views.data(), scratch_views.size()));

    buffer_cache.UnbindComputeTextureBuffers();
    size_t texbuf_index{};
    for (const auto& desc : info.texture_buffer_descriptors) {
        for (u32 i = 0; i < desc.count; ++i) {
            ImageView& image_view = texture_cache.GetImageView(scratch_views[texbuf_index].id);
            buffer_cache.BindComputeTextureBuffer(texbuf_index, image_view.GpuAddr(),
                                                  image_view.BufferSize(), image_view.format, false,
                                                  false);
            ++texbuf_index;
        }
    }
    buffer_cache.UpdateComputeStorageAndTextureBuffers();

    bool unsupported_binding = false;
    std::vector<VideoCommon::DeferredRange> candidate_reads;
    out_payload.ssbos.resize(info.storage_buffers_descriptors.size());
    buffer_cache.ForEachBoundComputeStorageBuffer(
        [&](u32 index, const VideoCommon::Binding& binding, bool is_written, bool) {
            if (binding.is_sparse) {
                unsupported_binding = true;
                return;
            }
            const auto& desc = info.storage_buffers_descriptors[index];
            out_payload.ssbos[index] = {
                .device_addr = binding.device_addr,
                .size = binding.size,
                .is_written = is_written,
                .untracked_writes_only = desc.untracked_writes_only,
            };
            if (binding.buffer_id != VideoCommon::NULL_BUFFER_ID && binding.size != 0) {
                if (is_written) {
                    out_written.push_back({binding.device_addr, binding.size});
                } else {
                    candidate_reads.push_back({binding.device_addr, binding.size});
                }
            }
        });
    if (unsupported_binding || out_written.empty()) {
        return false;
    }

    out_payload.texel_buffers.resize(num_texbufs);
    buffer_cache.ForEachBoundComputeTextureBuffer(
        [&](u32 index, const VideoCommon::TextureBufferBinding& binding, bool is_written) {
            if (binding.is_sparse || is_written || index >= out_payload.texel_buffers.size()) {
                unsupported_binding = true;
                return;
            }
            out_payload.texel_buffers[index] = {
                .device_addr = binding.device_addr,
                .size = binding.size,
                .format = binding.format,
            };
            if (binding.buffer_id != VideoCommon::NULL_BUFFER_ID && binding.size != 0) {
                candidate_reads.push_back({binding.device_addr, binding.size});
            }
        });
    if (unsupported_binding) {
        return false;
    }

    // Track sampled textures' guest backing memory as read-only inputs so later CPU/DMA writes
    // or render-target/blit writes flush this deferred compute before mutating them.
    for (size_t i = num_texbufs; i < scratch_views.size(); ++i) {
        const auto [addr, size] = texture_cache.GetImageGuestRange(scratch_views[i].id);
        if (addr != 0 && size != 0) {
            candidate_reads.push_back({addr, size});
        }
    }

    for (const VideoCommon::DeferredRange& range : candidate_reads) {
        const bool same_as_written = std::ranges::any_of(
            out_written, [&](const VideoCommon::DeferredRange& w) { return w == range; });
        if (!same_as_written) {
            out_read_only.push_back(range);
        }
    }

    // Arm read/write page protection on written SSBOs immediately so any CPU readback faults
    // into FlushRegion and triggers replay before the CPU reads guest memory.
    buffer_cache.MarkComputeStorageOutputsPending();

    out_payload.pipeline = this;
    out_payload.grid_dim = {qmd.grid_dim_x, qmd.grid_dim_y, qmd.grid_dim_z};
    return true;
}

void ComputePipeline::CollectSyncHazardRanges(Tegra::Engines::KeplerCompute& kepler_compute,
                                              Tegra::MemoryManager& gpu_memory,
                                              BufferCache& buffer_cache,
                                              TextureCache& texture_cache,
                                              ComputeSyncHazardRanges& out_ranges) const {
    out_ranges = {};
    if (num_direct_textures != 0 || info.runtime_sampler_count != 0 ||
        info.runtime_image_write_mask_words != 0) {
        out_ranges.flush_all = true;
        return;
    }

    const auto& qmd = kepler_compute.launch_description;
    const auto& cbufs = qmd.const_buffer_config;

    // 1. Enabled compute UBOs (reads).
    u32 ubo_mask = info.constant_buffer_mask;
    while (ubo_mask != 0) {
        const u32 bank = static_cast<u32>(std::countr_zero(ubo_mask));
        ubo_mask &= ubo_mask - 1;
        if (bank < cbufs.size() && ((qmd.const_buffer_enable_mask >> bank) & 1U) != 0) {
            const u32 size = std::min(cbufs[bank].size.Value(), uniform_buffer_sizes[bank]);
            if (size != 0) {
                out_ranges.gpu_reads.push_back({cbufs[bank].Address(), size});
            }
        }
    }

    // 2. Compute SSBOs (reads or writes).
    for (const auto& desc : info.storage_buffers_descriptors) {
        const VideoCommon::Binding binding = buffer_cache.InspectComputeStorageBuffer(
            desc.cbuf_index, desc.cbuf_offset, desc.is_written);
        if (binding.size == 0) {
            continue;
        }
        if (binding.is_sparse) {
            if (desc.is_written) {
                out_ranges.gpu_writes.push_back({binding.sparse_gpu_addr, binding.size});
            } else {
                out_ranges.gpu_reads.push_back({binding.sparse_gpu_addr, binding.size});
            }
        } else if (binding.device_addr != 0) {
            if (desc.is_written) {
                out_ranges.device_writes.push_back({binding.device_addr, binding.size});
            } else {
                out_ranges.device_reads.push_back({binding.device_addr, binding.size});
            }
        }
    }

    if (num_image_elements == 0) {
        return;
    }

    // 3. Texel buffers, image buffers, textures, and storage images.
    texture_cache.SynchronizeComputeDescriptors();
    boost::container::small_vector<VideoCommon::ImageViewInOut, 32> views;
    views.reserve(num_image_elements);

    DescriptorCbufReader<8> cbuf_reader;
    const auto bind_cbuf = [&](u32 bank, u32 count) {
        return cbuf_reader.Bind(gpu_memory, bank, cbufs[bank].Address(), cbufs[bank].size.Value(),
                                count);
    };
    const bool via_header_index = qmd.linked_tsc != 0;
    const auto read_handles = [&](const auto& desc, auto&& sink) {
        if (((qmd.const_buffer_enable_mask >> desc.cbuf_index) & 1) == 0) {
            for (u32 i = 0; i < desc.count; ++i) {
                sink(0U);
            }
            return;
        }
        const auto primary = bind_cbuf(desc.cbuf_index, desc.count);
        u32 uniform_offset{};
        bool invalid_uniform_index{};
        if constexpr (requires { desc.has_index_cbuf; }) {
            if (desc.has_index_cbuf) {
                if (((qmd.const_buffer_enable_mask >> desc.index_cbuf_index) & 1) == 0) {
                    invalid_uniform_index = true;
                } else {
                    const auto index_buffer = bind_cbuf(desc.index_cbuf_index, 1);
                    invalid_uniform_index =
                        index_buffer.size < sizeof(u32) ||
                        desc.index_cbuf_offset > index_buffer.size - sizeof(u32);
                    if (!invalid_uniform_index) {
                        uniform_offset = index_buffer.Read(desc.index_cbuf_offset)
                                         << desc.index_shift;
                    }
                }
            }
        }
        auto secondary = primary;
        bool has_secondary{};
        u32 secondary_offset{};
        if constexpr (requires { desc.has_secondary; }) {
            if (desc.has_secondary &&
                ((qmd.const_buffer_enable_mask >> desc.secondary_cbuf_index) & 1) != 0) {
                secondary = bind_cbuf(desc.secondary_cbuf_index, desc.count);
                has_secondary = true;
                secondary_offset = desc.secondary_cbuf_offset;
            }
        }
        u32 extra_or{};
        if constexpr (requires { desc.extra_terms; }) {
            if (!desc.extra_terms.empty()) [[unlikely]] {
                for (const auto& term : desc.extra_terms) {
                    if (((qmd.const_buffer_enable_mask >> term.cbuf_index) & 1) != 0) {
                        const u32 word = bind_cbuf(term.cbuf_index, 1).Read(term.cbuf_offset);
                        extra_or |= (word << term.shift_left) & term.mask;
                    }
                }
            }
        }
        for (u32 index = 0; index < desc.count; ++index) {
            const u32 offset = desc.cbuf_offset + index * desc.stride + uniform_offset;
            if constexpr (requires { desc.has_index_cbuf; }) {
                if (desc.has_index_cbuf &&
                    (invalid_uniform_index || primary.size < sizeof(u32) ||
                     offset > primary.size - sizeof(u32))) {
                    sink(0U);
                    continue;
                }
            }
            const u32 raw = primary.Read(offset);
            const auto pair = TexturePair(
                Tegra::Texture::ComposeTextureHandle(
                    desc, raw, has_secondary ? secondary.Read(secondary_offset) : 0, extra_or),
                via_header_index);
            sink(pair.first);
        }
    };

    const auto push_views = [&](const auto& desc) {
        if constexpr (requires { desc.is_direct; }) {
            if (desc.is_direct) {
                out_ranges.flush_all = true;
                return;
            }
        }
        if constexpr (requires { desc.sources; }) {
            if (!desc.sources.empty()) {
                for (const auto& src : desc.sources) {
                    read_handles(src, [&](u32 tic) { views.push_back({.index = tic}); });
                }
                return;
            }
        }
        read_handles(desc, [&](u32 tic) { views.push_back({.index = tic}); });
    };

    for (const auto& desc : info.texture_buffer_descriptors) {
        push_views(desc);
    }
    for (const auto& desc : info.image_buffer_descriptors) {
        push_views(desc);
    }
    for (const auto& desc : info.texture_descriptors) {
        push_views(desc);
    }
    for (const auto& desc : info.image_descriptors) {
        push_views(desc);
    }
    if (out_ranges.flush_all) {
        return;
    }

    texture_cache.FillComputeImageViews(std::span(views.data(), views.size()));

    size_t idx = 0;
    for (const auto& desc : info.texture_buffer_descriptors) {
        for (u32 i = 0; i < desc.count; ++i) {
            const ImageView& view = texture_cache.GetImageView(views[idx++].id);
            if (view.BufferSize() != 0) {
                out_ranges.gpu_reads.push_back({view.GpuAddr(), view.BufferSize()});
            }
        }
    }
    for (const auto& desc : info.image_buffer_descriptors) {
        for (u32 i = 0; i < desc.count; ++i) {
            const ImageView& view = texture_cache.GetImageView(views[idx++].id);
            if (view.BufferSize() != 0) {
                if (desc.is_written) {
                    out_ranges.gpu_writes.push_back({view.GpuAddr(), view.BufferSize()});
                } else {
                    out_ranges.gpu_reads.push_back({view.GpuAddr(), view.BufferSize()});
                }
            }
        }
    }
    for (const auto& desc : info.texture_descriptors) {
        for (u32 i = 0; i < desc.count; ++i) {
            const auto [addr, size] = texture_cache.GetImageGuestRange(views[idx++].id);
            if (addr != 0 && size != 0) {
                out_ranges.device_reads.push_back({addr, size});
            }
        }
    }
    for (const auto& desc : info.image_descriptors) {
        for (u32 i = 0; i < desc.count; ++i) {
            const auto [addr, size] = texture_cache.GetImageGuestRange(views[idx++].id);
            if (addr != 0 && size != 0) {
                if (desc.is_written) {
                    out_ranges.device_writes.push_back({addr, size});
                } else {
                    out_ranges.device_reads.push_back({addr, size});
                }
            }
        }
    }
}

void ComputePipeline::ConfigureDeferred(const DeferredComputePayload& deferred,
                                        Scheduler& scheduler, BufferCache& buffer_cache,
                                        TextureCache& texture_cache) {
    ASSERT(IsBuilt());
    if (HasBuildFailed()) {
        return;
    }

    // Upload snapshotted UBOs into host-coherent staging buffers before acquiring descriptor slots.
    boost::container::small_vector<std::pair<StagingBufferRef, u32>, 8> ubo_refs;
    ubo_refs.reserve(deferred.ubo_snapshots.size());
    for (const auto& bytes : deferred.ubo_snapshots) {
        const u32 size = static_cast<u32>(bytes.size());
        const size_t alloc_size = Common::AlignUp(std::max<size_t>(size, 16), 16);
        StagingBufferRef ref = staging_pool.Request(alloc_size, MemoryUsage::Upload);
        std::memcpy(ref.mapped_span.data(), bytes.data(), size);
        if (alloc_size > size) {
            std::memset(ref.mapped_span.data() + size, 0, alloc_size - size);
        }
        ubo_refs.emplace_back(ref, size);
    }

    guest_descriptor_queue.Acquire(num_descriptor_entries);

    buffer_cache.UnbindComputeStorageBuffers();
    for (size_t ssbo_index = 0; ssbo_index < deferred.ssbos.size(); ++ssbo_index) {
        const auto& ssbo = deferred.ssbos[ssbo_index];
        buffer_cache.BindComputeStorageBufferBinding(ssbo_index, ssbo.device_addr, ssbo.size,
                                                     ssbo.is_written, ssbo.untracked_writes_only);
    }

    // Bind texel buffers directly from dispatch-time resolved device addresses (no TIC re-read).
    buffer_cache.UnbindComputeTextureBuffers();
    for (size_t texbuf_index = 0; texbuf_index < deferred.texel_buffers.size(); ++texbuf_index) {
        const auto& tb = deferred.texel_buffers[texbuf_index];
        buffer_cache.BindComputeTextureBufferBinding(texbuf_index, tb.device_addr, tb.size,
                                                     tb.format, false, false);
    }

    // Resolve sampled textures directly from snapshotted TIC/TSC entries (no live table reads).
    thread_local std::vector<VideoCommon::ImageViewInOut> scratch_views;
    thread_local std::vector<VideoCommon::SamplerId> scratch_samplers;
    scratch_views.assign(deferred.texel_buffers.size() + deferred.textures.size(),
                         VideoCommon::ImageViewInOut{});
    scratch_samplers.resize(deferred.textures.size());
    for (size_t i = 0; i < deferred.textures.size(); ++i) {
        const auto& tex = deferred.textures[i];
        scratch_views[deferred.texel_buffers.size() + i].id =
            tex.valid_tic ? texture_cache.ResolveImageViewFromTIC(tex.tic)
                          : VideoCommon::NULL_IMAGE_VIEW_ID;
        scratch_samplers[i] = tex.valid_tsc ? texture_cache.ResolveSamplerFromTSC(tex.tsc)
                                            : VideoCommon::NULL_SAMPLER_ID;
    }

    buffer_cache.UpdateComputeStorageAndTextureBuffers();
    buffer_cache.SetComputeWriteTracking(info.write_tracking_slots);
    for (const auto& [ref, size] : ubo_refs) {
        guest_descriptor_queue.AddBuffer(ref.buffer, ref.offset, size);
    }
    buffer_cache.BindHostComputeStorageAndTextureBuffers();

    std::array<u32, Shader::Backend::SPIRV::MAX_WRITE_TRACK_SLOTS * 2> write_tracking{};
    const std::span<const u32> tracking_words = buffer_cache.ComputeWriteTracking();
    std::ranges::copy(tracking_words, write_tracking.begin());

    RescalingPushConstant rescaling;
    const VideoCommon::SamplerId* samplers_it{scratch_samplers.data()};
    const VideoCommon::ImageViewInOut* views_it{scratch_views.data()};
    texture_cache.SetComputeBinding(true);
    PushImageDescriptors(texture_cache, guest_descriptor_queue, info, rescaling, samplers_it,
                         views_it, nullptr, nullptr);
    texture_cache.SetComputeBinding(false);
    if (info.write_tracking_slots != 0) {
        guest_descriptor_queue.AddBuffer(buffer_cache.WriteTrackBitmap(), 0,
                                         Shader::Backend::SPIRV::WRITE_TRACK_WORDS * sizeof(u32));
    }

    const void* const descriptor_data{guest_descriptor_queue.UpdateData()};
    const bool is_rescaling = !info.texture_descriptors.empty() || !info.image_descriptors.empty();
    const u32 tracking_bytes = static_cast<u32>(tracking_words.size_bytes());
    scheduler.Record([this, descriptor_data, is_rescaling, rescaling_data = rescaling.Data(),
                      write_tracking, tracking_bytes](vk::CommandBuffer cmdbuf) {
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
    });
}

void ComputePipeline::UpdateRuntimeTextureTable(TextureCache& texture_cache,
                                                const VideoCommon::RuntimeTextureTable& table) {
    if (texture_table_data && runtime_table_version == table.version) {
        return;
    }
    auto entries = std::make_shared<std::vector<VkDescriptorImageInfo>>();
    entries->reserve(num_direct_textures + static_cast<size_t>(info.runtime_sampler_count));
    runtime_table_scales.clear();
    auto& null_view = texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID);
    // Same layout as the shader: direct textures in order, then the runtime samplers
    for (const auto& desc : info.texture_descriptors) {
        if (!desc.is_direct) {
            continue;
        }
        const size_t start = entries->size();
        entries->resize(start + desc.count, VkDescriptorImageInfo{
                                                .imageView = null_view.Handle(desc.type),
                                                .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                            });
        bool is_rescaled = false;
        for (const auto& [index, id] : table.images) {
            if (index >= desc.count) {
                break;
            }
            const auto& view = texture_cache.GetImageView(id);
            const auto handle = view.Handle(desc.type);
            // Entries that the image type of the shader cannot view keep the null view
            if (handle != VK_NULL_HANDLE &&
                !VideoCore::Surface::IsPixelFormatInteger(view.format)) {
                (*entries)[start + index].imageView = handle;
                is_rescaled |= texture_cache.IsRescaling(view);
            }
        }
        runtime_table_scales.push_back(is_rescaled);
    }
    for (u32 index = 0; index < info.runtime_sampler_count; ++index) {
        const auto id = index < table.samplers.size() ? table.samplers[index]
                                                      : VideoCommon::NULL_SAMPLER_ID;
        const auto& sampler = texture_cache.GetSampler(id);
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
    scheduler.Record([mask = runtime_image_write_mask,
                      bytes = info.runtime_image_write_mask_words * sizeof(u32)](vk::CommandBuffer cmdbuf) {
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
    // Guest image aliases must see precisely the images written before their next use.
    // This bounded readback is only needed by shaders with untrackable runtime handles.
    scheduler.Finish();
    for (u32 word = 0; word < info.runtime_image_write_mask_words; ++word) {
        u32 bits;
        std::memcpy(&bits, runtime_image_write_mask.mapped_span.data() + word * sizeof(u32), sizeof(bits));
        for (u32 bit = 0; bit < 32; ++bit) {
            if ((bits & (1U << bit)) == 0) continue;
            const auto id = runtime_image_views[word * 32U + bit];
            if (id == VideoCommon::NULL_IMAGE_VIEW_ID) continue;
            texture_cache.SetComputeBinding(true);
            texture_cache.MarkModification(texture_cache.GetImageView(id).image_id);
            texture_cache.SetComputeBinding(false);
        }
    }
}
} // namespace Vulkan
