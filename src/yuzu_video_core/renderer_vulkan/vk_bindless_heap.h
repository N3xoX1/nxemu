// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <optional>
#include <vector>

#include <cstdint>
#include "yuzu_video_core/bindings/bindless_slots.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Scheduler;

/// The global set of bindless graphics pipelines, bound at set 0: one array of sampled images per
/// ImageKind, then one array of samplers. Slots are taken on the GPU thread; their descriptors are
/// written by the worker, before the draws recorded after them.
class BindlessHeap {
public:
    using ImageKind = VideoCommon::Bindless::ImageKind;
    static constexpr uint32_t NUM_IMAGE_KINDS = VideoCommon::Bindless::NUM_IMAGE_KINDS;
    static constexpr uint32_t SAMPLER_BINDING = NUM_IMAGE_KINDS;

    /// Descriptors to write before the next draw
    struct Write {
        VkImageView image_view;
        VkSampler sampler;
        uint32_t binding;
        uint32_t slot;
    };
    using Writes = std::vector<Write>;

    BindlessHeap(const Device& device, Scheduler& scheduler,
                 VideoCommon::Bindless::Capacity capacity);
    ~BindlessHeap();

    BindlessHeap(const BindlessHeap&) = delete;
    BindlessHeap& operator=(const BindlessHeap&) = delete;

    /// The capacity a device allows, or nothing when bindless is off or not supported there.
    /// NXEMU_BINDLESS=0 forces the old path, 1 asks for bindless.
    [[nodiscard]] static std::optional<VideoCommon::Bindless::Capacity> Choose(
        const Device& device);

    /// Sampled descriptors per stage a pipeline's own sets may take beside the global set
    [[nodiscard]] uint32_t PerDrawRoom() const noexcept {
        return per_draw_room;
    }

    [[nodiscard]] VkDescriptorSetLayout SetLayout() const noexcept {
        return *set_layout;
    }

    [[nodiscard]] VkDescriptorSet Set() const noexcept {
        return set;
    }

    /// Worker thread. Binds the global set at set 0 of the graphics bind point. Its layout is
    /// compatible for set 0 with every bindless pipeline, built or not.
    void Bind(vk::CommandBuffer cmdbuf) const;

    /// GPU thread. The slot of a view sampled as kind, with handle its host view for that kind.
    [[nodiscard]] uint32_t ImageSlot(uint32_t view_index, ImageKind kind, VkImageView handle) {
        if (!images.HasSlot(view_index)) [[unlikely]] {
            // Slots released by views the GPU is done with can serve again
            Reclaim();
        }
        const VideoCommon::Bindless::SlotLookup lookup = images.Acquire(view_index, kind);
        if (lookup.write) [[unlikely]] {
            writes.push_back(Write{
                .image_view = handle,
                .sampler = VK_NULL_HANDLE,
                .binding = static_cast<uint32_t>(kind),
                .slot = lookup.slot,
            });
        } else if (lookup.slot == VideoCommon::Bindless::NULL_SLOT) [[unlikely]] {
            ReportMiss();
        }
        return lookup.slot;
    }

    /// GPU thread. The slot of the host sampler a guest sampler resolves to.
    [[nodiscard]] uint32_t SamplerSlot(uint32_t sampler_index, VideoCommon::Bindless::SamplerVariant variant,
                                  VkSampler handle) {
        const VideoCommon::Bindless::SlotLookup lookup =
            samplers.Acquire(sampler_index, variant);
        if (lookup.write) [[unlikely]] {
            writes.push_back(Write{
                .image_view = VK_NULL_HANDLE,
                .sampler = handle,
                .binding = SAMPLER_BINDING,
                .slot = lookup.slot,
            });
        } else if (lookup.slot == VideoCommon::Bindless::NULL_SLOT) [[unlikely]] {
            ReportMiss();
        }
        return lookup.slot;
    }

    /// Texture cache lock held. The view is gone: its slot waits for the work recorded so far.
    void ReleaseImageView(uint32_t view_index, bool immediate);

    /// GPU thread. Fills slot 0, which draws read when no slot was left. Once.
    void SetNullDescriptors(const std::array<VkImageView, NUM_IMAGE_KINDS>& views,
                            VkSampler sampler);

    [[nodiscard]] bool HasNullDescriptors() const noexcept {
        return has_null_descriptors;
    }

    /// Every heap call but Apply and Bind happens with the texture cache lock held, which the draws
    /// hold too: the heap needs no lock of its own.
    [[nodiscard]] bool HasWrites() const noexcept {
        return !writes.empty();
    }

    /// GPU thread. The writes queued since the last call.
    [[nodiscard]] Writes TakeWrites() {
        Writes taken;
        taken.swap(writes);
        return taken;
    }

    /// Worker thread. Writes the descriptors before the commands that follow.
    void Apply(const Writes& pending);

    /// Acquisitions that found no free slot and read the null descriptors instead
    [[nodiscard]] uint64_t Misses() const noexcept {
        return images.Misses() + samplers.Misses();
    }

private:
    void Reclaim();
    /// Logs the first acquisition that found no slot left
    void ReportMiss();

    const Device& device;
    Scheduler& scheduler;
    vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout bind_layout;
    vk::DescriptorPool pool;
    vk::DescriptorSets sets;
    VkDescriptorSet set{};
    VideoCommon::Bindless::ImageSlots images;
    VideoCommon::Bindless::SamplerSlots samplers;
    Writes writes;
    // Worker only. Resize before storing pointers into infos.
    std::vector<VkDescriptorImageInfo> infos;
    std::vector<VkWriteDescriptorSet> descriptor_writes;
    uint64_t reported_misses{};
    uint32_t per_draw_room{};
    bool has_null_descriptors{};
};

} // namespace Vulkan
