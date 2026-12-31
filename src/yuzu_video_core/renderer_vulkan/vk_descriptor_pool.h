// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <shared_mutex>
#include <span>
#include <vector>

#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/renderer_vulkan/vk_resource_pool.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Scheduler;

struct DescriptorBank;

struct DescriptorBankInfo {
    [[nodiscard]] bool IsSuperset(const DescriptorBankInfo& subset) const noexcept;

    uint32_t uniform_buffers{}; ///< Number of uniform buffer descriptors
    uint32_t storage_buffers{}; ///< Number of storage buffer descriptors
    uint32_t texture_buffers{}; ///< Number of texture buffer descriptors
    uint32_t image_buffers{};   ///< Number of image buffer descriptors
    uint32_t textures{};        ///< Number of texture descriptors
    uint32_t sampled_images{};  ///< Number of sampler-less texture descriptors
    uint32_t samplers{};        ///< Number of separate sampler descriptors
    uint32_t images{};          ///< Number of image descriptors
    uint32_t input_attachments{}; ///< Number of input attachment descriptors
    int32_t score{};           ///< Number of descriptors in total
    uint32_t sets_per_pool{};   ///< Sets to allocate at a time, zero for the default
};

class DescriptorAllocator final : public ResourcePool {
    friend class DescriptorPool;

public:
    explicit DescriptorAllocator() = default;
    ~DescriptorAllocator() override = default;

    DescriptorAllocator& operator=(DescriptorAllocator&&) noexcept = default;
    DescriptorAllocator(DescriptorAllocator&&) noexcept = default;

    DescriptorAllocator& operator=(const DescriptorAllocator&) = delete;
    DescriptorAllocator(const DescriptorAllocator&) = delete;

    VkDescriptorSet Commit();
    VkDescriptorSet Commit(size_t& index);

    // Keep an immutable descriptor set alive across submissions.
    void MarkUsed(size_t index, uint64_t tick) noexcept {
        MarkResourceUsed(index, tick);
    }

private:
    explicit DescriptorAllocator(const Device& device_, MasterSemaphore& master_semaphore_,
                                 DescriptorBank& bank_, VkDescriptorSetLayout layout_);

    void Allocate(size_t begin, size_t end) override;

    vk::DescriptorSets AllocateDescriptors(size_t count);

    const Device* device{};
    DescriptorBank* bank{};
    VkDescriptorSetLayout layout{};
    size_t grow_rate{};

    std::vector<vk::DescriptorSets> sets;
};

class DescriptorPool {
public:
    explicit DescriptorPool(const Device& device, Scheduler& scheduler);
    ~DescriptorPool();

    DescriptorPool& operator=(const DescriptorPool&) = delete;
    DescriptorPool(const DescriptorPool&) = delete;

    DescriptorAllocator Allocator(VkDescriptorSetLayout layout,
                                  std::span<const Shader::Info> infos);
    DescriptorAllocator Allocator(VkDescriptorSetLayout layout, const Shader::Info& info);
    DescriptorAllocator Allocator(VkDescriptorSetLayout layout, const DescriptorBankInfo& info);

private:
    DescriptorBank& Bank(const DescriptorBankInfo& reqs);

    const Device& device;
    MasterSemaphore& master_semaphore;

    std::shared_mutex banks_mutex;
    std::vector<DescriptorBankInfo> bank_infos;
    std::vector<std::unique_ptr<DescriptorBank>> banks;
};

} // namespace Vulkan
