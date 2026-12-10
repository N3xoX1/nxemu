#include "render_window.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_common/settings.h"
#include "yuzu_video_core/frontend/graphics_context.h"
#include <string>
#if defined(__ANDROID__)
#include <dlfcn.h>
#include <nxemu-core/settings/identifiers.h>
#include <yuzu_common/dynamic_library.h>
#include <adrenotools/driver.h>
#endif
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-module-spec/video.h>

extern IModuleSettings * g_settings;

#if defined(__ANDROID__)

class GraphicsContext_Android final : public Core::Frontend::GraphicsContext
{
public:
    explicit GraphicsContext_Android(std::shared_ptr<Common::DynamicLibrary> driver_library) :
        m_driver_library{std::move(driver_library)}
    {
    }

    std::shared_ptr<Common::DynamicLibrary> GetDriverLibrary() override
    {
        return m_driver_library;
    }

private:
    std::shared_ptr<Common::DynamicLibrary> m_driver_library;
};

std::shared_ptr<Common::DynamicLibrary> LoadAndroidVulkanDriverFromSettings()
{
    const std::string hook_lib_dir = g_settings != nullptr ? g_settings->GetString(NXCoreSetting::GpuHookLibDir) : "";
    if (!hook_lib_dir.empty())
    {
        const std::string custom_driver_dir = g_settings->GetString(NXCoreSetting::GpuCustomDriverDir);
        const std::string custom_driver_name = g_settings->GetString(NXCoreSetting::GpuCustomDriverName);
        const std::string file_redirect_dir = g_settings->GetString(NXCoreSetting::GpuFileRedirectDir);

        void * handle{};
        const char * file_redirect_dir_ptr{};
        int feature_flags{};

        if (!file_redirect_dir.empty())
        {
            feature_flags |= ADRENOTOOLS_DRIVER_FILE_REDIRECT;
            file_redirect_dir_ptr = file_redirect_dir.c_str();
        }

        if (!custom_driver_name.empty())
        {
            handle = adrenotools_open_libvulkan(RTLD_NOW, feature_flags | ADRENOTOOLS_DRIVER_CUSTOM, nullptr, hook_lib_dir.c_str(), custom_driver_dir.c_str(), custom_driver_name.c_str(), file_redirect_dir_ptr, nullptr);
        }

        if (handle == nullptr)
        {
            handle = adrenotools_open_libvulkan(RTLD_NOW, feature_flags, nullptr, hook_lib_dir.c_str(), nullptr, nullptr, file_redirect_dir_ptr, nullptr);
        }

        if (handle != nullptr)
        {
            return std::make_shared<Common::DynamicLibrary>(handle);
        }
    }

    std::shared_ptr<Common::DynamicLibrary> fallback = std::make_shared<Common::DynamicLibrary>();
    if (fallback->Open("libvulkan.so"))
    {
        return fallback;
    }
    return {};
}

std::shared_ptr<Common::DynamicLibrary> & AndroidVulkanDriverCache()
{
    static std::shared_ptr<Common::DynamicLibrary> library;
    return library;
}

#endif // defined(__ANDROID__)

class DummyContext : public Core::Frontend::GraphicsContext
{
};

RenderWindow::RenderWindow(IRenderWindow & renderWindow) :
    m_renderWindow(renderWindow),
    m_firstFrame(false)
{
    window_info.display_connection = renderWindow.DisplayConnection();
    window_info.render_surface = renderWindow.RenderSurface();
    window_info.render_surface_scale = renderWindow.WindowSystem() == RenderWindowSystem::Cocoa ? renderWindow.PixelRatio() : 1.0f;
    switch (renderWindow.WindowSystem())
    {
    case RenderWindowSystem::Windows:
        window_info.type = Core::Frontend::WindowSystemType::Windows;
        break;
    case RenderWindowSystem::Wayland:
        window_info.type = Core::Frontend::WindowSystemType::Wayland;
        break;
    case RenderWindowSystem::Cocoa:
        window_info.type = Core::Frontend::WindowSystemType::Cocoa;
        break;
    case RenderWindowSystem::Android:
        window_info.type = Core::Frontend::WindowSystemType::Android;
        break;
    case RenderWindowSystem::X11:
        window_info.type = Core::Frontend::WindowSystemType::X11;
        break;
    case RenderWindowSystem::Default:
        window_info.type = Core::Frontend::WindowSystemType::Headless;
        window_info.display_connection = nullptr;
        window_info.render_surface = nullptr;
        break;
    }
    NotifyClientAreaSizeChanged({0, 0});
    UpdateCurrentFramebufferLayout(640, 480);
}

void RenderWindow::RefreshRenderSurface()
{
    window_info.render_surface = m_renderWindow.RenderSurface();
}

void RenderWindow::OnFrameDisplayed()
{
    if (!m_firstFrame)
    {
        m_firstFrame = true;
        g_settings->SetBool(NXCoreSetting::DisplayedFrames, true);
    }
}

void RenderWindow::OnFramePresented(void * surface, uint32_t frame_interval_ns)
{
    m_renderWindow.OnFramePresented(surface, frame_interval_ns);
}

std::unique_ptr<Core::Frontend::GraphicsContext> RenderWindow::CreateSharedContext() const
{
#if defined(__ANDROID__)
    if (!AndroidVulkanDriverCache())
    {
        AndroidVulkanDriverCache() = LoadAndroidVulkanDriverFromSettings();
    }
    if (const std::shared_ptr<Common::DynamicLibrary> & library = AndroidVulkanDriverCache(); library && library->IsOpen())
    {
        return std::make_unique<GraphicsContext_Android>(library);
    }
#endif
    return std::make_unique<DummyContext>();
}

bool RenderWindow::IsShown() const
{
    return true;
}
