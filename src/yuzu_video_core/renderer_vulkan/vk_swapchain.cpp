// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <limits>
#include <vector>

#include "common/polyfill_ranges.h"
#include "module_common/log.h"
#include "yuzu_video_core/renderer_vulkan/present_recovery.h"
#include "yuzu_video_core/renderer_vulkan/vk_swapchain.h"
#include "yuzu_video_core/vulkan_common/vk_enum_string_helper.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"
#include "vulkan/vulkan_core.h"
#include "video_settings.h"
#include "yuzu_video_core/renderer_vulkan/swapchain_formats.h"
#include "yuzu_video_core/renderer_vulkan/swapchain_present_mode.h"
#include "nxemu-os/os_settings_identifiers.h"
#include <nxemu-module-spec/base.h>
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
#include "yuzu_video_core/android/performance_hint.h"
#endif

extern IModuleSettings * g_settings;

namespace Vulkan {

namespace {

VkSurfaceFormatKHR ChooseSwapSurfaceFormat(vk::Span<VkSurfaceFormatKHR> formats) {
    if (formats.size() == 1 && formats[0].format == VK_FORMAT_UNDEFINED) {
        VkSurfaceFormatKHR format;
        format.format = VK_FORMAT_B8G8R8A8_UNORM;
        format.colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        return format;
    }
    const VkSurfaceFormatKHR* found = std::find_if(formats.begin(), formats.end(), [](const auto& format) {
        return format.format == VK_FORMAT_B8G8R8A8_UNORM &&
               format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    });
    return found != formats.end() ? *found : formats[0];
}

static VkPresentModeKHR ChooseSwapPresentMode(bool has_imm, bool has_mailbox,
                                              bool has_fifo_relaxed) {
    const bool uncapped = !g_settings->GetBool(NXOsSetting::UseSpeedLimit) &&
                          g_settings->GetBool(NXOsSetting::UncappedPresent);
    return SelectPresentMode(videoSettings.vsync_mode, uncapped, has_imm, has_mailbox,
                             has_fifo_relaxed);
}

VkExtent2D ChooseSwapExtent(const VkSurfaceCapabilitiesKHR& capabilities, uint32_t width, uint32_t height) {
    constexpr uint32_t undefined_size{std::numeric_limits<uint32_t>::max()};
    if (capabilities.currentExtent.width != undefined_size) {
        return capabilities.currentExtent;
    }
    VkExtent2D extent;
    extent.width = std::max(capabilities.minImageExtent.width,
                            std::min(capabilities.maxImageExtent.width, width));
    extent.height = std::max(capabilities.minImageExtent.height,
                             std::min(capabilities.maxImageExtent.height, height));
    return extent;
}

VkCompositeAlphaFlagBitsKHR ChooseAlphaFlags(const VkSurfaceCapabilitiesKHR& capabilities) {
    if (capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
        return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    } else if (capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
        return VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    } else {
        LOG_ERROR(Render_Vulkan, "Unknown composite alpha flags value {:#x}",
                  capabilities.supportedCompositeAlpha);
        return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    }
}

} // Anonymous namespace

Swapchain::Swapchain(VkSurfaceKHR surface_, const Device& device_, uint32_t width_, uint32_t height_)
    : surface{surface_}, device{device_} {
    Create(surface_, width_, height_);
}

Swapchain::~Swapchain() = default;

void Swapchain::Create(VkSurfaceKHR surface_, uint32_t width_, uint32_t height_) {
    is_outdated = false;
    is_suboptimal = false;
    width = width_;
    height = height_;
    surface = surface_;

    const vk::PhysicalDevice physical_device = device.GetPhysical();
    const VkSurfaceCapabilitiesKHR capabilities{physical_device.GetSurfaceCapabilitiesKHR(surface)};
    if (capabilities.maxImageExtent.width == 0 || capabilities.maxImageExtent.height == 0) {
        // The surface is temporarily unusable (for example minimized). Retire
        // the old swapchain now: it may refer to an about-to-be-released surface.
        Destroy();
        is_outdated = true;
        return;
    }

    Destroy();

    CreateSwapchain(capabilities);
    CreateSemaphores();
    ++generation;
}

Swapchain::AcquireResult Swapchain::AcquireNextImage(uint64_t timeout_ns) {
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
    const Common::Android::PerformanceHintWait hint_wait;
#endif
    const VkResult result = device.GetLogical().AcquireNextImageKHR(
        *swapchain, timeout_ns, *present_semaphores[frame_index],
        VK_NULL_HANDLE, &image_index);
    switch (result) {
    case VK_SUCCESS:
        break;
    case VK_SUBOPTIMAL_KHR:
        is_suboptimal = true;
        break;
    case VK_ERROR_OUT_OF_DATE_KHR:
        // No image was acquired, so image_index is not valid for this call.
        is_outdated = true;
        return AcquireResult::Outdated;
    case VK_TIMEOUT:
    case VK_NOT_READY:
        // The acquire semaphore was not signaled. Retrying on the next frame
        // is cheaper and safer than rebuilding an otherwise valid swapchain.
        return AcquireResult::RetryLater;
    case VK_ERROR_SURFACE_LOST_KHR:
        vk::Check(result);
        break;
    default:
        if (ClassifyPresentFailure(result) == PresentFailure::Recreate) {
            // No image was acquired. Making the swapchain again now could run out of memory too,
            // so it is made again on the next present.
            LOG_WARNING(Render_Vulkan,
                        "vkAcquireNextImageKHR returned {}, recreating the swapchain",
                        string_VkResult(result));
            is_outdated = true;
            return AcquireResult::RetryLater;
        }
        LOG_ERROR(Render_Vulkan, "vkAcquireNextImageKHR returned {}", string_VkResult(result));
        vk::Check(result);
        break;
    }

    // VK_SUBOPTIMAL_KHR is still a successful acquire. Consume the acquire
    // semaphore and present this image before recreating on the next frame.
    return AcquireResult::Acquired;
}

bool Swapchain::Present(VkSemaphore render_semaphore, uint64_t present_id) {
    const vk::Queue present_queue{device.GetPresentQueue()};
    const VkPresentIdKHR present_ids{
        .sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR,
        .pNext = nullptr,
        .swapchainCount = 1,
        .pPresentIds = &present_id,
    };
    if (present_id != 0) {
        last_present_id = present_id;
    }
    const VkPresentInfoKHR present_info{
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .pNext = present_id != 0 ? &present_ids : nullptr,
        .waitSemaphoreCount = render_semaphore ? 1U : 0U,
        .pWaitSemaphores = &render_semaphore,
        .swapchainCount = 1,
        .pSwapchains = swapchain.address(),
        .pImageIndices = &image_index,
        .pResults = nullptr,
    };
    std::scoped_lock lock{device.QueueMutex()};
    const VkResult result = present_queue.Present(present_info);
    switch (result) {
    case VK_SUCCESS:
        break;
    case VK_SUBOPTIMAL_KHR:
        LOG_DEBUG(Render_Vulkan, "Suboptimal swapchain");
#ifndef ANDROID
        is_suboptimal = true;
#endif
        break;
    case VK_ERROR_OUT_OF_DATE_KHR:
        is_outdated = true;
        break;
    case VK_ERROR_SURFACE_LOST_KHR:
        vk::Check(result);
        break;
    default:
        if (ClassifyPresentFailure(result) == PresentFailure::Recreate) {
            // The present may not have been queued: its image can stay acquired and its
            // semaphore signaled. A new swapchain lets go of both.
            LOG_WARNING(Render_Vulkan, "vkQueuePresentKHR returned {}, recreating the swapchain",
                        string_VkResult(result));
            is_outdated = true;
            break;
        }
        LOG_CRITICAL(Render_Vulkan, "Failed to present with error {}", string_VkResult(result));
        vk::Check(result);
        break;
    }
    ++frame_index;
    if (frame_index >= image_count) {
        frame_index = 0;
    }
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
}

bool Swapchain::CanTimePresents() const {
    return device.CanWaitForPresents() && (present_mode == VK_PRESENT_MODE_FIFO_KHR ||
                                           present_mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR);
}

bool Swapchain::WaitForPresent(uint64_t present_id) {
    // In slices, as the swapchain can only be destroyed between two waits
    constexpr uint64_t SliceNs = 20'000'000;
    for (uint32_t slice = 0; slice < 10 && !destroying.load(); ++slice) {
        std::scoped_lock lock{wait_mutex};
        if (!swapchain || present_id < first_present_id) {
            return false;
        }
        const VkResult result =
            device.GetLogical().WaitForPresentKHR(*swapchain, present_id, SliceNs);
        if (result != VK_TIMEOUT) {
            return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
        }
    }
    return false;
}

void Swapchain::CreateSwapchain(const VkSurfaceCapabilitiesKHR& capabilities) {
    const vk::PhysicalDevice physical_device{device.GetPhysical()};
    const std::vector<VkSurfaceFormatKHR> formats{physical_device.GetSurfaceFormatsKHR(surface)};
    const std::vector<VkPresentModeKHR> present_modes = physical_device.GetSurfacePresentModesKHR(surface);
    has_mailbox = std::find(present_modes.begin(), present_modes.end(),
                            VK_PRESENT_MODE_MAILBOX_KHR) != present_modes.end();
    has_imm = std::find(present_modes.begin(), present_modes.end(),
                        VK_PRESENT_MODE_IMMEDIATE_KHR) != present_modes.end();
    has_fifo_relaxed = std::find(present_modes.begin(), present_modes.end(),
                                 VK_PRESENT_MODE_FIFO_RELAXED_KHR) != present_modes.end();

    const VkCompositeAlphaFlagBitsKHR alpha_flags{ChooseAlphaFlags(capabilities)};
    surface_format = ChooseSwapSurfaceFormat(formats);
    present_mode = ChooseSwapPresentMode(has_imm, has_mailbox, has_fifo_relaxed);

    uint32_t requested_image_count{capabilities.minImageCount + 1};
    // Ensure Triple buffering if possible.
    if (capabilities.maxImageCount > 0) {
        if (requested_image_count > capabilities.maxImageCount) {
            requested_image_count = capabilities.maxImageCount;
        } else {
            requested_image_count =
                std::max(requested_image_count, std::min(3U, capabilities.maxImageCount));
        }
    } else {
        requested_image_count = std::max(requested_image_count, 3U);
    }
    VkSwapchainCreateInfoKHR swapchain_ci{
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .pNext = nullptr,
        .flags = 0,
        .surface = surface,
        .minImageCount = requested_image_count,
        .imageFormat = surface_format.format,
        .imageColorSpace = surface_format.colorSpace,
        .imageExtent = {},
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
#ifdef ANDROID
        // On Android, do not allow surface rotation to deviate from the frontend.
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
#else
        .preTransform = capabilities.currentTransform,
#endif
        .compositeAlpha = alpha_flags,
        .presentMode = present_mode,
        .clipped = VK_FALSE,
        .oldSwapchain = nullptr,
    };
    const uint32_t graphics_family{device.GetGraphicsFamily()};
    const uint32_t present_family{device.GetPresentFamily()};
    const std::array<uint32_t, 2> queue_indices{graphics_family, present_family};
    if (graphics_family != present_family) {
        swapchain_ci.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        swapchain_ci.queueFamilyIndexCount = static_cast<uint32_t>(queue_indices.size());
        swapchain_ci.pQueueFamilyIndices = queue_indices.data();
    }
    // The base format must be in the list, and an sRGB view must keep the image's channel order
    // (RGBA on Android, and whatever ChooseSwapSurfaceFormat fell back to)
    const auto view_formats = SwapchainViewFormats(swapchain_ci.imageFormat);
    VkImageFormatListCreateInfo format_list{
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR,
        .pNext = nullptr,
        .viewFormatCount = static_cast<uint32_t>(view_formats.size()),
        .pViewFormats = view_formats.data(),
    };
    if (view_formats[1] != VK_FORMAT_UNDEFINED && device.IsKhrSwapchainMutableFormatEnabled()) {
        format_list.pNext = std::exchange(swapchain_ci.pNext, &format_list);
        swapchain_ci.flags |= VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
    }
    // Request the size again to reduce the possibility of a TOCTOU race condition.
    const VkSurfaceCapabilitiesKHR updated_capabilities = physical_device.GetSurfaceCapabilitiesKHR(surface);
    swapchain_ci.imageExtent = ChooseSwapExtent(updated_capabilities, width, height);
    // Don't add code within this and the swapchain creation.
    {
        std::scoped_lock lock{wait_mutex};
        swapchain = device.GetLogical().CreateSwapchainKHR(swapchain_ci);
    }

    extent = swapchain_ci.imageExtent;

    images = swapchain.GetImages();
    image_count = static_cast<uint32_t>(images.size());
    LOG_INFO(Render_Vulkan, "Swapchain {}x{}, {} images (requested {}), {}, mailbox={}, immediate={}",
             extent.width, extent.height, image_count, requested_image_count,
             string_VkPresentModeKHR(present_mode), has_mailbox, has_imm);
    image_view_format = SwapchainImageViewFormat(swapchain_ci.imageFormat);
}

void Swapchain::CreateSemaphores() {
    present_semaphores.resize(image_count);
    std::ranges::generate(present_semaphores,
                          [this] { return device.GetLogical().CreateSemaphore(); });
    render_semaphores.resize(image_count);
    std::ranges::generate(render_semaphores,
                          [this] { return device.GetLogical().CreateSemaphore(); });
}

void Swapchain::Destroy() {
    frame_index = 0;
    present_semaphores.clear();
    // Present may have skipped consuming a semaphore on OUT_OF_DATE. Never
    // carry binary render semaphore state into a different swapchain.
    render_semaphores.clear();
    images.clear();
    // The thread that waits for an image must be done with the swapchain
    destroying.store(true);
    std::scoped_lock lock{wait_mutex};
    first_present_id = last_present_id + 1;
    // image_count keeps the last value: the presentation resources sized by it
    // must not be rebuilt for a swapchain that is only gone while minimized.
    swapchain.reset();
    destroying.store(false);
}

bool Swapchain::NeedsPresentModeUpdate() const {
    const VkPresentModeKHR requested_mode = ChooseSwapPresentMode(has_imm, has_mailbox, has_fifo_relaxed);
    return present_mode != requested_mode;
}

} // namespace Vulkan
