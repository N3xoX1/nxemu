// SPDX-License-Identifier: GPL-2.0-or-later
// Pipelines share layouts only when everything a layout depends on is the same.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <stdexcept>
#include <vector>

#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"

// Nothing is created here, so nothing is destroyed
namespace Vulkan::vk {
void Destroy(VkDevice, VkDescriptorSetLayout, const DeviceDispatch&) noexcept {}
void Destroy(VkDevice, VkPipelineLayout, const DeviceDispatch&) noexcept {}
} // namespace Vulkan::vk

using Vulkan::PipelineLayoutCache;

namespace {
void Require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

VkDescriptorSetLayoutBinding Binding(uint32_t index, VkDescriptorType type, uint32_t count,
                                     VkShaderStageFlags stages) {
    return {index, type, count, stages, nullptr};
}
} // namespace

int main() {
    const std::vector bindings{
        Binding(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT),
        Binding(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT)};
    const std::vector table{
        Binding(0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64, VK_SHADER_STAGE_FRAGMENT_BIT)};
    const std::vector<VkDescriptorSetLayoutBinding> none;
    const auto key = [&](const std::vector<VkDescriptorSetLayoutBinding>& set) {
        return PipelineLayoutCache::MakeKey(false, false, VK_NULL_HANDLE, set, none);
    };
    const std::vector base = key(bindings);
    Require(base == key(std::vector{bindings}), "the same bindings have different keys");

    std::set<std::vector<uint64_t>> keys{base};
    const auto differs = [&](std::vector<uint64_t> other) {
        Require(keys.insert(std::move(other)).second, "different layouts have the same key");
    };
    differs(PipelineLayoutCache::MakeKey(true, false, VK_NULL_HANDLE, bindings, none));
    differs(PipelineLayoutCache::MakeKey(false, true, VK_NULL_HANDLE, bindings, none));
    differs(PipelineLayoutCache::MakeKey(false, false, (VkDescriptorSetLayout)uint64_t{8}, bindings,
                                         none));
    differs(PipelineLayoutCache::MakeKey(false, false, VK_NULL_HANDLE, bindings, table));
    differs(PipelineLayoutCache::MakeKey(false, false, VK_NULL_HANDLE, none, bindings));
    differs(key(none));
    differs(key({bindings[0]}));
    differs(key({bindings[1], bindings[0]}));
    std::vector changed = bindings;
    changed[1].binding = 2;
    differs(key(changed));
    changed = bindings;
    changed[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    differs(key(changed));
    changed = bindings;
    changed[1].descriptorCount = 2;
    differs(key(changed));
    changed = bindings;
    changed[1].stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS;
    differs(key(changed));

    PipelineLayoutCache cache;
    int made = 0;
    const auto make = [&] {
        ++made;
        return PipelineLayoutCache::Entry{};
    };
    const PipelineLayoutCache::Entry& first = cache.Get(base, make);
    for (const std::vector<uint64_t>& other : keys) {
        cache.Get(other, make);
    }
    Require(&cache.Get(base, make) == &first, "a layout moved or was made again");
    Require(made == static_cast<int>(keys.size()), "a layout was made more than once");

    // A failed creation leaves nothing behind
    const std::vector<uint64_t> failing{1, 2, 3};
    bool thrown = false;
    try {
        cache.Get(failing, []() -> PipelineLayoutCache::Entry { throw std::runtime_error("full"); });
    } catch (const std::runtime_error&) {
        thrown = true;
    }
    cache.Get(failing, make);
    Require(thrown && made == static_cast<int>(keys.size()) + 1, "a failed layout was kept");
    std::puts("pipeline layout tests passed");
    return 0;
}
