#include "ui_presenter.h"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <module_common/log.h>
#include <nxemu-core/logging/backend.h>
#include <optional>
#include <common/dynamic_library.h>
#include <vulkan/vk_enum_string_helper.h>
#include <yuzu_common/fs/path_util.h>
#include <yuzu_video_core/vulkan_common/physical_devices.h>

#ifdef _WIN32
extern "C" __declspec(dllimport) void * __stdcall GetModuleHandleW(const wchar_t * moduleName);
extern "C" __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char * name, char * buffer, unsigned long size);
extern "C" __declspec(dllimport) int __stdcall SetEnvironmentVariableA(const char * name, const char * value);
extern "C" __declspec(dllimport) unsigned long __stdcall GetLastError();
extern "C" __declspec(dllimport) void __stdcall SetLastError(unsigned long error);
constexpr unsigned long kErrorEnvvarNotFound = 203; // ERROR_ENVVAR_NOT_FOUND
#endif

#define NXEMU_PRESENTER_INSTANCE_FUNCTIONS(X)  \
    X(DestroyInstance)                         \
    X(EnumeratePhysicalDevices)                \
    X(GetPhysicalDeviceProperties)             \
    X(GetPhysicalDeviceQueueFamilyProperties)  \
    X(GetPhysicalDeviceMemoryProperties)       \
    X(GetPhysicalDeviceFormatProperties)       \
    X(EnumerateDeviceExtensionProperties)      \
    X(CreateDevice)                            \
    X(GetDeviceProcAddr)                       \
    X(DestroySurfaceKHR)                       \
    X(GetPhysicalDeviceSurfaceSupportKHR)      \
    X(GetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(GetPhysicalDeviceSurfaceFormatsKHR)

#define NXEMU_PRESENTER_DEVICE_FUNCTIONS(X) \
    X(DestroyDevice)                        \
    X(GetDeviceQueue)                       \
    X(DeviceWaitIdle)                       \
    X(CreateCommandPool)                    \
    X(DestroyCommandPool)                   \
    X(AllocateCommandBuffers)               \
    X(ResetCommandBuffer)                   \
    X(BeginCommandBuffer)                   \
    X(EndCommandBuffer)                     \
    X(CreateFence)                          \
    X(DestroyFence)                         \
    X(WaitForFences)                        \
    X(ResetFences)                          \
    X(CreateSemaphore)                      \
    X(DestroySemaphore)                     \
    X(QueueSubmit)                          \
    X(CreateSwapchainKHR)                   \
    X(DestroySwapchainKHR)                  \
    X(GetSwapchainImagesKHR)                \
    X(AcquireNextImageKHR)                  \
    X(QueuePresentKHR)                      \
    X(CreateImage)                          \
    X(DestroyImage)                         \
    X(GetImageMemoryRequirements)           \
    X(AllocateMemory)                       \
    X(FreeMemory)                           \
    X(BindImageMemory)                      \
    X(CmdPipelineBarrier)                   \
    X(CmdBlitImage)                         \
    X(CmdCopyImage)

struct UiPresenter::Api
{
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    PFN_vkCreateInstance CreateInstance = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties = nullptr;
    PFN_vkEnumerateInstanceLayerProperties EnumerateInstanceLayerProperties = nullptr;

#define NXEMU_VK_DECLARE(name) PFN_vk##name name = nullptr;
    NXEMU_PRESENTER_INSTANCE_FUNCTIONS(NXEMU_VK_DECLARE)
    NXEMU_PRESENTER_DEVICE_FUNCTIONS(NXEMU_VK_DECLARE)
#undef NXEMU_VK_DECLARE
};

namespace
{
constexpr VkFormat kTargetFormat = VK_FORMAT_R8G8B8A8_UNORM;
constexpr uint32_t kSwapchainImages = 3;
constexpr char kPortabilitySubset[] = "VK_KHR_portability_subset";

struct Win32SurfaceCreateInfo
{
    VkStructureType sType;
    const void * pNext;
    VkFlags flags;
    void * hinstance;
    void * hwnd;
};
struct WaylandSurfaceCreateInfo
{
    VkStructureType sType;
    const void * pNext;
    VkFlags flags;
    void * display;
    void * surface;
};
struct XlibSurfaceCreateInfo
{
    VkStructureType sType;
    const void * pNext;
    VkFlags flags;
    void * display;
    unsigned long window;
};
struct MetalSurfaceCreateInfo
{
    VkStructureType sType;
    const void * pNext;
    VkFlags flags;
    const void * layer;
};
typedef VkResult(VKAPI_PTR * CreatePlatformSurface)(VkInstance instance, const void * createInfo, const VkAllocationCallbacks * allocator, VkSurfaceKHR * surface);

const char * PlatformSurfaceExtension(RenderWindowSystem system)
{
    switch (system)
    {
    case RenderWindowSystem::Windows: return "VK_KHR_win32_surface";
    case RenderWindowSystem::Cocoa: return "VK_EXT_metal_surface";
    case RenderWindowSystem::Wayland: return "VK_KHR_wayland_surface";
    case RenderWindowSystem::X11: return "VK_KHR_xlib_surface";
    default: return nullptr;
    }
}

bool HasExtension(const std::vector<VkExtensionProperties> & extensions, const char * name)
{
    for (const VkExtensionProperties & extension : extensions)
    {
        if (std::strcmp(extension.extensionName, name) == 0)
        {
            return true;
        }
    }
    return false;
}

// Announces a call into the graphics driver. The message is on disk before the call, so the log
// of a crash inside the driver ends with the step that crashed.
void LogStep(const char * step)
{
    LOG_INFO(Frontend, "Interface Vulkan: {}", step);
    Common::Log::Flush();
}

VKAPI_ATTR VkBool32 VKAPI_CALL LogLoaderMessage(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT * data, void *)
{
    LOG_INFO(Frontend, "Vulkan loader: {}", data->pMessage != nullptr ? data->pMessage : "");
    return VK_FALSE;
}

void Barrier(PFN_vkCmdPipelineBarrier pipelineBarrier, VkCommandBuffer commandBuffer, VkImage image, VkPipelineStageFlags sourceStage, VkAccessFlags sourceAccess,
             VkPipelineStageFlags destinationStage, VkAccessFlags destinationAccess, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = sourceAccess;
    barrier.dstAccessMask = destinationAccess;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    pipelineBarrier(commandBuffer, sourceStage, destinationStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}
} // namespace

UiPresenter::UiPresenter() :
    m_api(std::make_unique<Api>())
{
}

UiPresenter::~UiPresenter()
{
    if (m_context.device != VK_NULL_HANDLE)
    {
        m_api->DeviceWaitIdle(m_context.device);
        DestroySwapchain();
        DestroyTarget();
        DestroyDeviceObjects();
    }
    if (m_surface != VK_NULL_HANDLE)
    {
        m_api->DestroySurfaceKHR(m_context.instance, m_surface, nullptr);
    }
    if (m_messenger != VK_NULL_HANDLE)
    {
        const auto destroyMessenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(m_api->GetInstanceProcAddr(m_context.instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (destroyMessenger != nullptr)
        {
            destroyMessenger(m_context.instance, m_messenger, nullptr);
        }
    }
    // An incomplete instance may lack even this function.
    if (m_ownsDevice && m_context.instance != VK_NULL_HANDLE && m_api->DestroyInstance != nullptr)
    {
        m_api->DestroyInstance(m_context.instance, nullptr);
    }
}

void UiPresenter::DestroyDeviceObjects()
{
    m_api->DestroySemaphore(m_context.device, m_imageAcquired, nullptr);
    m_api->DestroyFence(m_context.device, m_frameDone, nullptr);
    m_api->DestroyCommandPool(m_context.device, m_commandPool, nullptr);
    m_imageAcquired = VK_NULL_HANDLE;
    m_frameDone = VK_NULL_HANDLE;
    m_commandPool = VK_NULL_HANDLE;
    m_commandBuffer = VK_NULL_HANDLE;
    if (m_ownsDevice)
    {
        m_api->DestroyDevice(m_context.device, nullptr);
    }
    m_context.device = VK_NULL_HANDLE;
    m_context.physicalDevice = VK_NULL_HANDLE;
    m_queue = VK_NULL_HANDLE;
}

bool UiPresenter::Create(IRenderWindow & window, int32_t deviceIndex, bool logLoader)
{
    m_window = &window;
    m_ownsDevice = true;
    if (!CreateInstance(logLoader))
    {
        return false;
    }
    LogStep("creating the surface");
    return CreateSurface() && SelectDevice(deviceIndex);
}

bool UiPresenter::Create(IRenderWindow & window, UiPresenter & shared)
{
    if (shared.m_context.device == VK_NULL_HANDLE)
    {
        return Fail("The interface has no Vulkan device to share");
    }
    m_window = &window;
    *m_api = *shared.m_api;
    m_context = shared.m_context;
    m_queueFamily = shared.m_queueFamily;
    m_queue = shared.m_queue;
    if (!CreateSurface())
    {
        return false;
    }
    VkBool32 presents = VK_FALSE;
    if (m_api->GetPhysicalDeviceSurfaceSupportKHR(m_context.physicalDevice, m_queueFamily, m_surface, &presents) != VK_SUCCESS || presents != VK_TRUE)
    {
        return Fail("The interface's Vulkan device cannot show the window");
    }
    const VkResult created = CreateFrameObjects();
    return created == VK_SUCCESS || Fail("Unable to create the interface's frame objects", created);
}

bool UiPresenter::Fail(const std::string & message)
{
    m_error = message;
    return false;
}

bool UiPresenter::Fail(const std::string & message, VkResult result)
{
    return Fail(message + " (" + string_VkResult(result) + ")");
}

void UiPresenter::LogFrameStep(const char * step) const
{
    if (!m_framePresented)
    {
        LogStep(step);
    }
}

void UiPresenter::ReportFailure(const char * call, VkResult result)
{
    // A frame that fails is tried again: report the same failure once.
    if (m_reportedCall != call || m_reportedResult != result)
    {
        m_reportedCall = call;
        m_reportedResult = result;
        LOG_ERROR(Frontend, "Interface Vulkan: {} returned {}", call, string_VkResult(result));
    }
}

namespace
{
// Disables one implicit Vulkan layer while it lives, through the environment variable named in
// the layer's manifest ("disable_environment"). A variable that already holds a value is left
// alone: the layer is already off. Otherwise the original state, absent or empty, is restored.
class ScopedLayerDisable
{
public:
    explicit ScopedLayerDisable(const char * name) :
        m_name(name)
    {
        const State state = Read(name);
        if (state == State::Set)
        {
            return;
        }
        m_restoreEmpty = state == State::Empty;
        m_changed = Write(name, "1");
    }

    ~ScopedLayerDisable()
    {
        if (m_changed)
        {
            Write(m_name, m_restoreEmpty ? "" : nullptr);
        }
    }

    ScopedLayerDisable(const ScopedLayerDisable &) = delete;
    ScopedLayerDisable & operator=(const ScopedLayerDisable &) = delete;

private:
    enum class State
    {
        Absent,
        Empty,
        Set,
    };

    static State Read(const char * name)
    {
#ifdef _WIN32
        // The Vulkan loader reads the process environment, not the CRT copy.
        char probe[2];
        SetLastError(0);
        if (GetEnvironmentVariableA(name, probe, sizeof(probe)) != 0)
        {
            return State::Set;
        }
        return GetLastError() == kErrorEnvvarNotFound ? State::Absent : State::Empty;
#else
        const char * value = std::getenv(name);
        if (value == nullptr)
        {
            return State::Absent;
        }
        return value[0] != '\0' ? State::Set : State::Empty;
#endif
    }

    static bool Write(const char * name, const char * value)
    {
#ifdef _WIN32
        return SetEnvironmentVariableA(name, value) != 0;
#else
        return value != nullptr ? setenv(name, value, 1) == 0 : unsetenv(name) == 0;
#endif
    }

    const char * m_name;
    bool m_changed = false;
    bool m_restoreEmpty = false;
};
} // namespace

bool UiPresenter::CreateInstance(bool logLoader)
{
    LogStep("loading the library");
    m_library = std::make_unique<DynamicLibrary>();
#if defined(__APPLE__)
    const std::filesystem::path exeDir = Common::FS::GetExeDirectory();
    const bool bundled = exeDir.filename() == "MacOS" && exeDir.parent_path().filename() == "Contents";
    const std::filesystem::path moltenVk = bundled ? exeDir.parent_path() / "Frameworks/libMoltenVK.dylib" : exeDir / "libMoltenVK.dylib";
    if (!m_library->Open(moltenVk.string().c_str()))
    {
        return Fail("Unable to load MoltenVK");
    }
#else
    if (!m_library->Open(DynamicLibrary::GetFilename("vulkan", 1).c_str()) &&
        !m_library->Open(DynamicLibrary::GetFilename("vulkan").c_str()))
    {
        return Fail("Unable to load the Vulkan library");
    }
#endif
    Api & api = *m_api;
    if (!m_library->GetSymbol("vkGetInstanceProcAddr", &api.GetInstanceProcAddr))
    {
        return Fail("The Vulkan library has no vkGetInstanceProcAddr");
    }
    api.CreateInstance = reinterpret_cast<PFN_vkCreateInstance>(api.GetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
    api.EnumerateInstanceExtensionProperties = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        api.GetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
    api.EnumerateInstanceLayerProperties = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(
        api.GetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties"));
    if (api.CreateInstance == nullptr || api.EnumerateInstanceExtensionProperties == nullptr)
    {
        return Fail("The Vulkan library is incomplete");
    }

    std::vector<VkExtensionProperties> available;
    const VkResult listed = Vulkan::EnumerateVulkan(available, [&api](uint32_t * count, VkExtensionProperties * data) {
        return api.EnumerateInstanceExtensionProperties(nullptr, count, data);
    });
    if (listed != VK_SUCCESS)
    {
        return Fail("Unable to list the Vulkan extensions", listed);
    }
    if (api.EnumerateInstanceLayerProperties != nullptr)
    {
        // Drivers and overlays add implicit layers to each instance, which can filter the GPUs.
        std::vector<VkLayerProperties> layers;
        const VkResult layersListed = Vulkan::EnumerateVulkan(layers, api.EnumerateInstanceLayerProperties);
        if (layersListed != VK_SUCCESS)
        {
            LOG_WARNING(Frontend, "Interface Vulkan: vkEnumerateInstanceLayerProperties returned {}", string_VkResult(layersListed));
        }
        for (const VkLayerProperties & layer : layers)
        {
            LOG_INFO(Frontend, "Interface Vulkan: installed layer {} ({})", layer.layerName, layer.description);
        }
    }

    const char * platformSurfaceExtension = PlatformSurfaceExtension(m_window->WindowSystem());
    if (platformSurfaceExtension == nullptr)
    {
        return Fail("The window system has no Vulkan surface");
    }
    std::vector<const char *> extensions = {VK_KHR_SURFACE_EXTENSION_NAME, platformSurfaceExtension};
    for (const char * extension : extensions)
    {
        if (!HasExtension(available, extension))
        {
            return Fail(std::string("Vulkan lacks ") + extension);
        }
    }
    VkInstanceCreateFlags flags = 0;
#if defined(__APPLE__)
    // Only where the renderer asks for them too: an additional device would shift the indices.
    if (HasExtension(available, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME))
    {
        extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#endif

    VkDebugUtilsMessengerCreateInfoEXT messenger{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    messenger.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    messenger.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    messenger.pfnUserCallback = LogLoaderMessage;
    logLoader = logLoader && HasExtension(available, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    if (logLoader)
    {
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }

    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "NXEmu";
    application.pEngineName = "NXEmu";
    application.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    // Covers the creation of the instance; the messenger below covers what follows.
    info.pNext = logLoader ? &messenger : nullptr;
    info.flags = flags;
    info.pApplicationInfo = &application;
    info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    LogStep("creating the instance");
    VkResult created = VK_ERROR_INITIALIZATION_FAILED;
    {
        // Overlay layers that the Vulkan loader adds to every instance: RivaTuner (RTSS) on
        // Windows, MangoHud on Linux. Keep them off this interface instance only; the game
        // instance still gets them. The RTSS layer crashes the NVIDIA driver at the first game
        // present once it has hooked both instances.
        // Nothing else creates a Vulkan instance at this point of startup: the game instance comes
        // later, once the window exists.
        const ScopedLayerDisable noRtss{"DISABLE_RTSS_LAYER"};
        const ScopedLayerDisable noMangoHud{"DISABLE_MANGOHUD"};
        created = api.CreateInstance(&info, nullptr, &m_context.instance);
    }
    if (created != VK_SUCCESS)
    {
        m_context.instance = VK_NULL_HANDLE;
        return Fail("Unable to create a Vulkan instance", created);
    }
    m_context.getInstanceProcAddr = api.GetInstanceProcAddr;

    bool complete = true;
#define NXEMU_VK_LOAD(name)                                                                              \
    api.name = reinterpret_cast<PFN_vk##name>(api.GetInstanceProcAddr(m_context.instance, "vk" #name)); \
    complete = complete && api.name != nullptr;
    NXEMU_PRESENTER_INSTANCE_FUNCTIONS(NXEMU_VK_LOAD)
#undef NXEMU_VK_LOAD
    if (logLoader)
    {
        const auto createMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(api.GetInstanceProcAddr(m_context.instance, "vkCreateDebugUtilsMessengerEXT"));
        if (createMessenger != nullptr && createMessenger(m_context.instance, &messenger, nullptr, &m_messenger) != VK_SUCCESS)
        {
            m_messenger = VK_NULL_HANDLE;
        }
    }
    return complete || Fail("The Vulkan instance is incomplete");
}

bool UiPresenter::CreateSurface()
{
    const VkInstance instance = m_context.instance;
    VkResult result = VK_ERROR_EXTENSION_NOT_PRESENT;
    switch (m_window->WindowSystem())
    {
    case RenderWindowSystem::Windows:
    {
#ifdef _WIN32
        const CreatePlatformSurface create = reinterpret_cast<CreatePlatformSurface>(m_api->GetInstanceProcAddr(instance, "vkCreateWin32SurfaceKHR"));
        const Win32SurfaceCreateInfo info{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, nullptr, 0, GetModuleHandleW(nullptr), m_window->RenderSurface()};
        if (create != nullptr && info.hwnd != nullptr)
        {
            result = create(instance, &info, nullptr, &m_surface);
        }
#endif
        break;
    }
    case RenderWindowSystem::Wayland:
    {
        const CreatePlatformSurface create = reinterpret_cast<CreatePlatformSurface>(m_api->GetInstanceProcAddr(instance, "vkCreateWaylandSurfaceKHR"));
        const WaylandSurfaceCreateInfo info{VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR, nullptr, 0, m_window->DisplayConnection(), m_window->RenderSurface()};
        if (create != nullptr && info.display != nullptr && info.surface != nullptr)
        {
            result = create(instance, &info, nullptr, &m_surface);
        }
        break;
    }
    case RenderWindowSystem::X11:
    {
        const CreatePlatformSurface create = reinterpret_cast<CreatePlatformSurface>(m_api->GetInstanceProcAddr(instance, "vkCreateXlibSurfaceKHR"));
        const XlibSurfaceCreateInfo info{VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR, nullptr, 0, m_window->DisplayConnection(),
                                         static_cast<unsigned long>(reinterpret_cast<uintptr_t>(m_window->RenderSurface()))};
        if (create != nullptr && info.display != nullptr && info.window != 0)
        {
            result = create(instance, &info, nullptr, &m_surface);
        }
        break;
    }
    case RenderWindowSystem::Cocoa:
    {
        const CreatePlatformSurface create = reinterpret_cast<CreatePlatformSurface>(m_api->GetInstanceProcAddr(instance, "vkCreateMetalSurfaceEXT"));
        const MetalSurfaceCreateInfo info{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT, nullptr, 0, m_window->RenderSurface()};
        if (create != nullptr && info.layer != nullptr)
        {
            result = create(instance, &info, nullptr, &m_surface);
        }
        break;
    }
    default:
        break;
    }
    if (result != VK_SUCCESS)
    {
        m_surface = VK_NULL_HANDLE;
        return Fail("Unable to create a Vulkan surface for the window", result);
    }
    return true;
}

bool UiPresenter::SelectDevice(int32_t deviceIndex)
{
    LogStep("listing the GPUs");
    std::vector<Vulkan::PhysicalDeviceEntry> devices;
    const VkResult listed = Vulkan::ListPhysicalDevices(m_context.instance, m_api->EnumeratePhysicalDevices, m_api->GetPhysicalDeviceProperties, devices);
    if (listed != VK_SUCCESS)
    {
        return Fail("Unable to list the Vulkan devices", listed);
    }
    if (devices.empty())
    {
        return Fail("No Vulkan device found");
    }
    for (size_t index = 0; index < devices.size(); index++)
    {
        LOG_INFO(Frontend, "Interface Vulkan: GPU {}: {}", index, Vulkan::DescribePhysicalDevice(devices[index]));
    }
    LOG_INFO(Frontend, "Interface Vulkan: GPU {} requested", deviceIndex);

    std::optional<uint32_t> failed;
    const Vulkan::DeviceSelection selection = Vulkan::SelectPhysicalDevice(deviceIndex, static_cast<uint32_t>(devices.size()), [&](uint32_t index) {
        if (failed)
        {
            LOG_WARNING(Frontend, "Interface Vulkan: trying GPU {} instead of GPU {}", index, *failed);
        }
        const VkResult result = TryDevice(devices[index].handle);
        if (result != VK_SUCCESS)
        {
            LOG_ERROR(Frontend, "Interface Vulkan: GPU {} failed: {}: {}", index, m_error, string_VkResult(result));
            failed = index;
        }
        return result;
    });
    if (!selection.index)
    {
        return Fail("No Vulkan device can show the window. " + m_error, selection.result);
    }
    m_error.clear();
    LOG_INFO(Frontend, "Interface Vulkan: using GPU {} ({})", *selection.index, devices[*selection.index].properties.deviceName);
    if (failed)
    {
        LOG_WARNING(Frontend, "Interface Vulkan: only the interface changed GPU, games keep the one in the settings");
    }
    return true;
}

VkResult UiPresenter::TryDevice(VkPhysicalDevice physicalDevice)
{
    const Api & api = *m_api;
    std::vector<VkExtensionProperties> extensions;
    VkResult result = Vulkan::EnumerateVulkan(extensions, [&](uint32_t * count, VkExtensionProperties * data) {
        return api.EnumerateDeviceExtensionProperties(physicalDevice, nullptr, count, data);
    });
    if (result != VK_SUCCESS)
    {
        Fail("Unable to list its extensions");
        return result;
    }
    if (!HasExtension(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
    {
        Fail("It has no swapchain support");
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }

    uint32_t familyCount = 0;
    api.GetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    api.GetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, families.data());
    families.resize(std::min<size_t>(familyCount, families.size()));
    std::optional<uint32_t> chosen;
    result = VK_ERROR_FEATURE_NOT_PRESENT;
    for (uint32_t family = 0; family < families.size() && !chosen; family++)
    {
        VkBool32 presents = VK_FALSE;
        const VkResult asked = api.GetPhysicalDeviceSurfaceSupportKHR(physicalDevice, family, m_surface, &presents);
        LOG_INFO(Frontend, "Interface Vulkan: queue family {}: flags {:#x}, {} queues, presents {} ({})", family, families[family].queueFlags,
                 families[family].queueCount, asked == VK_SUCCESS && presents == VK_TRUE, string_VkResult(asked));
        if (asked != VK_SUCCESS)
        {
            result = asked;
        }
        else if ((families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 && presents == VK_TRUE)
        {
            chosen = family;
        }
    }
    if (!chosen)
    {
        Fail("It cannot draw to the window");
        return result;
    }
    m_context.physicalDevice = physicalDevice;
    m_queueFamily = *chosen;

    result = CreateDevice(HasExtension(extensions, kPortabilitySubset));
    if (result != VK_SUCCESS)
    {
        m_context.physicalDevice = VK_NULL_HANDLE;
        Fail("Unable to create the interface's Vulkan device");
        return result;
    }
    result = CreateFrameObjects();
    if (result != VK_SUCCESS)
    {
        DestroyDeviceObjects();
        Fail("Unable to create the interface's frame objects");
    }
    return result;
}

VkResult UiPresenter::CreateDevice(bool portabilitySubset)
{
    Api & api = *m_api;
    std::vector<const char *> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (portabilitySubset)
    {
        extensions.push_back(kPortabilitySubset);
    }

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueFamilyIndex = m_queueFamily;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    LogStep("creating the device");
    VkDevice device = VK_NULL_HANDLE;
    const VkResult created = api.CreateDevice(m_context.physicalDevice, &info, nullptr, &device);
    if (created != VK_SUCCESS)
    {
        return created;
    }

    bool complete = true;
#define NXEMU_VK_LOAD(name)                                                                \
    api.name = reinterpret_cast<PFN_vk##name>(api.GetDeviceProcAddr(device, "vk" #name)); \
    complete = complete && api.name != nullptr;
    NXEMU_PRESENTER_DEVICE_FUNCTIONS(NXEMU_VK_LOAD)
#undef NXEMU_VK_LOAD
    if (!complete)
    {
        if (api.DestroyDevice != nullptr)
        {
            api.DestroyDevice(device, nullptr);
        }
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    m_context.device = device;
    api.GetDeviceQueue(device, m_queueFamily, 0, &m_queue);
    return VK_SUCCESS;
}

VkResult UiPresenter::CreateFrameObjects()
{
    const Api & api = *m_api;
    const VkDevice device = m_context.device;
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = m_queueFamily;
    VkResult result = api.CreateCommandPool(device, &poolInfo, nullptr, &m_commandPool);
    if (result != VK_SUCCESS)
    {
        return result;
    }
    VkCommandBufferAllocateInfo bufferInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    bufferInfo.commandPool = m_commandPool;
    bufferInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    bufferInfo.commandBufferCount = 1;
    result = api.AllocateCommandBuffers(device, &bufferInfo, &m_commandBuffer);
    if (result != VK_SUCCESS)
    {
        return result;
    }
    const VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    result = api.CreateFence(device, &fenceInfo, nullptr, &m_frameDone);
    if (result != VK_SUCCESS)
    {
        return result;
    }
    const VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    return api.CreateSemaphore(device, &semaphoreInfo, nullptr, &m_imageAcquired);
}

void UiPresenter::ReleaseWindow()
{
    if (m_context.device == VK_NULL_HANDLE)
    {
        return;
    }
    WaitFrame();
    m_api->DeviceWaitIdle(m_context.device);
    DestroySwapchain();
    if (m_surface != VK_NULL_HANDLE)
    {
        m_api->DestroySurfaceKHR(m_context.instance, m_surface, nullptr);
        m_surface = VK_NULL_HANDLE;
    }
}

void UiPresenter::WaitIdle()
{
    WaitFrame();
}

void UiPresenter::WaitFrame()
{
    if (m_framePending)
    {
        m_api->WaitForFences(m_context.device, 1, &m_frameDone, VK_TRUE, UINT64_MAX);
        m_api->ResetFences(m_context.device, 1, &m_frameDone);
        m_framePending = false;
    }
}

bool UiPresenter::CreateSwapchain(uint32_t width, uint32_t height)
{
    LogFrameStep("creating the swapchain");
    const Api & api = *m_api;
    VkSurfaceCapabilitiesKHR capabilities{};
    const VkResult queried = api.GetPhysicalDeviceSurfaceCapabilitiesKHR(m_context.physicalDevice, m_surface, &capabilities);
    if (queried != VK_SUCCESS)
    {
        ReportFailure("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", queried);
        return false;
    }
    VkExtent2D extent = capabilities.currentExtent;
    if (extent.width == UINT32_MAX)
    {
        extent.width = std::clamp(width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
        extent.height = std::clamp(height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height);
    }
    if (extent.width == 0 || extent.height == 0 || (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0)
    {
        return false;
    }

    std::vector<VkSurfaceFormatKHR> formats;
    const VkResult listed = Vulkan::EnumerateVulkan(formats, [&](uint32_t * count, VkSurfaceFormatKHR * data) {
        return api.GetPhysicalDeviceSurfaceFormatsKHR(m_context.physicalDevice, m_surface, count, data);
    });
    if (formats.empty())
    {
        ReportFailure("vkGetPhysicalDeviceSurfaceFormatsKHR (no formats)", listed);
        return false;
    }
    VkSurfaceFormatKHR format = formats[0];
    if (format.format == VK_FORMAT_UNDEFINED)
    {
        format.format = VK_FORMAT_B8G8R8A8_UNORM;
    }
    for (const VkSurfaceFormatKHR & candidate : formats)
    {
        if (candidate.format == VK_FORMAT_B8G8R8A8_UNORM || candidate.format == VK_FORMAT_R8G8B8A8_UNORM)
        {
            format = candidate;
            break;
        }
    }

    uint32_t imageCount = std::max(kSwapchainImages, capabilities.minImageCount);
    if (capabilities.maxImageCount != 0)
    {
        imageCount = std::min(imageCount, capabilities.maxImageCount);
    }
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if ((capabilities.supportedCompositeAlpha & alpha) == 0)
    {
        for (VkCompositeAlphaFlagBitsKHR candidate : {VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR})
        {
            if ((capabilities.supportedCompositeAlpha & candidate) != 0)
            {
                alpha = candidate;
                break;
            }
        }
    }

    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = m_surface;
    info.minImageCount = imageCount;
    info.imageFormat = format.format;
    info.imageColorSpace = format.colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = capabilities.currentTransform;
    info.compositeAlpha = alpha;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    info.oldSwapchain = m_swapchain;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    const VkResult created = api.CreateSwapchainKHR(m_context.device, &info, nullptr, &swapchain);
    DestroySwapchain();
    if (created != VK_SUCCESS)
    {
        ReportFailure("vkCreateSwapchainKHR", created);
        return false;
    }
    m_swapchain = swapchain;
    m_swapchainFormat = format.format;
    m_swapchainExtent = extent;
    m_swapchainRequest = {width, height};
    m_swapchainStale = false;

    VkFormatProperties properties{};
    api.GetPhysicalDeviceFormatProperties(m_context.physicalDevice, format.format, &properties);
    m_swapchainBlit = (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;

    const VkResult imagesListed = Vulkan::EnumerateVulkan(m_swapchainImages, [&](uint32_t * count, VkImage * data) {
        return api.GetSwapchainImagesKHR(m_context.device, m_swapchain, count, data);
    });
    if (m_swapchainImages.empty())
    {
        ReportFailure("vkGetSwapchainImagesKHR", imagesListed);
        DestroySwapchain();
        return false;
    }
    const VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    m_renderDone.assign(m_swapchainImages.size(), VK_NULL_HANDLE);
    for (VkSemaphore & semaphore : m_renderDone)
    {
        if (api.CreateSemaphore(m_context.device, &semaphoreInfo, nullptr, &semaphore) != VK_SUCCESS)
        {
            DestroySwapchain();
            return false;
        }
    }
    return true;
}

void UiPresenter::DestroySwapchain()
{
    if (m_context.device == VK_NULL_HANDLE)
    {
        return;
    }
    if (m_swapchain != VK_NULL_HANDLE)
    {
        m_api->DeviceWaitIdle(m_context.device);
    }
    for (VkSemaphore semaphore : m_renderDone)
    {
        m_api->DestroySemaphore(m_context.device, semaphore, nullptr);
    }
    m_renderDone.clear();
    m_swapchainImages.clear();
    if (m_swapchain != VK_NULL_HANDLE)
    {
        m_api->DestroySwapchainKHR(m_context.device, m_swapchain, nullptr);
        m_swapchain = VK_NULL_HANDLE;
    }
}

bool UiPresenter::CreateTarget(uint32_t width, uint32_t height)
{
    DestroyTarget();
    const Api & api = *m_api;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = kTargetFormat;
    info.extent = {width, height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (api.CreateImage(m_context.device, &info, nullptr, &m_target) != VK_SUCCESS)
    {
        m_target = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements requirements{};
    api.GetImageMemoryRequirements(m_context.device, m_target, &requirements);
    VkPhysicalDeviceMemoryProperties memory{};
    api.GetPhysicalDeviceMemoryProperties(m_context.physicalDevice, &memory);
    uint32_t type = UINT32_MAX;
    for (uint32_t index = 0; index < memory.memoryTypeCount && type == UINT32_MAX; index++)
    {
        if ((requirements.memoryTypeBits & (1u << index)) != 0 && (memory.memoryTypes[index].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0)
        {
            type = index;
        }
    }
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = type;
    if (type == UINT32_MAX || api.AllocateMemory(m_context.device, &allocation, nullptr, &m_targetMemory) != VK_SUCCESS ||
        api.BindImageMemory(m_context.device, m_target, m_targetMemory, 0) != VK_SUCCESS)
    {
        DestroyTarget();
        return false;
    }
    m_targetExtent = {width, height};
    return true;
}

void UiPresenter::DestroyTarget()
{
    if (m_target != VK_NULL_HANDLE)
    {
        m_api->DestroyImage(m_context.device, m_target, nullptr);
        m_target = VK_NULL_HANDLE;
    }
    if (m_targetMemory != VK_NULL_HANDLE)
    {
        m_api->FreeMemory(m_context.device, m_targetMemory, nullptr);
        m_targetMemory = VK_NULL_HANDLE;
    }
    m_targetExtent = {};
}

VkCommandBuffer UiPresenter::BeginFrame(uint32_t width, uint32_t height, VkImage & image)
{
    if (m_context.device == VK_NULL_HANDLE || width == 0 || height == 0)
    {
        return VK_NULL_HANDLE;
    }
    const Api & api = *m_api;
    WaitFrame();
    if (m_surface == VK_NULL_HANDLE && !CreateSurface())
    {
        return VK_NULL_HANDLE;
    }
    if ((m_targetExtent.width != width || m_targetExtent.height != height) && !CreateTarget(width, height))
    {
        return VK_NULL_HANDLE;
    }

    // A Wayland surface has no size of its own, so the driver may never report a resized window:
    // the old images would then be stretched to the new size.
    if (m_swapchainRequest.width != width || m_swapchainRequest.height != height)
    {
        m_swapchainStale = true;
    }

    bool acquired = false;
    for (int attempt = 0; attempt < 2 && !acquired; attempt++)
    {
        if ((m_swapchain == VK_NULL_HANDLE || m_swapchainStale) && !CreateSwapchain(width, height))
        {
            return VK_NULL_HANDLE;
        }
        LogFrameStep("acquiring an image");
        const VkResult result = api.AcquireNextImageKHR(m_context.device, m_swapchain, UINT64_MAX, m_imageAcquired, VK_NULL_HANDLE, &m_imageIndex);
        if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
        {
            acquired = true;
            m_swapchainStale = result == VK_SUBOPTIMAL_KHR;
        }
        else if (result == VK_ERROR_OUT_OF_DATE_KHR)
        {
            m_swapchainStale = true;
        }
        else
        {
            ReportFailure("vkAcquireNextImageKHR", result);
            if (result == VK_ERROR_SURFACE_LOST_KHR)
            {
                ReleaseWindow();
            }
            return VK_NULL_HANDLE;
        }
    }
    if (!acquired)
    {
        return VK_NULL_HANDLE;
    }

    api.ResetCommandBuffer(m_commandBuffer, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    api.BeginCommandBuffer(m_commandBuffer, &begin);
    Barrier(api.CmdPipelineBarrier, m_commandBuffer, m_target, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    image = m_target;
    return m_commandBuffer;
}

void UiPresenter::EndFrame()
{
    const Api & api = *m_api;
    const VkImage output = m_swapchainImages[m_imageIndex];
    Barrier(api.CmdPipelineBarrier, m_commandBuffer, m_target, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    Barrier(api.CmdPipelineBarrier, m_commandBuffer, output, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkImageSubresourceLayers color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    const bool sameShape = m_swapchainFormat == kTargetFormat && m_swapchainExtent.width == m_targetExtent.width && m_swapchainExtent.height == m_targetExtent.height;
    if (m_swapchainBlit && !sameShape)
    {
        VkImageBlit region{};
        region.srcSubresource = color;
        region.srcOffsets[1] = {static_cast<int32_t>(m_targetExtent.width), static_cast<int32_t>(m_targetExtent.height), 1};
        region.dstSubresource = color;
        region.dstOffsets[1] = {static_cast<int32_t>(m_swapchainExtent.width), static_cast<int32_t>(m_swapchainExtent.height), 1};
        api.CmdBlitImage(m_commandBuffer, m_target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, output, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
    }
    else
    {
        VkImageCopy region{};
        region.srcSubresource = color;
        region.dstSubresource = color;
        region.extent = {std::min(m_targetExtent.width, m_swapchainExtent.width), std::min(m_targetExtent.height, m_swapchainExtent.height), 1};
        api.CmdCopyImage(m_commandBuffer, m_target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, output, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    Barrier(api.CmdPipelineBarrier, m_commandBuffer, output, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    api.EndCommandBuffer(m_commandBuffer);

    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &m_imageAcquired;
    submit.pWaitDstStageMask = &waitStage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &m_commandBuffer;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &m_renderDone[m_imageIndex];
    LogFrameStep("submitting the frame");
    const VkResult submitted = api.QueueSubmit(m_queue, 1, &submit, m_frameDone);
    if (submitted != VK_SUCCESS)
    {
        ReportFailure("vkQueueSubmit", submitted);
        m_swapchainStale = true;
        return;
    }
    m_framePending = true;

    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &m_renderDone[m_imageIndex];
    present.swapchainCount = 1;
    present.pSwapchains = &m_swapchain;
    present.pImageIndices = &m_imageIndex;
    LogFrameStep("presenting the frame");
    const VkResult result = api.QueuePresentKHR(m_queue, &present);
    m_framePresented = true;
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR)
    {
        m_swapchainStale = true;
    }
    else if (result != VK_SUCCESS)
    {
        ReportFailure("vkQueuePresentKHR", result);
        if (result == VK_ERROR_SURFACE_LOST_KHR)
        {
            ReleaseWindow();
        }
    }
}
