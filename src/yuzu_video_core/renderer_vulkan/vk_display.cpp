// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>

#include "common/scope_exit.h"
#include "module_common/log.h"
#include "video_settings.h"
#include "yuzu_video_core/display_pace.h"
#include "yuzu_video_core/host_shaders/blit_color_float_frag_spv.h"
#include "yuzu_video_core/host_shaders/full_screen_triangle_vert_spv.h"
#include "yuzu_video_core/renderer_vulkan/present/util.h"
#include "yuzu_video_core/renderer_vulkan/renderer_vulkan.h"
#include "yuzu_video_core/renderer_vulkan/vk_display.h"
#include "yuzu_video_core/renderer_vulkan/vk_present_manager.h"
#include "yuzu_video_core/renderer_vulkan/vk_shader_util.h"
#include "yuzu_video_core/vulkan_common/vk_enum_string_helper.h"
#include "yuzu_video_core/vulkan_common/vulkan_debug_callback.h"
#include "yuzu_video_core/vulkan_common/vulkan_instance.h"
#include "yuzu_video_core/vulkan_common/vulkan_library.h"
#include "yuzu_video_core/vulkan_common/vulkan_surface.h"

namespace Vulkan {

namespace {

constexpr VkFormat InterfaceFormat = VK_FORMAT_R8G8B8A8_UNORM;

constexpr std::chrono::milliseconds GameFrameTimeout{100};

constexpr VkImageSubresourceRange ColorRange{
    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
    .baseMipLevel = 0,
    .levelCount = 1,
    .baseArrayLayer = 0,
    .layerCount = 1,
};

constexpr VkImageSubresourceLayers ColorLayers{
    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
    .mipLevel = 0,
    .baseArrayLayer = 0,
    .layerCount = 1,
};

/// Push constants of full_screen_triangle.vert.
struct TriangleConstants {
    std::array<float, 2> tex_scale{1.0f, 1.0f};
    std::array<float, 2> tex_offset{0.0f, 0.0f};
};

/// A fence reset for a submission that failed would never be signaled.
vk::Fence CreateSignaledFence(const Device& device) {
    return device.GetLogical().CreateFence({
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    });
}

bool CanBlitToSwapchain(const vk::PhysicalDevice& physical_device, VkFormat format) {
    const VkFormatProperties props{physical_device.GetFormatProperties(format)};
    return (props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;
}

VkImageMemoryBarrier Barrier(VkImage image, VkAccessFlags src_access, VkAccessFlags dst_access,
                             VkImageLayout old_layout, VkImageLayout new_layout) {
    return VkImageMemoryBarrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = ColorRange,
    };
}

VkOffset3D Corner(int32_t x, int32_t y) {
    return VkOffset3D{.x = x, .y = y, .z = 0};
}

VkOffset3D FarCorner(int32_t x, int32_t y) {
    return VkOffset3D{.x = x, .y = y, .z = 1};
}

} // Anonymous namespace

Display::Display(const WindowSystemInfo& window, Core::Frontend::GraphicsContext* context,
                 uint32_t width, uint32_t height)
    : library(OpenLibrary(context)),
      instance(CreateInstance(*library, dld, VK_API_VERSION_1_1, window.type,
                              videoSettings.renderer_debug)),
      debug_messenger(videoSettings.renderer_debug ? CreateDebugUtilsCallback(instance)
                                                   : vk::DebugUtilsMessenger{}),
      surface(CreateSurface(instance, window)), device(CreateDevice(instance, dld, *surface)),
      memory_allocator(device), swapchain(*surface, device, width, height), window_info(window),
      presented_window(window.render_surface),
      blit_supported(CanBlitToSwapchain(device.GetPhysical(), swapchain.GetImageViewFormat())) {
    const vk::Device& logical = device.GetLogical();
    cmdpool = logical.CreateCommandPool({
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags =
            VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = device.GetGraphicsFamily(),
    });
    const vk::CommandBuffers cmdbufs = cmdpool.Allocate(slots.size());
    for (std::size_t i = 0; i < slots.size(); ++i) {
        slots[i].cmdbuf = vk::CommandBuffer{cmdbufs[i], device.GetDispatchLoader()};
        slots[i].done = logical.CreateFence({
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        });
    }
}

Display::~Display() {
    std::scoped_lock lock{present_mutex, device.QueueMutex()};
    void(device.GetLogical().WaitIdle());
}

Frame* Display::Present(Frame* frame, const WindowSystemInfo& window, bool* presented) {
    interface_resizing.wait(true);
    std::scoped_lock lock{present_mutex};
    window_info = window;

    Frame* reusable = frame;
    if (interface_attached) {
        {
            std::scoped_lock interface_lock{interface_mutex};
            reusable = std::exchange(game_frame, frame);
        }
        if (reusable != nullptr) {
            // Presents that came without a frame of the game may still read it.
            WaitFrameReaders(reusable);
        }
    }
    bool submitted = false;
    const bool success = PresentLocked(frame, true, &submitted);
    if (!submitted && !device.IsLost()) {
        // A skipped WSI present still has a binary render_ready semaphore
        // signaled by the scheduler. Consume it before this frame can be reused.
        ConsumeDroppedFrame(frame);
    }
    if (presented) {
        *presented = success;
    }
    {
        std::scoped_lock interface_lock{interface_mutex};
        last_game_present = std::chrono::steady_clock::now();
    }
    return reusable;
}

void Display::ReleaseFrame() {
    std::scoped_lock lock{present_mutex};
    if (game_frame != nullptr) {
        WaitFrameReaders(game_frame);
        std::scoped_lock interface_lock{interface_mutex};
        game_frame = nullptr;
    }
}

void Display::AttachInterface() {
    std::scoped_lock lock{present_mutex};
    if (!interface_attached) {
        CreateInterfaceObjects();
        interface_attached = true;
    }
}

VkCommandBuffer Display::BeginInterfaceFrame(uint32_t width, uint32_t height, VkImage& image) {
    // The previous frame of the interface has to be done before its command
    // buffer is recorded again.
    WaitInterfaceIdle();

    if (interface_extent.width != width || interface_extent.height != height) {
        interface_resizing = true;
        SCOPE_EXIT {
            interface_resizing = false;
            interface_resizing.notify_all();
        };
        std::scoped_lock lock{present_mutex};
        CreateInterfaceTargets(width, height);
    }
    image = *interface_targets[interface_back].image;
    interface_cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });
    // Discard the old contents only after earlier composites have finished
    // sampling this back target. Queue submission order alone does not order
    // fragment reads against transfer writes in a later submission.
    interface_cmdbuf.PipelineBarrier(
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
        Barrier(image, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
    return *interface_cmdbuf;
}

void Display::WaitInterfaceIdle() {
    if (interface_submission_pending) {
        if (interface_done.Wait() == VK_ERROR_DEVICE_LOST) {
            device.ReportLoss();
        }
        interface_submission_pending = false;
    }
}

void Display::EndInterfaceFrame(const DisplayArea* area) {
    interface_cmdbuf.End();
    if (device.IsLost()) {
        return;
    }
    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = interface_cmdbuf.address(),
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    {
        std::scoped_lock lock{device.QueueMutex()};
        // Leave the fence signalled if starting/recording the frame fails.
        interface_done.Reset();
        vk::Check(device.GetGraphicsQueue().Submit(submit_info, *interface_done));
        // A failed submit leaves the reset fence unsignalled. Teardown must
        // only wait for work that was actually submitted successfully.
        interface_submission_pending = true;
    }

    // Presents recorded from here on read the frame just submitted, and the
    // queue runs them after it.
    std::unique_lock interface_lock{interface_mutex};
    interface_back = 1 - interface_back;
    interface_ready = true;
    game_visible = area != nullptr;
    if (area != nullptr) {
        game_area = *area;
    }
    // The next frame of the game shows this one. Waiting for it here would hold
    // back the keys and the controllers, which this thread reads.
    if (GameIsPresenting()) {
        return;
    }
    interface_lock.unlock();

    // A present is running: the same goes for it.
    std::unique_lock lock{present_mutex, std::try_to_lock};
    if (lock.owns_lock()) {
        PresentLocked(game_frame, false);
    }
}

bool Display::GameIsPresenting() const {
    return game_frame != nullptr &&
           std::chrono::steady_clock::now() - last_game_present < GameFrameTimeout;
}

void Display::WaitFrameReaders(const Frame* frame) {
    for (PresentSlot& slot : slots) {
        if (slot.sampled_game_frame == frame) {
            if (slot.done.Wait() == VK_ERROR_DEVICE_LOST) {
                device.ReportLoss();
            }
            slot.sampled_game_frame = nullptr;
        }
    }
}

void Display::ConsumeDroppedFrame(Frame* frame) {
    // Rendering and presentation use a binary semaphore per frame. If there
    // is no available surface, a no-op queue submission must consume the
    // render signal before the producer can signal it for another frame.
    constexpr VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSemaphore wait_semaphore = *frame->render_ready;
    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &wait_semaphore,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 0,
        .pCommandBuffers = nullptr,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    std::scoped_lock queue_lock{device.QueueMutex()};
    frame->present_done.Reset();
    const VkResult result = device.GetGraphicsQueue().Submit(submit_info, *frame->present_done);
    if (result != VK_SUCCESS) {
        frame->present_done = CreateSignaledFence(device);
    }
    if (result == VK_ERROR_DEVICE_LOST) {
        // Like a lost present, keep running without a picture.
        device.ReportLoss();
        return;
    }
    vk::Check(result);
}

bool Display::PresentLocked(Frame* frame, bool fresh, bool* submitted) {
    const void* window = window_info.render_surface;
    if (window == nullptr || device.IsLost()) {
        presented_window = nullptr;
        return false;
    }
    if (frame == nullptr && !interface_ready) {
        return false;
    }

    try {
        if (window != presented_window) {
            // Keep the old surface alive until its swapchain and in-flight
            // presentations have been retired.
            vk::SurfaceKHR replacement = CreateSurface(instance, window_info);
            RecreateSwapchain(swapchain.GetWidth(), swapchain.GetHeight(), *replacement);
            surface = std::move(replacement);
            presented_window = window;
        }
        return PresentImage(frame, fresh, submitted);
    } catch (const vk::Exception& except) {
        switch (except.GetResult()) {
        case VK_ERROR_SURFACE_LOST_KHR:
        case VK_ERROR_INITIALIZATION_FAILED:
            presented_window = nullptr;
            break;
        case VK_ERROR_DEVICE_LOST:
            // Nothing can be shown anymore, so the frame is dropped.
            device.ReportLoss();
            break;
        default:
            throw;
        }
    }
    return false;
}

bool Display::PresentImage(Frame* frame, bool fresh, bool* submitted) {
    // With an interface the swapchain covers the window; alone, the game is
    // the only thing in it and its frames set the size.
    const bool composite = interface_attached && interface_extent.width != 0;
    const uint32_t width = composite ? interface_extent.width : frame->width;
    const uint32_t height = composite ? interface_extent.height : frame->height;

    if (swapchain.NeedsRecreation() || swapchain.GetWidth() != width ||
        swapchain.GetHeight() != height) {
        RecreateSwapchain(width, height);
    }
    if (swapchain.IsOutDated() || !swapchain.IsCreated()) {
        return false;
    }
    // A surface may be minimized or its compositor may stop acquiring for a
    // while. Never hold the presentation thread in an unbounded WSI wait.
    // Interface-only presents run on the UI thread at about the refresh rate;
    // allow a little more than one 60 Hz refresh before dropping one, so a
    // FIFO compositor does not drop every other interface frame.
    constexpr uint64_t GameAcquireTimeoutNs = 50'000'000ULL;
    constexpr uint64_t UiAcquireTimeoutNs = 20'000'000ULL;
    bool acquired = false;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        switch (swapchain.AcquireNextImage(fresh ? GameAcquireTimeoutNs : UiAcquireTimeoutNs)) {
        case Swapchain::AcquireResult::Acquired:
            acquired = true;
            acquire_timeouts.OnAcquired();
            break;
        case Swapchain::AcquireResult::RetryLater:
            if (acquire_timeouts.OnTimeout(std::chrono::steady_clock::now(),
                                           swapchain.GetGeneration())) {
                // No image for a while on this swapchain: the presentation engine may be
                // holding them for good. Retire it; the next present makes a new one.
                LOG_WARNING(Render_Vulkan, "No swapchain image acquired for a while, recreating");
                swapchain.MarkOutdated();
            }
            return false;
        case Swapchain::AcquireResult::Outdated:
            RecreateSwapchain(width, height);
            if (swapchain.IsOutDated() || !swapchain.IsCreated()) {
                return false;
            }
            break;
        }
        if (acquired) {
            break;
        }
    }
    if (!acquired) {
        return false;
    }

    PresentSlot* slot = nullptr;
    if (!fresh) {
        slot = &slots[next_slot];
        next_slot = (next_slot + 1) % slots.size();
        vk::Check(slot->done.Wait());
        slot->sampled_game_frame = nullptr;
    }
    const vk::CommandBuffer cmdbuf{fresh ? frame->cmdbuf : slot->cmdbuf};
    cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });
    // The interface may draw into the target read here as soon as it has shown
    // the other one, so it has to wait until this present is submitted.
    std::unique_lock interface_lock{interface_mutex};
    bool reads_game = false;
    if (composite) {
        reads_game = RecordComposite(cmdbuf, frame, swapchain.CurrentImage());
    } else {
        RecordGameOnly(cmdbuf, frame, swapchain.CurrentImage());
    }
    cmdbuf.End();

    const VkSemaphore present_semaphore = swapchain.CurrentPresentSemaphore();
    const VkSemaphore render_semaphore = swapchain.CurrentRenderSemaphore();
    // Only the first present of a frame waits for the game to finish drawing it.
    const std::array wait_semaphores{present_semaphore,
                                     fresh ? *frame->render_ready : VkSemaphore{}};
    static constexpr std::array<VkPipelineStageFlags, 2> wait_stage_masks{
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    };
    // Only the frames of the game come at the pace of the emulated display
    const bool timed = fresh && swapchain.CanTimePresents();
    const uint64_t present_id = timed ? ++last_present_id : 0;
    const std::array signal_semaphores{render_semaphore, present_timer.ReadySemaphore()};
    const bool signal_ready = timed && signal_semaphores[1] != VkSemaphore{};
    // The binary semaphores ignore their values
    const std::array<uint64_t, 2> wait_values{};
    const std::array<uint64_t, 2> signal_values{0, present_id};
    const VkTimelineSemaphoreSubmitInfo timeline_info{
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreValueCount = 2,
        .pWaitSemaphoreValues = wait_values.data(),
        .signalSemaphoreValueCount = 2,
        .pSignalSemaphoreValues = signal_values.data(),
    };
    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = signal_ready ? &timeline_info : nullptr,
        .waitSemaphoreCount = fresh ? 2U : 1U,
        .pWaitSemaphores = wait_semaphores.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = 1,
        .pCommandBuffers = cmdbuf.address(),
        .signalSemaphoreCount = signal_ready ? 2U : 1U,
        .pSignalSemaphores = signal_semaphores.data(),
    };
    {
        std::scoped_lock submit_lock{device.QueueMutex()};
        const VkFence done = fresh ? *frame->present_done : *slot->done;
        // Do not reset a fence until an actual submission is ready. A missing
        // surface, failed acquire or rebuild must leave the previous fence
        // signaled so the producer cannot block on work never queued.
        if (fresh) {
            frame->present_done.Reset();
        } else {
            slot->done.Reset();
        }
        const VkResult result = device.GetGraphicsQueue().Submit(submit_info, done);
        if (result != VK_SUCCESS) {
            (fresh ? frame->present_done : slot->done) = CreateSignaledFence(device);
        }
        switch (result) {
        case VK_SUCCESS:
            if (submitted) {
                *submitted = true;
            }
            // Only a queued read has to finish before the game frame is reused.
            if (slot && reads_game) {
                slot->sampled_game_frame = frame;
            }
            break;
        default:
            switch (ClassifyPresentFailure(result)) {
            case PresentFailure::Recreate:
                // Not queued: the acquired image and the signaled acquire semaphore are still
                // held, and the next acquire would reuse that semaphore. A new swapchain lets
                // go of both. The caller consumes the frame's render_ready semaphore.
                LOG_WARNING(Render_Vulkan, "Present submit returned {}, recreating the swapchain",
                            string_VkResult(result));
                swapchain.MarkOutdated();
                return false;
            case PresentFailure::DeviceLost:
                device.ReportLoss();
                [[fallthrough]];
            case PresentFailure::Raise:
                vk::Check(result);
                break;
            }
            break;
        }
    }
    interface_lock.unlock();
    const bool presented = swapchain.Present(render_semaphore, present_id);
    if (timed && presented) {
        present_timer.Presented(present_id);
    } else if (fresh) {
        VideoCore::display_pace.Stop();
    }

    return presented;
}

void Display::RecordGameOnly(vk::CommandBuffer cmdbuf, Frame* frame, VkImage image) {
    const VkExtent2D extent = swapchain.GetExtent();
    const std::array pre_barriers{
        Barrier(image, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
        Barrier(*frame->image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
    };
    const std::array post_barriers{
        Barrier(image, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR),
        Barrier(*frame->image, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
    };

    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, {},
                           {}, {}, pre_barriers);
    if (blit_supported) {
        cmdbuf.BlitImage(
            *frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VkImageBlit{
                .srcSubresource = ColorLayers,
                .srcOffsets = {Corner(0, 0), FarCorner(static_cast<int32_t>(frame->width),
                                                       static_cast<int32_t>(frame->height))},
                .dstSubresource = ColorLayers,
                .dstOffsets = {Corner(0, 0), FarCorner(static_cast<int32_t>(extent.width),
                                                       static_cast<int32_t>(extent.height))},
            },
            VK_FILTER_LINEAR);
    } else {
        cmdbuf.CopyImage(*frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VkImageCopy{
                             .srcSubresource = ColorLayers,
                             .srcOffset = Corner(0, 0),
                             .dstSubresource = ColorLayers,
                             .dstOffset = Corner(0, 0),
                             .extent{
                                 .width = std::min(frame->width, extent.width),
                                 .height = std::min(frame->height, extent.height),
                                 .depth = 1,
                             },
                         });
    }
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, {},
                           {}, {}, post_barriers);
}

bool Display::RecordComposite(vk::CommandBuffer cmdbuf, Frame* frame, VkImage image) {
    const VkExtent2D extent = swapchain.GetExtent();
    const int32_t right = static_cast<int32_t>(extent.width);
    const int32_t bottom = static_cast<int32_t>(extent.height);
    const int32_t x0 = std::clamp(game_area.x, 0, right);
    const int32_t y0 = std::clamp(game_area.y, 0, bottom);
    const int32_t x1 = std::clamp(game_area.x + static_cast<int32_t>(game_area.width), 0, right);
    const int32_t y1 = std::clamp(game_area.y + static_cast<int32_t>(game_area.height), 0, bottom);
    const bool draw_game = frame != nullptr && game_visible && x1 > x0 && y1 > y0;
    if (draw_game) {
        cmdbuf.PipelineBarrier(
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
            Barrier(*frame->image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
    }

    const VkFormat format = swapchain.GetImageFormat();
    if (format != composite_format) {
        CreateCompositePipeline(format);
        swapchain_framebuffers.clear();
        swapchain_views.clear();
    }
    const std::size_t index = swapchain.GetImageIndex();
    if (swapchain_framebuffers.size() <= index) {
        swapchain_views.resize(swapchain.GetImageCount());
        swapchain_framebuffers.resize(swapchain.GetImageCount());
    }
    if (!swapchain_framebuffers[index]) {
        const vk::Device& logical = device.GetLogical();
        swapchain_views[index] = logical.CreateImageView({
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .image = image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = format,
            .components{},
            .subresourceRange = ColorRange,
        });
        const VkImageView view = *swapchain_views[index];
        swapchain_framebuffers[index] = logical.CreateFramebuffer({
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .renderPass = *composite_pass,
            .attachmentCount = 1,
            .pAttachments = &view,
            .width = extent.width,
            .height = extent.height,
            .layers = 1,
        });
    }

    // Clear, scale the game and blend the UI in one attachment pass. This
    // avoids a transfer into the swapchain followed by reloading it for UI.
    const VkClearValue clear{.color = {.float32 = {0.0f, 0.0f, 0.0f, 1.0f}}};
    cmdbuf.BeginRenderPass(VkRenderPassBeginInfo{
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .pNext = nullptr,
        .renderPass = *composite_pass,
        .framebuffer = *swapchain_framebuffers[index],
        .renderArea = {{0, 0}, extent},
        .clearValueCount = 1,
        .pClearValues = &clear,
    }, VK_SUBPASS_CONTENTS_INLINE);
    if (draw_game) {
        const VkViewport viewport{static_cast<float>(x0), static_cast<float>(y0),
                                  static_cast<float>(x1 - x0), static_cast<float>(y1 - y0), 0.0f, 1.0f};
        const VkRect2D scissor{{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
        const TriangleConstants constants{
            .tex_scale = {static_cast<float>(x1 - x0) / static_cast<float>(game_area.width),
                          static_cast<float>(y1 - y0) / static_cast<float>(game_area.height)},
            .tex_offset = {static_cast<float>(x0 - game_area.x) / static_cast<float>(game_area.width),
                           static_cast<float>(y0 - game_area.y) / static_cast<float>(game_area.height)},
        };
        cmdbuf.SetViewport(0, viewport);
        cmdbuf.SetScissor(0, scissor);
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *game_pipeline);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *composite_layout, 0,
                                  frame->composite_set, {});
        cmdbuf.PushConstants(*composite_layout, VK_SHADER_STAGE_VERTEX_BIT, constants);
        cmdbuf.Draw(3, 1, 0, 0);
    }
    if (interface_ready) {
        cmdbuf.SetViewport(0, VkViewport{0, 0, static_cast<float>(extent.width),
                                        static_cast<float>(extent.height), 0, 1});
        cmdbuf.SetScissor(0, VkRect2D{{0, 0}, extent});
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *composite_pipeline);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *composite_layout, 0,
                                  interface_targets[1 - interface_back].set, {});
        cmdbuf.PushConstants(*composite_layout, VK_SHADER_STAGE_VERTEX_BIT, TriangleConstants{});
        cmdbuf.Draw(3, 1, 0, 0);
    }
    cmdbuf.EndRenderPass();
    if (draw_game) {
        cmdbuf.PipelineBarrier(
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
            Barrier(*frame->image, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL));
    }
    return draw_game;
}

void Display::RecreateSwapchain(uint32_t width, uint32_t height, VkSurfaceKHR replacement_surface) {
    if (swapchain.IsCreated()) {
        // Old acquire/render semaphores and swapchain views can still be in
        // flight even when the game-only path has no framebuffers of its own.
        // Recreate is infrequent; do not serialize the steady-state presents.
        std::scoped_lock lock{device.QueueMutex()};
        vk::Check(device.GetLogical().WaitIdle());
    }
    swapchain_framebuffers.clear();
    swapchain_views.clear();
    swapchain.Create(replacement_surface != VK_NULL_HANDLE ? replacement_surface : *surface, width,
                     height);
}

void Display::CreateInterfaceObjects() {
    const vk::Device& logical = device.GetLogical();
    interface_cmdpool = logical.CreateCommandPool({
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT |
                 VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = device.GetGraphicsFamily(),
    });
    interface_cmdbuf =
        vk::CommandBuffer{interface_cmdpool.Allocate(1)[0], device.GetDispatchLoader()};
    interface_done = logical.CreateFence({
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    });
    interface_sampler = CreateNearestNeighborSampler(device);
    game_sampler = CreateWrappedSampler(device);
    interface_set_layout =
        CreateWrappedDescriptorSetLayout(device, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER});
    interface_set_pool =
        CreateWrappedDescriptorPool(device, interface_targets.size(), interface_targets.size(),
                                    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER});
    const std::array layouts{*interface_set_layout, *interface_set_layout};
    const vk::DescriptorSets sets = CreateWrappedDescriptorSets(
        interface_set_pool, vk::Span<VkDescriptorSetLayout>(layouts.data(), layouts.size()));
    for (std::size_t i = 0; i < interface_targets.size(); ++i) {
        interface_targets[i].set = sets[i];
    }

    constexpr VkPushConstantRange constants{
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
        .offset = 0,
        .size = sizeof(TriangleConstants),
    };
    composite_layout = logical.CreatePipelineLayout({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = interface_set_layout.address(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &constants,
    });
    composite_vertex = BuildShader(device, FULL_SCREEN_TRIANGLE_VERT_SPV);
    composite_fragment = BuildShader(device, BLIT_COLOR_FLOAT_FRAG_SPV);
}

void Display::PrepareFrame(Frame& frame, VkFormat format) {
    if (!interface_attached) {
        return;
    }
    // Sample the base image format, matching the old image blit even when
    // the game's rendering view uses a different sRGB interpretation.
    frame.composite_view = CreateWrappedImageView(device, frame.image, format);
    frame.composite_pool = CreateWrappedDescriptorPool(device, 1, 1);
    const std::array layouts{*interface_set_layout};
    frame.composite_set = CreateWrappedDescriptorSets(
        frame.composite_pool, vk::Span<VkDescriptorSetLayout>(layouts.data(), layouts.size()))[0];
    const VkDescriptorImageInfo image_info{
        .sampler = *game_sampler,
        .imageView = *frame.composite_view,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    device.GetLogical().UpdateDescriptorSets(VkWriteDescriptorSet{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = nullptr,
        .dstSet = frame.composite_set,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &image_info,
        .pBufferInfo = nullptr,
        .pTexelBufferView = nullptr,
    }, {});
}

void Display::CreateInterfaceTargets(uint32_t width, uint32_t height) {
    const vk::Device& logical = device.GetLogical();
    {
        // Presents still running may read the targets being replaced.
        std::scoped_lock lock{device.QueueMutex()};
        void(logical.WaitIdle());
    }
    {
        std::scoped_lock lock{interface_mutex};
        interface_ready = false;
        interface_back = 0;
    }
    interface_extent = VkExtent2D{.width = width, .height = height};

    for (InterfaceTarget& target : interface_targets) {
        target.view.reset();
        // These two long-lived images should not open a large block in the
        // game's allocator while the frontend is idle. Dedicated memory also
        // returns their old storage on resize instead of retaining pool slack.
        target.image = memory_allocator.CreateImage({
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = InterfaceFormat,
            .extent{.width = width, .height = height, .depth = 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        }, true);
        target.view = logical.CreateImageView({
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .image = *target.image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = InterfaceFormat,
            .components{},
            .subresourceRange = ColorRange,
        });
        const VkDescriptorImageInfo image_info{
            .sampler = *interface_sampler,
            .imageView = *target.view,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        const VkWriteDescriptorSet write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = target.set,
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &image_info,
            .pBufferInfo = nullptr,
            .pTexelBufferView = nullptr,
        };
        logical.UpdateDescriptorSets(write, {});
    }
}

void Display::CreateCompositePipeline(VkFormat format) {
    const VkAttachmentDescription attachment{
        .flags = 0,
        .format = format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
    };
    constexpr VkAttachmentReference color_reference{
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    const VkSubpassDescription subpass{
        .flags = 0,
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .inputAttachmentCount = 0,
        .pInputAttachments = nullptr,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_reference,
        .pResolveAttachments = nullptr,
        .pDepthStencilAttachment = nullptr,
        .preserveAttachmentCount = 0,
        .pPreserveAttachments = nullptr,
    };
    composite_pipeline.reset();
    game_pipeline.reset();
    composite_pass = device.GetLogical().CreateRenderPass({
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .attachmentCount = 1,
        .pAttachments = &attachment,
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = 0,
        .pDependencies = nullptr,
    });
    // The window surface is opaque content even when its Metal layer opts out
    // of direct-to-display. Keep the alpha of the opaque clear: neither guest
    // framebuffer alpha nor transparent UI pixels should hide the final image.
    composite_pipeline = CreateWrappedPremultipliedBlendingPipeline(
        device, composite_pass, composite_layout, std::tie(composite_vertex, composite_fragment),
        false);
    game_pipeline = CreateWrappedPipeline(
        device, composite_pass, composite_layout, std::tie(composite_vertex, composite_fragment),
        false);
    composite_format = format;
}

} // namespace Vulkan
