// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <vector>

#include "frontend/emu_window.h"
#include <cstdint>
#include "common/dynamic_library.h"
#include "yuzu_video_core/renderer_vulkan/present_recovery.h"
#include "yuzu_video_core/renderer_vulkan/vk_present_timer.h"
#include "yuzu_video_core/renderer_vulkan/vk_swapchain.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Core::Frontend {
class GraphicsContext;
}

namespace Vulkan {

struct Frame;

/// Where the game goes in the window, in pixels from its top-left corner.
struct DisplayArea {
    int32_t x{};
    int32_t y{};
    uint32_t width{};
    uint32_t height{};
};

/// The Vulkan device and the window it presents to.
///
/// A display outlives the renderer of a game: it is what shows the frontend's
/// interface while nothing runs. The frontend draws that interface itself, on
/// this device, into an image the display hands it; the display then lays it
/// over the game each time it presents.
class Display {
public:
    using WindowSystemInfo = Core::Frontend::EmuWindow::WindowSystemInfo;

    /// @throw vk::Exception on failure
    Display(const WindowSystemInfo& window, Core::Frontend::GraphicsContext* context, uint32_t width,
            uint32_t height);
    ~Display();

    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;

    const vk::Instance& GetInstance() const {
        return instance;
    }
    const vk::InstanceDispatch& GetDispatch() const {
        return dld;
    }
    const Device& GetDevice() const {
        return device;
    }
    MemoryAllocator& GetAllocator() {
        return memory_allocator;
    }
    const Swapchain& GetSwapchain() const {
        return swapchain;
    }

    /// Swapchains made since the last call, for the performance capture.
    uint32_t TakeSwapchainRecreations() {
        return swapchain_recreations.exchange(0, std::memory_order_relaxed);
    }

    /// Attachment is fixed before the game renderer and its threads start.
    bool HasInterface() const {
        return interface_attached;
    }

    /// Presents a frame of the game. Returns the frame the caller may draw
    /// into again: `frame` itself, or an earlier one when the display keeps
    /// `frame` to show it again under the interface. `presented` excludes missing surfaces
    /// and recoverable present failures; success denotes submission, not scanout.
    Frame* Present(Frame* frame, const WindowSystemInfo& window, bool* presented = nullptr);

    /// Prepares a newly created game image for sampling by the compositor.
    void PrepareFrame(Frame& frame, VkFormat format);

    /// Gives up the frame kept by Present; call before destroying the frames.
    void ReleaseFrame();

    /// Lets the frontend draw its interface. Until this is called the display
    /// shows the game alone, filling the window. Call before creating the
    /// game renderer so its frame images include sampled-image usage.
    void AttachInterface();

    /// Starts a frame of the interface, `width` by `height` pixels: the size
    /// of the window. Returns the command buffer to record it into and sets
    /// `image` to where it has to end up, an R8G8B8A8_UNORM image with
    /// premultiplied alpha left in the SHADER_READ_ONLY_OPTIMAL layout. The
    /// image starts in TRANSFER_DST_OPTIMAL, safe to overwrite.
    VkCommandBuffer BeginInterfaceFrame(uint32_t width, uint32_t height, VkImage& image);

    /// Finishes the frame started by BeginInterfaceFrame and shows it. `area`
    /// is where the game shows through; null hides the game.
    void EndInterfaceFrame(const DisplayArea* area);

    /// Waits for the interface renderer's resources to be safe to release.
    void WaitInterfaceIdle();

private:
    struct InterfaceTarget {
        vk::Image image;
        vk::ImageView view;
        VkDescriptorSet set{};
    };
    struct PresentSlot {
        vk::CommandBuffer cmdbuf;
        vk::Fence done;
        // Only UI-only presents that sampled a retained game frame need to
        // complete before that frame can be returned to the producer.
        Frame* sampled_game_frame{};
    };

    bool PresentLocked(Frame* frame, bool fresh, bool* submitted = nullptr);
    bool PresentImage(Frame* frame, bool fresh, bool* submitted = nullptr);
    void ConsumeDroppedFrame(Frame* frame);
    void RecordGameOnly(vk::CommandBuffer cmdbuf, Frame* frame, VkImage image);
    bool RecordComposite(vk::CommandBuffer cmdbuf, Frame* frame, VkImage image);
    void RecreateSwapchain(uint32_t width, uint32_t height, VkSurfaceKHR replacement_surface = VK_NULL_HANDLE);
    void CreateInterfaceObjects();
    void CreateInterfaceTargets(uint32_t width, uint32_t height);
    void CreateCompositePipeline(VkFormat format);
    void WaitFrameReaders(const Frame* frame);
    bool GameIsPresenting() const;

    std::shared_ptr<DynamicLibrary> library;
    vk::InstanceDispatch dld;
    vk::Instance instance;
    vk::DebugUtilsMessenger debug_messenger;
    vk::SurfaceKHR surface;
    Device device;
    MemoryAllocator memory_allocator;
    Swapchain swapchain;
    PresentWaitTimer present_timer{swapchain};
    uint64_t last_present_id{};

    /// Guards everything below, and the swapchain. With VSync the present
    /// thread holds it nearly all the time, waiting for the screen, so the UI
    /// thread must not queue for it while a game presents.
    std::mutex present_mutex;
    /// Guards what the UI thread and the presents tell each other. Only held
    /// for short work; taken after present_mutex.
    std::mutex interface_mutex;
    /// The UI thread needs present_mutex: the next frame of the game lets it pass.
    std::atomic<bool> interface_resizing{};
    std::atomic<uint32_t> swapchain_recreations{};
    WindowSystemInfo window_info;
    const void* presented_window{};
    bool blit_supported{};

    vk::CommandPool cmdpool;
    /// Used for the presents no frame of the game comes with.
    std::array<PresentSlot, 3> slots;
    std::size_t next_slot{};
    AcquireTimeoutRecovery acquire_timeouts;

    /// The latest frame of the game, kept to present it again. Written under
    /// both mutexes.
    Frame* game_frame{};
    std::chrono::steady_clock::time_point last_game_present{};

    bool interface_attached{};
    /// Recorded on the UI thread, independently of the present thread's pool.
    vk::CommandPool interface_cmdpool;
    vk::CommandBuffer interface_cmdbuf;
    vk::Fence interface_done;
    bool interface_submission_pending{};
    vk::Sampler interface_sampler;
    vk::Sampler game_sampler;
    vk::DescriptorSetLayout interface_set_layout;
    vk::DescriptorPool interface_set_pool;
    vk::PipelineLayout composite_layout;
    vk::ShaderModule composite_vertex;
    vk::ShaderModule composite_fragment;
    vk::RenderPass composite_pass;
    vk::Pipeline composite_pipeline;
    vk::Pipeline game_pipeline;
    VkFormat composite_format{VK_FORMAT_UNDEFINED};
    std::vector<vk::ImageView> swapchain_views;
    std::vector<vk::Framebuffer> swapchain_framebuffers;

    /// The interface is drawn into one target while the other is on screen.
    std::array<InterfaceTarget, 2> interface_targets;
    VkExtent2D interface_extent{};
    /// From here on, guarded by interface_mutex.
    std::size_t interface_back{};
    bool interface_ready{};
    DisplayArea game_area{};
    bool game_visible{};
    uint64_t interface_serial{};
    uint64_t presented_serial{};
    std::condition_variable interface_presented;
};

} // namespace Vulkan
