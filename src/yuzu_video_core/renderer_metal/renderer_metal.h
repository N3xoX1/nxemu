// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <unordered_set>
#include <atomic>
#include <array>
#include <chrono>
#include <memory>
#include <optional>

#include "common/scratch_buffer.h"
#include <string>

#include "yuzu_video_core/incomplete_frame_hold.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/metal_common/metal_memory_allocator.h"
#include "yuzu_video_core/metal_common/metal_wrapper.h"
#include "yuzu_video_core/renderer_base.h"
#include "yuzu_video_core/renderer_metal/mtl_blit_screen.h"
#include "yuzu_video_core/renderer_metal/mtl_rasterizer.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_metal/mtl_display_bridge.h"

namespace Core::Frontend {
class EmuWindow;
} // namespace Core::Frontend

namespace Vulkan {
class Display;
}

namespace Metal {
class RendererMetal final : public VideoCore::RendererBase {
public:
    explicit RendererMetal(Core::Frontend::EmuWindow& emu_window,
                           Tegra::MaxwellDeviceMemoryManager& device_memory, Tegra::GPU& gpu,
                           Vulkan::Display& display);
    ~RendererMetal() override;

    void Composite(std::span<const Tegra::FramebufferConfig> framebuffers) override;

    std::vector<uint8_t> GetAppletCaptureBuffer() override;

    void RenderCaptureLayer(std::span<const Tegra::FramebufferConfig> framebuffers);

    /// Renders the frame at the requested screenshot layout and hands it back as BGRA8.
    void RenderScreenshot(std::span<const Tegra::FramebufferConfig> framebuffers);

    VideoCore::RasterizerInterface* ReadRasterizer() override {
        return &m_rasterizer;
    }

    [[nodiscard]] std::string GetDeviceVendor() const override {
        return m_device.GetVendorName();
    }

private:
    /// Uploads the guest framebuffer straight from device memory. Fallback for
    /// when the guest's final image is not a render target the texture cache
    /// knows about, which is the common case for display-controller compositing.
    [[nodiscard]] MTL::Texture* UploadFramebuffer(const Tegra::FramebufferConfig& config);
    void RenderCaptureLayerLocked(std::span<const Tegra::FramebufferConfig> framebuffers);

    struct Layer {
        MTL::Texture* source;
        Common::Rectangle<float> crop;
    };
    /// Image of a composited layer and the part of it to show, when there is one
    [[nodiscard]] std::optional<Layer> ResolveLayer(const Tegra::FramebufferConfig& config);

    Tegra::GPU& m_gpu;

    Device m_device;
    MemoryAllocator m_memory_allocator;
    Scheduler m_scheduler;
    StagingBufferPool m_staging_pool;
    DisplayBridge m_bridge;

    RasterizerMetal m_rasterizer;
    BlitScreen m_blit_screen;

    Tegra::MaxwellDeviceMemoryManager& m_device_memory;

    /// Reused across frames, only reallocated when the layout changes.
    /// Guest-side bytes, read out of device memory before unswizzling.
    Common::ScratchBuffer<uint8_t> m_framebuffer_source;
    /// Linear bytes handed to Metal.
    Common::ScratchBuffer<uint8_t> m_framebuffer_staging;

    /// The composited frame at capture resolution, kept so the applet capture
    /// service has something to read once it has asked at least once. The frame
    /// itself is gone by the time the service gets there.
    std::mutex m_capture_mutex;
    Owned<MTL::Texture> m_capture_texture;
    Owned<MTL::Buffer> m_capture_readback;
    /// Last composited framebuffer configs, used to render the capture layer
    /// synchronously on the first GetAppletCaptureBuffer() call without paying
    /// for a second full-screen render on every frame before an applet opens.
    std::vector<Tegra::FramebufferConfig> m_last_framebuffers;
    std::atomic<bool> m_capture_requested{false};

    Owned<MTL::Texture> m_screenshot_texture;
    Owned<MTL::Buffer> m_screenshot_readback;
    uint32_t m_screenshot_width{};
    uint32_t m_screenshot_height{};

    /// Upload targets for the non-accelerated present path, used in rotation:
    /// replaceRegion writes from the CPU while the previous frame's present
    /// blit may still be sampling, so one texture cannot be reused every frame.
    static constexpr size_t FRAMEBUFFER_SLOTS = 3;
    std::array<Owned<MTL::Texture>, FRAMEBUFFER_SLOTS> m_framebuffer_textures;
    size_t m_framebuffer_slot{};
    uint32_t m_framebuffer_width{};
    uint32_t m_framebuffer_height{};
    MTL::PixelFormat m_framebuffer_format{MTL::PixelFormatInvalid};

    VideoCommon::IncompleteFrameHold m_incomplete_frames;
};

} // namespace Metal
