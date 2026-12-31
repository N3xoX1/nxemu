// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <queue>

#include <cstdint>
#include "common/polyfill_thread.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Core::Frontend {
class EmuWindow;
} // namespace Core::Frontend

namespace Vulkan {

class Device;
class Display;
class Scheduler;
class Swapchain;

struct Frame {
    uint32_t frame_interval_ns{};
    uint32_t width{};
    uint32_t height{};
    vk::Image image;
    vk::ImageView image_view;
    vk::Framebuffer framebuffer;
    vk::Framebuffer watermark_framebuffer;
    vk::ImageView composite_view;
    vk::DescriptorPool composite_pool;
    VkDescriptorSet composite_set{};
    vk::CommandBuffer cmdbuf;
    vk::Semaphore render_ready;
    vk::Fence present_done;
};

class PresentManager {
public:
    PresentManager(Core::Frontend::EmuWindow& render_window, const Device& device,
                   MemoryAllocator& memory_allocator, Scheduler& scheduler, Display& display);
    ~PresentManager();

    /// Returns the last used presentation frame
    Frame* GetRenderFrame();

    /// Submits the frame with its render-ready semaphore and queues presentation.
    void Present(Frame* frame);

    /// Recreates the present frame to match the provided parameters
    void RecreateFrame(Frame* frame, uint32_t width, uint32_t height, VkFormat image_view_format,
                       VkRenderPass rd);

    /// Waits for the present thread to finish presenting all queued frames.
    void WaitPresent();

private:
    void PresentThread(std::stop_token token);
    void RethrowPresentError() const;

    /// Hands a frame to the display, and to the free queue the frame the
    /// display gives back.
    void CopyToSwapchain(Frame* frame);

    void SetImageCount();

private:
    Core::Frontend::EmuWindow& render_window;
    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;
    Display& display;
    const Swapchain& swapchain;
    vk::CommandPool cmdpool;
    std::vector<Frame> frames;
    std::queue<Frame*> present_queue;
    std::queue<Frame*> free_queue;
    std::condition_variable_any frame_cv;
    std::condition_variable free_cv;
    std::mutex swapchain_mutex;
    std::mutex queue_mutex;
    std::mutex free_mutex;
    std::jthread present_thread;
    std::exception_ptr present_error;
    std::atomic<bool> present_failed{false};
    bool use_present_thread;
    std::size_t image_count{};
};

} // namespace Vulkan
