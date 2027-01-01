// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <utility>
#include <vector>

#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/renderer_vulkan/vk_resource_pool.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class RuntimeTextureSets;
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

    std::vector<vk::DescriptorSets> sets;
};

/// Layouts shared by the pipelines with the same bindings: most pipelines of a game use a few
/// hundred different ones, and a driver can keep tens of KiB for each layout. They live as long
/// as the descriptor pool; pipelines only hold the handles.
class PipelineLayoutCache {
public:
    struct Entry {
        vk::DescriptorSetLayout set;
        vk::DescriptorSetLayout texture_table_set;
        vk::PipelineLayout pipeline;
    };

    /// What layouts depend on besides the device. Bindings have no immutable samplers.
    static std::vector<uint64_t> MakeKey(bool use_push_descriptor, bool is_compute,
                                         VkDescriptorSetLayout bindless_set_layout,
                                         std::span<const VkDescriptorSetLayoutBinding> bindings,
                                         std::span<const VkDescriptorSetLayoutBinding> table_bindings) {
        std::vector<uint64_t> key;
        key.reserve(3 + (bindings.size() + table_bindings.size()) * 2);
        key.push_back(uint64_t{use_push_descriptor} | uint64_t{is_compute} << 1);
        key.push_back((uint64_t)bindless_set_layout);
        key.push_back(bindings.size());
        for (const std::span<const VkDescriptorSetLayoutBinding> set : {bindings, table_bindings}) {
            for (const VkDescriptorSetLayoutBinding& binding : set) {
                key.push_back(uint64_t{binding.binding} << 32 |
                              static_cast<uint32_t>(binding.descriptorType));
                key.push_back(uint64_t{binding.descriptorCount} << 32 | binding.stageFlags);
            }
        }
        return key;
    }

    template <typename Make>
    const Entry& Get(std::vector<uint64_t> key, Make&& make) {
        std::scoped_lock lock{mutex};
        const auto it = entries.lower_bound(key);
        if (it != entries.end() && it->first == key) {
            return it->second;
        }
        return entries.emplace_hint(it, std::move(key), make())->second;
    }

private:
    std::mutex mutex;
    std::map<std::vector<uint64_t>, Entry> entries;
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

    PipelineLayoutCache& Layouts() noexcept {
        return layouts;
    }

    /// The guest texture tables of the pipelines created with this pool
    RuntimeTextureSets& TextureSets() noexcept {
        return *texture_sets;
    }

private:
    DescriptorBank& Bank(const DescriptorBankInfo& reqs);

    const Device& device;
    MasterSemaphore& master_semaphore;

    PipelineLayoutCache layouts;

    std::shared_mutex banks_mutex;
    std::vector<DescriptorBankInfo> bank_infos;
    std::vector<std::unique_ptr<DescriptorBank>> banks;
    // Their descriptors come from the banks
    std::unique_ptr<RuntimeTextureSets> texture_sets;
};

} // namespace Vulkan
