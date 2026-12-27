// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <unordered_map>

#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

struct RenderPassKey {
    bool operator==(const RenderPassKey&) const noexcept = default;

    std::array<VideoCore::Surface::PixelFormat, 8> color_formats;
    VideoCore::Surface::PixelFormat depth_format;
    VkSampleCountFlagBits samples;
    uint32_t color_scratch_mask{};
    /// Attachments cleared as the pass begins: a bit per color slot, then depth and stencil
    uint32_t clear_mask{};
    static constexpr uint32_t CLEAR_DEPTH = 1U << 8;
    static constexpr uint32_t CLEAR_STENCIL = 1U << 9;
    // TIR: render to multisample colors, resolve into single-sample targets.
    bool resolve_color{};
    // TIR on devices with mixed samples: draw to the single-sample targets themselves.
    bool mixed_samples{};
};

} // namespace Vulkan

namespace std {
template <>
struct hash<Vulkan::RenderPassKey> {
    [[nodiscard]] size_t operator()(const Vulkan::RenderPassKey& key) const noexcept {
        size_t value = static_cast<size_t>(key.depth_format) << 48;
        value ^= static_cast<size_t>(key.samples) << 52;
        for (size_t i = 0; i < key.color_formats.size(); ++i) {
            value ^= static_cast<size_t>(key.color_formats[i]) << (i * 6);
        }
        value ^= static_cast<size_t>(key.color_scratch_mask) << 56;
        value ^= static_cast<size_t>(key.resolve_color) << 55;
        value ^= static_cast<size_t>(key.mixed_samples) << 54;
        value ^= static_cast<size_t>(key.clear_mask) * 0x9E3779B97F4A7C15ULL;
        return value;
    }
};
} // namespace std

namespace Vulkan {

class Device;

class RenderPassCache {
public:
    explicit RenderPassCache(const Device& device_);

    VkRenderPass Get(const RenderPassKey& key);

private:
    const Device* device{};
    std::unordered_map<RenderPassKey, vk::RenderPass> cache;
    std::mutex mutex;
};

} // namespace Vulkan
