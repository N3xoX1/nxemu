// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <mutex>
#include <span>
#include <vector>

#include <array>
#include <cstdint>
#include "common/polyfill_ranges.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_runtime_texture_table.h"
#include "yuzu_video_core/renderer_vulkan/vk_resource_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

// Prefer small grow rates to avoid saturating the descriptor pool with barely used pipelines
constexpr size_t SETS_GROW_RATE = 16;
constexpr int32_t SCORE_THRESHOLD = 3;

struct DescriptorBank {
    DescriptorBankInfo info;
    std::vector<vk::DescriptorPool> pools;
};

bool DescriptorBankInfo::IsSuperset(const DescriptorBankInfo& subset) const noexcept {
    return uniform_buffers >= subset.uniform_buffers && storage_buffers >= subset.storage_buffers &&
           texture_buffers >= subset.texture_buffers && image_buffers >= subset.image_buffers &&
           textures >= subset.textures && sampled_images >= subset.sampled_images &&
           samplers >= subset.samplers && images >= subset.images &&
           input_attachments >= subset.input_attachments;
}

template <typename Descriptors>
static uint32_t Accumulate(const Descriptors& descriptors) {
    uint32_t count = 0;
    for (const auto& descriptor : descriptors) {
        count += descriptor.count;
    }
    return count;
}

static DescriptorBankInfo MakeBankInfo(std::span<const Shader::Info> infos,
                                       uint32_t texel_buffer_views) {
    DescriptorBankInfo bank;
    for (const Shader::Info& info : infos) {
        bank.uniform_buffers += Accumulate(info.constant_buffer_descriptors);
        bank.storage_buffers += Accumulate(info.storage_buffers_descriptors);
        bank.storage_buffers += info.runtime_image_write_mask_words != 0 ? 1U : 0U;
        bank.storage_buffers += info.write_tracking_slots != 0 ? 1U : 0U;
        bank.texture_buffers += Accumulate(info.texture_buffer_descriptors) * texel_buffer_views;
        bank.image_buffers += Accumulate(info.image_buffer_descriptors) * texel_buffer_views;
        for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
            // Texture tables are allocated from their own set, bindless textures from the global one
            bank.textures += desc.is_direct || desc.in_table_set || desc.is_bindless ? 0U : desc.count;
        }
        bank.images += Accumulate(info.image_descriptors);
        bank.input_attachments += static_cast<uint32_t>(std::popcount(info.input_attachment_mask));
    }
    bank.score = bank.uniform_buffers + bank.storage_buffers + bank.texture_buffers +
                 bank.image_buffers + bank.textures + bank.sampled_images + bank.samplers +
                 bank.images + bank.input_attachments;
    return bank;
}

static void AllocatePool(const Device& device, DescriptorBank& bank) {
    std::array<VkDescriptorPoolSize, 9> pool_sizes;
    size_t pool_cursor{};
    const uint32_t sets_per_pool = device.GetSetsPerPool();
    const auto add = [&](VkDescriptorType type, uint32_t count) {
        if (count > 0) {
            pool_sizes[pool_cursor++] = {
                .type = type,
                .descriptorCount = count * sets_per_pool,
            };
        }
    };
    const DescriptorBankInfo& info{bank.info};
    add(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, info.uniform_buffers);
    add(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, info.storage_buffers);
    add(VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, info.texture_buffers);
    add(VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, info.image_buffers);
    add(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, info.textures);
    add(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, info.sampled_images);
    add(VK_DESCRIPTOR_TYPE_SAMPLER, info.samplers);
    add(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, info.images);
    add(VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, info.input_attachments);
    bank.pools.push_back(device.GetLogical().CreateDescriptorPool({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = device.UsesUpdateAfterBindDescriptorSets()
                     ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT
                     : 0U,
        .maxSets = sets_per_pool,
        .poolSizeCount = static_cast<uint32_t>(pool_cursor),
        .pPoolSizes = std::data(pool_sizes),
    }));
}

DescriptorAllocator::DescriptorAllocator(const Device& device_, MasterSemaphore& master_semaphore_,
                                         DescriptorBank& bank_, VkDescriptorSetLayout layout_)
    : ResourcePool(master_semaphore_, SETS_GROW_RATE), device{&device_}, bank{&bank_},
      layout{layout_} {}

VkDescriptorSet DescriptorAllocator::Commit() {
    size_t index;
    return Commit(index);
}

VkDescriptorSet DescriptorAllocator::Commit(size_t& index) {
    index = CommitResource();
    return sets[index / SETS_GROW_RATE][index % SETS_GROW_RATE];
}

void DescriptorAllocator::Allocate(size_t begin, size_t end) {
    sets.push_back(AllocateDescriptors(end - begin));
}

vk::DescriptorSets DescriptorAllocator::AllocateDescriptors(size_t count) {
    std::array<VkDescriptorSetLayout, SETS_GROW_RATE> stack_layouts;
    std::vector<VkDescriptorSetLayout> heap_layouts;
    const VkDescriptorSetLayout* layout_ptr = nullptr;
    if (count <= SETS_GROW_RATE) {
        stack_layouts.fill(layout);
        layout_ptr = stack_layouts.data();
    } else {
        heap_layouts.assign(count, layout);
        layout_ptr = heap_layouts.data();
    }
    VkDescriptorSetAllocateInfo allocate_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .pNext = nullptr,
        .descriptorPool = *bank->pools.back(),
        .descriptorSetCount = static_cast<uint32_t>(count),
        .pSetLayouts = layout_ptr,
    };
    vk::DescriptorSets new_sets = bank->pools.back().Allocate(allocate_info);
    if (!new_sets.IsOutOfPoolMemory()) {
        return new_sets;
    }
    // Our current pool is out of memory. Allocate a new one and retry
    AllocatePool(*device, *bank);
    allocate_info.descriptorPool = *bank->pools.back();
    new_sets = bank->pools.back().Allocate(allocate_info);
    if (!new_sets.IsOutOfPoolMemory()) {
        return new_sets;
    }
    // After allocating a new pool, we are out of memory again. We can't handle this from here.
    throw vk::Exception(VK_ERROR_OUT_OF_POOL_MEMORY);
}

DescriptorPool::DescriptorPool(const Device& device_, Scheduler& scheduler)
    : device{device_}, master_semaphore{scheduler.GetMasterSemaphore()},
      texture_sets{std::make_unique<RuntimeTextureSets>()} {}

DescriptorPool::~DescriptorPool() = default;

DescriptorAllocator DescriptorPool::Allocator(VkDescriptorSetLayout layout,
                                              std::span<const Shader::Info> infos) {
    return Allocator(layout, MakeBankInfo(infos, device.GetTexelBufferViews()));
}

DescriptorAllocator DescriptorPool::Allocator(VkDescriptorSetLayout layout,
                                              const Shader::Info& info) {
    return Allocator(layout, MakeBankInfo(std::array{info}, device.GetTexelBufferViews()));
}

DescriptorAllocator DescriptorPool::Allocator(VkDescriptorSetLayout layout,
                                              const DescriptorBankInfo& info) {
    return DescriptorAllocator(device, master_semaphore, Bank(info), layout);
}

DescriptorBank& DescriptorPool::Bank(const DescriptorBankInfo& reqs) {
    std::shared_lock read_lock{banks_mutex};
    const std::vector<DescriptorBankInfo>::iterator it = std::ranges::find_if(bank_infos, [&reqs](const DescriptorBankInfo& bank) {
        return std::abs(bank.score - reqs.score) < SCORE_THRESHOLD && bank.IsSuperset(reqs);
    });
    if (it != bank_infos.end()) {
        return *banks[std::distance(bank_infos.begin(), it)].get();
    }
    read_lock.unlock();

    std::unique_lock write_lock{banks_mutex};
    // A compiler can have created the bank while this thread upgraded its lock.
    const std::vector<DescriptorBankInfo>::iterator existing = std::ranges::find_if(bank_infos, [&reqs](const DescriptorBankInfo& bank) {
        return std::abs(bank.score - reqs.score) < SCORE_THRESHOLD && bank.IsSuperset(reqs);
    });
    if (existing != bank_infos.end()) {
        return *banks[std::distance(bank_infos.begin(), existing)];
    }
    bank_infos.push_back(reqs);

    DescriptorBank& bank = *banks.emplace_back(std::make_unique<DescriptorBank>());
    bank.info = reqs;
    AllocatePool(device, bank);
    return bank;
}

} // namespace Vulkan
