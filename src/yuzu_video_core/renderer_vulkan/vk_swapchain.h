// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <mutex>
#include <vector>

#include <cstdint>
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Layout {
struct FramebufferLayout;
}

namespace Vulkan {

class Device;

class Swapchain {
public:
    enum class AcquireResult { Acquired, Outdated, RetryLater };
    explicit Swapchain(VkSurfaceKHR surface, const Device& device, uint32_t width, uint32_t height);
    ~Swapchain();

    /// Creates (or recreates) the swapchain with a given size.
    void Create(VkSurfaceKHR surface, uint32_t width, uint32_t height);

    /// Acquires an image without blocking the present worker indefinitely.
    AcquireResult AcquireNextImage(uint64_t timeout_ns);

    /// Presents the rendered image to the swapchain. WaitForPresent can wait for an image with an
    /// id, which must be above the ids before it.
    bool Present(VkSemaphore render_semaphore, uint64_t present_id = 0);

    /// Returns true when the images wait for the refresh of a display that tells when it shows them.
    bool CanTimePresents() const;

    /// Any thread: waits until the image with this id is shown. Returns false if that is unknown.
    bool WaitForPresent(uint64_t present_id);

    /// Returns true when the swapchain needs to be recreated.
    bool NeedsRecreation() const {
        return IsOutDated() || IsSubOptimal() || NeedsPresentModeUpdate();
    }

    /// Returns true when the swapchain is outdated.
    bool IsOutDated() const {
        return is_outdated;
    }

    /// Returns true when the swapchain is suboptimal.
    bool IsSubOptimal() const {
        return is_suboptimal;
    }

    /// Makes the next present recreate the swapchain
    void MarkOutdated() {
        is_outdated = true;
    }

    /// Changes each time a swapchain is made
    uint64_t GetGeneration() const {
        return generation;
    }

    /// Returns false while the surface cannot hold a swapchain (for example minimized).
    bool IsCreated() const {
        return static_cast<bool>(swapchain);
    }

    VkExtent2D GetSize() const {
        return extent;
    }

    std::size_t GetImageCount() const {
        return image_count;
    }

    std::size_t GetImageIndex() const {
        return image_index;
    }

    VkImage GetImageIndex(std::size_t index) const {
        return images[index];
    }

    VkImage CurrentImage() const {
        return images[image_index];
    }

    VkFormat GetImageViewFormat() const {
        return image_view_format;
    }

    VkFormat GetImageFormat() const {
        return surface_format.format;
    }

    VkSemaphore CurrentPresentSemaphore() const {
        return *present_semaphores[frame_index];
    }

    VkSemaphore CurrentRenderSemaphore() const {
        // The next submit waits on this image's acquire semaphore before
        // signaling this semaphore again. A frame fence does not cover present.
        return *render_semaphores[image_index];
    }

    uint32_t GetWidth() const {
        return width;
    }

    uint32_t GetHeight() const {
        return height;
    }

    VkExtent2D GetExtent() const {
        return extent;
    }

private:
    void CreateSwapchain(const VkSurfaceCapabilitiesKHR& capabilities);
    void CreateSemaphores();

    void Destroy();

    bool NeedsPresentModeUpdate() const;

    VkSurfaceKHR surface;
    const Device& device;

    vk::SwapchainKHR swapchain;
    /// Held by WaitForPresent, which allows the other uses of the swapchain but not to destroy it
    std::mutex wait_mutex;
    /// Set while a thread wants wait_mutex to destroy the swapchain
    std::atomic<bool> destroying{};
    /// Ids below this one were given to an older swapchain, under wait_mutex
    uint64_t first_present_id{};
    uint64_t last_present_id{};

    std::size_t image_count{};
    std::vector<VkImage> images;
    std::vector<vk::Semaphore> present_semaphores;
    std::vector<vk::Semaphore> render_semaphores;

    uint32_t width;
    uint32_t height;

    uint32_t image_index{};
    uint32_t frame_index{};
    uint64_t generation{};

    // Known before any swapchain exists: frames can be rendered while the
    // surface cannot hold one yet (for example a window started minimized).
#ifdef ANDROID
    VkFormat image_view_format{VK_FORMAT_R8G8B8A8_UNORM};
#else
    VkFormat image_view_format{VK_FORMAT_B8G8R8A8_UNORM};
#endif
    VkExtent2D extent{};
    VkPresentModeKHR present_mode{};
    VkSurfaceFormatKHR surface_format{};
    bool has_imm{false};
    bool has_mailbox{false};
    bool has_fifo_relaxed{false};

    bool is_outdated{};
    bool is_suboptimal{};
};

} // namespace Vulkan
