// SPDX-License-Identifier: GPL-2.0-or-later
// Manual Windows integration test with the validation layer: a real swapchain on a small
// off-screen window, with vkQueuePresentKHR made to fail through the device's function table.
// - A present that runs out of memory may not have been queued. It must not raise: the
//   swapchain is marked for recreation, and the recreated swapchain presents again.
// - A present refused as out of date marks the swapchain the same way.
// - An acquire that runs out of memory retries later and marks the swapchain.
// - Persistent acquire timeouts return RetryLater, never an exception.
// - A scheduler batch that runs out of memory still signals its tick, in queue order.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "nxemu-video/video_settings.h"
#include "common/dynamic_library.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/renderer_vulkan/vk_master_semaphore.h"
#include "yuzu_video_core/renderer_vulkan/vk_swapchain.h"
#include "yuzu_video_core/vulkan_common/vk_enum_string_helper.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_instance.h"
#include "yuzu_video_core/vulkan_common/vulkan_surface.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"
#include <nxemu-module-spec/base.h>

#include <atomic>
#include <cstdio>
#include <string>

namespace {
struct TestSettings final : IModuleSettings {
    const char* GetString(const char*) const override { return ""; }
    bool GetBool(const char*) const override { return false; }
    int32_t GetInt(const char*) const override { return 0; }
    float GetFloat(const char*) const override { return 0; }
    void SetString(const char*, const char*) override {}
    void SetBool(const char*, bool) override {}
    void SetInt(const char*, int32_t) override {}
    void SetFloat(const char*, float) override {}
    void SetDefaultBool(const char*, bool) override {}
    void SetDefaultInt(const char*, int) override {}
    void SetDefaultFloat(const char*, float) override {}
    void SetDefaultString(const char*, const char*) override {}
    const char* GetSectionSettings(const char*) const override { return ""; }
    void SetSectionSettings(const char*, const char*) override {}
    void RegisterCallback(const char*, SettingChangeCallback, void*) override {}
    void UnregisterCallback(const char*, SettingChangeCallback, void*) override {}
    void SetDebugSetting(const char*, bool) override {}
    bool DebugSettingsEnabled() const override { return false; }
    const char* GetGameSectionSettings(const char*) const override { return ""; }
    void SetGameSectionSettings(const char*, const char*) override {}
    const char* GetGameSectionDefaults(const char*) const override { return ""; }
} test_settings;
} // namespace

IModuleSettings* g_settings = &test_settings;
IModuleNotification* g_notify{};

namespace {

unsigned failures{};
void Check(bool ok, const std::string& label) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", label.c_str());
    failures += ok ? 0 : 1;
}

std::atomic<unsigned> validation_errors{};
VKAPI_ATTR VkBool32 VKAPI_CALL Validation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                          VkDebugUtilsMessageTypeFlagsEXT,
                                          const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        ++validation_errors;
        std::fprintf(stderr, "VALIDATION: %s\n", data->pMessage);
    }
    return VK_FALSE;
}

PFN_vkQueuePresentKHR real_present{};
PFN_vkAcquireNextImageKHR real_acquire{};
PFN_vkQueueSubmit real_submit{};
unsigned failing_submits{};
unsigned empty_retries{};
VkResult injected_present{VK_SUCCESS};
VkResult injected_acquire{VK_SUCCESS};

VKAPI_ATTR VkResult VKAPI_CALL FailingPresent(VkQueue queue, const VkPresentInfoKHR* info) {
    if (injected_present == VK_SUCCESS) {
        return real_present(queue, info);
    }
    // Out of memory: nothing queued, the semaphore keeps its signal and the image stays acquired
    return injected_present;
}

// The next `failing_submits` batches with commands run out of memory
VKAPI_ATTR VkResult VKAPI_CALL FailingSubmit(VkQueue queue, uint32_t count,
                                             const VkSubmitInfo* submits, VkFence fence) {
    if (count == 1 && submits[0].commandBufferCount == 0) {
        ++empty_retries;
    }
    if (failing_submits != 0 && count == 1 && submits[0].commandBufferCount != 0) {
        --failing_submits;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return real_submit(queue, count, submits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL FailingAcquire(VkDevice device, VkSwapchainKHR swapchain,
                                              uint64_t timeout, VkSemaphore semaphore,
                                              VkFence fence, uint32_t* index) {
    if (injected_acquire == VK_SUCCESS) {
        return real_acquire(device, swapchain, timeout, semaphore, fence, index);
    }
    return injected_acquire;
}

HWND CreateTestWindow() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"nxemu_present_recovery_test";
    RegisterClassW(&wc);
    // Small and off-screen, shown without taking focus: a hidden window has no usable surface
    HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"",
                                  WS_POPUP, -4000, -4000, 256, 256, nullptr, nullptr,
                                  wc.hInstance, nullptr);
    ShowWindow(window, SW_SHOWNOACTIVATE);
    return window;
}

struct Presenter {
    const Vulkan::Device& device;
    Vulkan::Swapchain& swapchain;
    Vulkan::vk::CommandPool pool;
    Vulkan::vk::CommandBuffer cmdbuf;
    Vulkan::vk::Fence fence;

    Presenter(const Vulkan::Device& device_, Vulkan::Swapchain& swapchain_)
        : device{device_}, swapchain{swapchain_} {
        pool = device.GetLogical().CreateCommandPool({
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = device.GetGraphicsFamily(),
        });
        cmdbuf = Vulkan::vk::CommandBuffer{pool.Allocate(1)[0], device.GetDispatchLoader()};
        fence = device.GetLogical().CreateFence({
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        });
    }

    /// Acquires, clears the image to present layout and presents it. Returns the present result.
    std::string Frame(bool* presented) {
        *presented = false;
        Vulkan::Swapchain::AcquireResult acquire{};
        try {
            acquire = swapchain.AcquireNextImage(50'000'000ULL);
        } catch (const Vulkan::vk::Exception& e) {
            return std::string{"acquire raised "} + e.what();
        }
        switch (acquire) {
        case Vulkan::Swapchain::AcquireResult::Acquired:
            break;
        case Vulkan::Swapchain::AcquireResult::Outdated:
            return "outdated";
        case Vulkan::Swapchain::AcquireResult::RetryLater:
            return "retry";
        }
        fence.Wait();
        fence.Reset();
        cmdbuf.Begin({
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .pNext = nullptr,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            .pInheritanceInfo = nullptr,
        });
        const VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = 0,
            .dstAccessMask = 0,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = swapchain.CurrentImage(),
            .subresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, barrier);
        cmdbuf.End();
        const VkSemaphore wait = swapchain.CurrentPresentSemaphore();
        const VkSemaphore signal = swapchain.CurrentRenderSemaphore();
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        const VkSubmitInfo submit{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext = nullptr,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &wait,
            .pWaitDstStageMask = &stage,
            .commandBufferCount = 1,
            .pCommandBuffers = cmdbuf.address(),
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &signal,
        };
        Vulkan::vk::Check(device.GetGraphicsQueue().Submit(submit, *fence));
        try {
            *presented = swapchain.Present(signal);
        } catch (const Vulkan::vk::Exception& e) {
            return std::string{"raised "} + e.what();
        }
        return "ok";
    }

    void Recreate(VkSurfaceKHR surface) {
        Vulkan::vk::Check(device.GetLogical().WaitIdle());
        swapchain.Create(surface, 256, 256);
    }
};

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::fill(std::begin(Common::Log::g_classLevel), std::end(Common::Log::g_classLevel),
              LogLevel::Critical);
    DynamicLibrary library;
    if (!library.Open("vulkan-1.dll")) {
        std::puts("FAIL vulkan-1.dll opens");
        return 1;
    }
    Vulkan::vk::InstanceDispatch dispatch;
    Vulkan::vk::Instance instance = Vulkan::CreateInstance(
        library, dispatch, VK_API_VERSION_1_1, Core::Frontend::WindowSystemType::Windows, true);
    VkDebugUtilsMessengerEXT messenger{};
    const VkDebugUtilsMessengerCreateInfoEXT messenger_ci{
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT,
        .pfnUserCallback = Validation};
    dispatch.vkCreateDebugUtilsMessengerEXT(*instance, &messenger_ci, nullptr, &messenger);

    HWND window = CreateTestWindow();
    Core::Frontend::EmuWindow::WindowSystemInfo info;
    info.type = Core::Frontend::WindowSystemType::Windows;
    info.render_surface = window;
    {
        Vulkan::vk::SurfaceKHR surface = Vulkan::CreateSurface(instance, info);
        const auto devices = instance.EnumeratePhysicalDevices();
        Vulkan::Device device{*instance, Vulkan::vk::PhysicalDevice{devices[0], dispatch},
                              *surface, dispatch};
        auto& table = const_cast<Vulkan::vk::DeviceDispatch&>(device.GetDispatchLoader());
        real_present = table.vkQueuePresentKHR;
        real_acquire = table.vkAcquireNextImageKHR;
        table.vkQueuePresentKHR = FailingPresent;
        table.vkAcquireNextImageKHR = FailingAcquire;
        real_submit = table.vkQueueSubmit;
        table.vkQueueSubmit = FailingSubmit;

        {
            // A scheduler batch that runs out of memory still signals its tick, in queue order
            Vulkan::MasterSemaphore master{device};
            Vulkan::vk::CommandPool pool = device.GetLogical().CreateCommandPool({
                .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                .pNext = nullptr,
                .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                .queueFamilyIndex = device.GetGraphicsFamily(),
            });
            Vulkan::vk::CommandBuffers buffers = pool.Allocate(2);
            Vulkan::vk::CommandBuffer first{buffers[0], device.GetDispatchLoader()};
            Vulkan::vk::CommandBuffer second{buffers[1], device.GetDispatchLoader()};
            for (Vulkan::vk::CommandBuffer* cmdbuf : {&first, &second}) {
                cmdbuf->Begin({
                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                    .pNext = nullptr,
                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                    .pInheritanceInfo = nullptr,
                });
                cmdbuf->End();
            }
            const uint64_t ok_tick = master.NextTick();
            Check(master.SubmitQueue(first, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE,
                                     ok_tick) == VK_SUCCESS,
                  "scheduler batch submits");
            failing_submits = 1;
            empty_retries = 0;
            const uint64_t lost_tick = master.NextTick();
            const VkResult lost = master.SubmitQueue(second, VK_NULL_HANDLE, VK_NULL_HANDLE,
                                                     VK_NULL_HANDLE, lost_tick);
            Check(lost == VK_SUCCESS, std::string{"out of memory batch is signaled ("} +
                                          string_VkResult(lost) + ")");
            Check(empty_retries == 1, "through one batch without commands");
            // Before the fix nothing signals the tick: waiting for it would never return
            if (lost == VK_SUCCESS) {
                master.Wait(lost_tick);
            }
            Check(master.IsFree(lost_tick) && !device.IsLost(),
                  "its tick is reached and the device is not lost");
            failing_submits = 0;
            Vulkan::vk::Check(device.GetLogical().WaitIdle());
        }

        Vulkan::Swapchain swapchain{*surface, device, 256, 256};
        Check(swapchain.IsCreated(), "swapchain made on the test window");
        Presenter presenter{device, swapchain};
        bool presented = false;
        for (int i = 0; i < 4; ++i) {
            const std::string result = presenter.Frame(&presented);
            Check(result == "ok" && presented, "normal present " + std::to_string(i) + ": " + result);
        }

        for (const VkResult error : {VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_OUT_OF_HOST_MEMORY,
                                     VK_ERROR_OUT_OF_DATE_KHR}) {
            const std::string name = error == VK_ERROR_OUT_OF_DATE_KHR      ? "out of date"
                                     : error == VK_ERROR_OUT_OF_HOST_MEMORY ? "out of host memory"
                                                                            : "out of device memory";
            injected_present = error;
            const std::string result = presenter.Frame(&presented);
            injected_present = VK_SUCCESS;
            Check(result == "ok", name + " present does not raise (" + result + ")");
            Check(!presented, name + " present is not counted as shown");
            Check(swapchain.NeedsRecreation(), name + " present marks the swapchain for recreation");
            presenter.Recreate(*surface);
            Check(swapchain.IsCreated() && !swapchain.NeedsRecreation(),
                  name + ": swapchain recreated");
            for (int i = 0; i < 3; ++i) {
                const std::string after = presenter.Frame(&presented);
                Check(after == "ok" && presented,
                      name + ": present " + std::to_string(i) + " after recreation (" + after + ")");
            }
        }

        injected_acquire = VK_ERROR_OUT_OF_HOST_MEMORY;
        const std::string oom_acquire = presenter.Frame(&presented);
        injected_acquire = VK_SUCCESS;
        Check(oom_acquire == "retry", "out of memory acquire retries later (" + oom_acquire + ")");
        Check(swapchain.NeedsRecreation(), "out of memory acquire marks the swapchain");
        presenter.Recreate(*surface);
        const std::string after_oom_acquire = presenter.Frame(&presented);
        Check(after_oom_acquire == "ok" && presented,
              "present after the out of memory acquire (" + after_oom_acquire + ")");

        injected_acquire = VK_TIMEOUT;
        bool all_retry = true;
        for (int i = 0; i < 30; ++i) {
            all_retry &= presenter.Frame(&presented) == "retry";
        }
        injected_acquire = VK_SUCCESS;
        Check(all_retry, "timed out acquires return RetryLater");
        const std::string after_timeouts = presenter.Frame(&presented);
        Check(after_timeouts == "ok" && presented, "present after the timeouts (" + after_timeouts + ")");

        Vulkan::vk::Check(device.GetLogical().WaitIdle());
        table.vkQueuePresentKHR = real_present;
        table.vkAcquireNextImageKHR = real_acquire;
        table.vkQueueSubmit = real_submit;
    }
    dispatch.vkDestroyDebugUtilsMessengerEXT(*instance, messenger, nullptr);
    DestroyWindow(window);
    Check(validation_errors == 0,
          "no validation errors (" + std::to_string(validation_errors.load()) + ")");
    std::printf("present recovery gpu: %s\n", failures ? "FAILED" : "all checks passed");
    return failures ? 1 : 0;
}
