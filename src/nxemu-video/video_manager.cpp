#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/display_pace.h"
#include "yuzu_video_core/host1x/ffmpeg/device_cache.h"
#include "yuzu_video_core/mapping_changes.h"
#include "render_window.h"
#include "video_manager.h"
#include "yuzu_video_core/shader_profile_export.h"
#include "yuzu_video_core/shader_profile_layout.h"
#include "yuzu_video_core/shader_profile.h"
#include "yuzu_video_core/shader_profile_identity.h"
#include "yuzu_common/fs/path_util.h"
#include "video_settings.h"
#include "yuzu_video_core/capture.h"
#include "yuzu_video_core/capture/gpu_capture.h"
#include "yuzu_video_core/capture/gpu_capture_state.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dma_pusher.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/video_core.h"
#include "yuzu_video_core/gpu_time_status.h"
#include "yuzu_video_core/presentation_status.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/gpu_state.h"
#include "yuzu_video_core/renderer_base.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include <nxemu-core/settings/identifiers.h>
#include "yuzu_video_core/shader_notify.h"
#include "yuzu_video_core/texture_cache/cpu_read_textures.h"
#include "yuzu_video_core/textures/decoders.h"
#include "common/polyfill_thread.h"
#include "common/state_block.h"
#include "nxemu-video/video_settings.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <cstring>
#include <algorithm>
#include <future>
#include <memory>
#include <thread>
#include <tuple>
#include <vector>

extern IModuleSettings * g_settings;
extern const char * const g_shaderRevision;

namespace
{
std::string TextOrEmpty(const char * value)
{
    return value ? std::string(value) : std::string();
}

std::filesystem::path Utf8PathOrEmpty(const char * value)
{
    return std::filesystem::u8path(TextOrEmpty(value));
}

void NotifyDiskCacheProgress(VideoCore::LoadCallbackStage stage, std::size_t value, std::size_t total)
{
    if (g_settings == nullptr)
    {
        return;
    }
    g_settings->SetInt(NXCoreSetting::DiskCacheLoadStage, static_cast<int32_t>(stage));
    g_settings->SetInt(NXCoreSetting::DiskCacheLoadCurrent, static_cast<int32_t>(value));
    g_settings->SetInt(NXCoreSetting::DiskCacheLoadTotal, static_cast<int32_t>(total));
    g_settings->SetInt(NXCoreSetting::DiskCacheLoadTick, g_settings->GetInt(NXCoreSetting::DiskCacheLoadTick) + 1);
}
} // namespace

bool VideoManager::ProcessShaderProfile(const ShaderProfileTask & task, IShaderProfileProgress & progress,
                                        ShaderProfileResult & result, char * error, uint32_t error_size)
{
    try
    {
        if (!task.title_id || !task.profile || !task.game_root) throw std::runtime_error("Missing shader profile task inputs");
        if (task.importing)
        {
            if(!progress.ProfileProgress("profile",0,1))throw std::runtime_error("Shader profile operation cancelled");
            const VideoCommon::ShaderProfile::ProfileInspection metadata=VideoCommon::ShaderProfile::Inspect(Utf8PathOrEmpty(task.profile),task.title_id);
            if(!progress.ProfileProgress("profile",1,1))throw std::runtime_error("Shader profile operation cancelled");
            result.graphics=metadata.graphics;result.compute=metadata.compute;
            result.unresolved=metadata.unresolved;result.bytes=metadata.bytes;
            result.programs=metadata.programs;result.environments=metadata.environments;
            result.versions=metadata.versions;
            if(const std::string context=TextOrEmpty(task.context);!context.empty())
                result.context_match=metadata.primary_context==context?2U:
                    std::find(metadata.contexts.begin(),metadata.contexts.end(),context)!=metadata.contexts.end()?1U:0U;
            // The reader limits each text to its buffer; the copies always fit.
            std::snprintf(result.label,sizeof(result.label),"%s",metadata.label.c_str());
            std::snprintf(result.revision,sizeof(result.revision),"%s",metadata.revision.c_str());
            std::snprintf(result.note,sizeof(result.note),"%s",metadata.note.c_str());
            result.full_game=metadata.full_game;
            result.synthetic=metadata.synthetic;result.played=metadata.played;
            std::string targets;
            for(const VideoCommon::ShaderProfile::GameVersion& version:metadata.targets)
                if(const std::string text=VideoCommon::ShaderProfile::GameVersionText(version);!text.empty()&&targets.size()+text.size()+1<sizeof(result.targets))
                    targets+=(targets.empty()?"":"\n")+text;
            std::snprintf(result.targets,sizeof(result.targets),"%s",targets.c_str());
            return true;
        }
        VideoCommon::ShaderProfile::ExportOptions options;
        options.cache = Utf8PathOrEmpty(task.cache);
        options.recording = Utf8PathOrEmpty(task.recording);
        options.context = VideoCommon::ShaderProfile::RecordingContext(options.recording);
        if (!VideoCommon::ShaderProfile::ValidContext(options.context))
            throw std::runtime_error("Play and stop this base/update with identified game content before exporting a profile");
        options.game_root = Utf8PathOrEmpty(task.game_root);
        options.output = Utf8PathOrEmpty(task.profile);
        options.index = Utf8PathOrEmpty(task.index);
        options.title_id = task.title_id;
        options.base = TextOrEmpty(task.base);
        options.update = TextOrEmpty(task.update);
        options.automatic_sources = true;
        options.label = TextOrEmpty(task.label);
        options.previous = Utf8PathOrEmpty(task.previous);
        options.revision = TextOrEmpty(task.revision);
        options.note = TextOrEmpty(task.note);
        options.full_game = task.full_game;
        options.drop_unconfirmed = !task.keep_unconfirmed;
        options.compact = task.compact;
        options.allow_partial = true;
        options.progress = [&](const char * phase, uint64_t done, uint64_t total) { return progress.ProfileProgress(phase, done, total); };
        const VideoCommon::ShaderProfile::ExportReport r = VideoCommon::ShaderProfile::Export(options);
        result = {r.programs, r.environments, r.graphics, r.compute, r.unresolved, r.missing, r.reused, r.bytes, r.seconds};
        result.inherited = r.inherited;
        result.dropped_recipes = r.dropped_recipes;
        result.dropped_versions = r.dropped_versions;
        result.dropped_unconfirmed = r.dropped_unconfirmed;
        if (r.dropped_unrepresentable)
            LOG_WARNING(Render, "Shader export left out {} recipes whose guest state has no register form",
                        r.dropped_unrepresentable);
        result.versions = r.versions;
        result.previous = r.previous == VideoCommon::ShaderProfile::ExportReport::Previous::Merged ? ShaderProfilePrevious::Merged
            : r.previous == VideoCommon::ShaderProfile::ExportReport::Previous::Unreadable ? ShaderProfilePrevious::Unreadable
                                                                                         : ShaderProfilePrevious::None;
        return true;
    }
    catch (const std::exception & exception)
    {
        if (error && error_size) std::snprintf(error, error_size, "%s", exception.what());
        return false;
    }
}

struct VideoManager::Impl
{
    Impl(IRenderWindow & window, ISystemModules & modules) :
        m_window(window),
        m_modules(modules)
    {
    }

    ~Impl()
    {
        Shutdown();
    }

    void StopInitialization(bool wait = true)
    {
        m_initStop.request_stop();
        if (m_gpuCore)
        {
            m_gpuCore->NotifyShutdown();
        }
        if (!wait)
        {
            return;
        }
        // The loader captures this and may still access the GPU, window and Host1x.
        if (m_init.valid())
        {
            m_init.wait();
        }
        if (m_gpuCore)
        {
            m_gpuCore->WaitForComposite();
            // Stop GPU workers and release sync-operation waiters before OS shutdown
            // waits for guest threads to terminate.
            m_gpuCore->Shutdown();
        }
    }

    void Shutdown()
    {
        StopInitialization();
        m_gpuCore.reset();
        m_memoryManagerRegistry.Clear();
        m_display.reset();
        m_emuWindow.reset();
        VideoCapture::Recorder::Shutdown();
        m_host1x.reset();
        FFmpeg::ReleaseHardwareDecoderDevices();
    }

    RenderWindow & EnsureEmuWindow()
    {
        if (m_emuWindow == nullptr)
        {
            m_emuWindow = std::make_unique<RenderWindow>(m_window);
        }
        return *m_emuWindow;
    }

    Vulkan::Display * EnsureDisplay()
    {
        // The Metal renderer shows its frames through the Vulkan display too: the
        // display owns the window and draws the interface.
        if (m_display || (videoSettings.renderer_backend != RendererBackend::Vulkan &&
                          videoSettings.renderer_backend != RendererBackend::Metal))
        {
            return m_display.get();
        }
        m_display = VideoCore::CreateDisplay(EnsureEmuWindow());
        return m_display.get();
    }

    bool Initialize()
    {
        m_host1x = std::make_unique<Tegra::Host1x::Host1x>(m_modules.OperatingSystem().DeviceMemory());
        // No process yet: the program id is recorded with each channel (ChannelInit)
        VideoCapture::Recorder::StartFromEnvironment(m_host1x->MemoryManager(), 0);
        return true;
    }

    void SystemReady(IFunctionHooks & functionHooks)
    {
        m_cpuReadTextures.reset();
        if (Settings::AreCpuReadTexturesCopiedBack())
        {
            m_cpuReadTextures = std::make_shared<VideoCommon::CpuReadTextures>();
            m_cpuReadTextures->HookFunctions(functionHooks);
        }
    }

    void EmulationStarting(void)
    {
        StopInitialization();
        g_settings->SetInt(NXCoreSetting::GpuInitializationState, (int32_t)GpuInitializationState::Preparing);
        m_gpuCore.reset();
        FFmpeg::WarmHardwareDecoderDevices();
        m_memoryManagerRegistry.Clear();
        g_settings->SetBool(NXCoreSetting::DisplayedFrames, false);

        Layout::FramebufferLayout layout;
        if (m_emuWindow)
        {
            layout = m_emuWindow->GetFramebufferLayout();
        }
        m_emuWindow = nullptr;
        m_emuWindow = std::make_unique<RenderWindow>(m_window);
        m_emuWindow->UpdateCurrentFramebufferLayout(layout.width, layout.height);
        m_gpuCore = VideoCore::CreateGPU(m_modules, *(m_emuWindow.get()), *m_host1x, EnsureDisplay(), m_cpuReadTextures);
        if (!m_gpuCore)
        {
            // Wake the CPU thread and let the frontend stop the launch with an error.
            g_settings->SetInt(NXCoreSetting::GpuInitializationState, (int32_t)GpuInitializationState::Failed);
            return;
        }
        LOG_INFO(Render, "GPU accuracy features: {}", Settings::DescribeGpuAccuracy());
        LOG_INFO(Render, "GPU synchronization level: {}", Settings::DescribeGpuSyncLevel());
        m_initStop = std::stop_source{};
        // An import session loads the game only to import its shaders.
        std::string import_file = g_settings->GetString(NXCoreSetting::ShaderImportFile);
        g_settings->SetString(NXCoreSetting::ShaderImportError, "");
        g_settings->SetBool(NXCoreSetting::ShaderRecordingOff, false);
        m_init = std::async(std::launch::async, [this, stop_token = m_initStop.get_token(), import_file = std::move(import_file)]() {
            const bool importing = !import_file.empty();
            VideoCore::ShaderImportRequest import_request{
                .file = import_file,
                .loader = &m_modules.Systemloader(),
                .import_only = importing,
                .build = g_shaderRevision,
            };
            if (!importing && (videoSettings.renderer_backend == RendererBackend::Metal ||
                               videoSettings.renderer_backend == RendererBackend::Vulkan))
            {
                if (const char* path = std::getenv("NXEMU_IMPORT_NXSHADER"); path && *path)
                    import_request.file = path;
            }
            // Shared with the loader's workers: some still run when it returns after a cancel.
            const VideoCore::DiskResourceLoadCallback progress = [state = std::make_shared<VideoCore::LoadProgress>(NotifyDiskCacheProgress)](VideoCore::LoadCallbackStage stage, std::size_t value, std::size_t total) {
                (*state)(stage, value, total);
            };
            progress(VideoCore::LoadCallbackStage::Prepare, 0, 0);
            if (importing && !videoSettings.use_disk_shader_cache)
            {
                import_request.error = "Turn on the disk shader cache to import shaders";
            }
            else if (videoSettings.use_disk_shader_cache && !stop_token.stop_requested())
            {
                const uint64_t program_id = m_modules.OperatingSystem().GetProgramId();
                try {
                    const VideoCommon::ShaderProfile::LoadedContentDescription content = VideoCommon::ShaderProfile::DescribeLoadedContent(m_modules.Systemloader(), program_id);
                    if (!content.context.empty()) {
                        import_request.base_version = content.provenance["base_version"].asString();
                        import_request.update_version = content.provenance["update_version"].asString();
                        const std::filesystem::path cache = Common::FS::GetYuzuPath(Common::FS::YuzuPath::ShaderDir) / fmt::format("{:016x}", program_id);
                        const bool modded = content.context != content.game_context;
                        g_settings->SetBool(NXCoreSetting::ShaderRecordingOff, modded);
                        // Provenance describes the game's own files, which imports target even with mods.
                        try {
                            VideoCommon::ShaderProfile::SaveProvenance(cache, content.provenance);
                        } catch (const std::exception & error) {
                            LOG_WARNING(Render, "Cannot save captured game version: {}", error.what());
                        }
                        LOG_INFO(Render, "Shader capture version: {}{} (context {})",
                            VideoCommon::ShaderProfile::RecordedVersionLabel(content.provenance),
                            modded ? " with ExeFS patches or cheats, not recorded" : "", content.context);
                    }
                    m_gpuCore->Renderer().ReadRasterizer()->LoadDiskResources(
                        program_id, stop_token, progress,
                        content.context,
                        g_settings->GetString(NXCoreSetting::GameFile),
                        content.game_context,
                        &import_request);
                } catch (const std::exception& exception) {
                    // std::async stores exceptions in its future. If one escapes here,
                    // Start is never called and guest GPU requests wait indefinitely.
                    LOG_ERROR(Render, "Shader cache loading failed: {}", exception.what());
                    if (importing && import_request.error.empty()) import_request.error = exception.what();
                }
            }
            progress(VideoCore::LoadCallbackStage::Complete, 0, 0);

            if (importing && !import_request.imported && import_request.error.empty())
            {
                import_request.error = stop_token.stop_requested() ? "Shader import cancelled" : "No shaders were imported";
            }
            // Even after cancellation, drain GPU calls before OS shutdown joins their callers.
            m_gpuCore->Start();
            if (!stop_token.stop_requested())
            {
                if (importing)
                {
                    g_settings->SetString(NXCoreSetting::ShaderImportError, import_request.imported ? "" : import_request.error.c_str());
                }
                g_settings->SetInt(NXCoreSetting::GpuInitializationState,
                                   (int32_t)(importing ? GpuInitializationState::Finished : GpuInitializationState::Ready));
            }
        });
    }
    std::unique_ptr<Tegra::Host1x::Host1x> m_host1x;
    std::unique_ptr<RenderWindow> m_emuWindow;
    VideoCore::DisplayPtr m_display;
    std::shared_ptr<VideoCommon::CpuReadTextures> m_cpuReadTextures;
    std::unique_ptr<Tegra::GPU> m_gpuCore;
    IRenderWindow & m_window;
    ISystemModules & m_modules;
    Tegra::MemoryManagerRegistry m_memoryManagerRegistry;
    std::future<void> m_init;
    std::stop_source m_initStop;
};

VideoManager::VideoManager(IRenderWindow & window, ISystemModules & modules) :
    impl{ std::make_unique<Impl>(window, modules) }
{
}

VideoManager::~VideoManager() = default;

void VideoManager::SystemReady(IFunctionHooks & functionHooks)
{
    impl->SystemReady(functionHooks);
}

void VideoManager::EmulationStarting()
{
    impl->EmulationStarting();
    VideoCore::presentation_status.Reset();
    VideoCore::gpu_time_status.Measure(false);
}

void VideoManager::EmulationStopping(bool wait)
{
    impl->StopInitialization(wait);
}

bool VideoManager::Initialize()
{
    SetupVideoSetting();
    VideoCore::presentation_status.Reset();
    return impl->Initialize();
}

void VideoManager::Shutdown()
{
    impl->Shutdown();
    VideoCore::presentation_status.Reset();
};

uint32_t VideoManager::AllocAsEx(uint64_t addressSpaceBits, uint64_t splitAddress, uint64_t bigPageBits, uint64_t pageBits)
{
    std::shared_ptr<Tegra::MemoryManager> memory = std::make_shared<Tegra::MemoryManager>(impl->m_host1x->MemoryManager(), addressSpaceBits, splitAddress, bigPageBits, pageBits);
    impl->m_gpuCore->InitAddressSpace(*memory);

    const uint32_t id = impl->m_memoryManagerRegistry.AddMemoryManager(memory);
    if (const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire())
    {
        capture->Write(VideoCapture::Rec::AllocAs, id, addressSpaceBits, splitAddress, bigPageBits, pageBits);
    }
    return id;
}

uint64_t VideoManager::MapBufferEx(uint32_t gmmu, uint64_t gpuAddr, uint64_t deviceAddr, uint64_t size, uint16_t kind, bool isBigPages)
{
    std::shared_ptr<Tegra::MemoryManager> memory = impl->m_memoryManagerRegistry.GetMemoryManager(gmmu);
    if (memory == nullptr)
    {
        UNIMPLEMENTED();
        return 0;
    }
    if (const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire())
    {
        const uint8_t big = isBigPages ? 1 : 0;
        capture->Write(VideoCapture::Rec::MapBuffer, gmmu, gpuAddr, deviceAddr, size, kind, big);
    }
    impl->m_gpuCore->ChangeMapping({Tegra::MappingChange::Type::Map, std::move(memory), gpuAddr, deviceAddr,
                                    size, static_cast<Tegra::PTEKind>(kind), isBigPages});
    return gpuAddr;
}

uint64_t VideoManager::MapSparse(uint32_t gmmu, uint64_t gpuAddr, uint64_t size, bool isBigPages)
{
    std::shared_ptr<Tegra::MemoryManager> memory = impl->m_memoryManagerRegistry.GetMemoryManager(gmmu);
    if (memory == nullptr)
    {
        UNIMPLEMENTED();
        return 0;
    }
    if (const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire())
    {
        const uint8_t big = isBigPages ? 1 : 0;
        capture->Write(VideoCapture::Rec::MapSparse, gmmu, gpuAddr, size, big);
    }
    impl->m_gpuCore->ChangeMapping({Tegra::MappingChange::Type::MapSparse, std::move(memory), gpuAddr, 0,
                                    size, Tegra::PTEKind::INVALID, isBigPages});
    return gpuAddr;
}

void VideoManager::Unmap(uint32_t gmmu, uint64_t gpuAddr, uint64_t size)
{
    std::shared_ptr<Tegra::MemoryManager> memory = impl->m_memoryManagerRegistry.GetMemoryManager(gmmu);
    if (memory == nullptr)
    {
        UNIMPLEMENTED();
        return;
    }
    if (const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire())
    {
        capture->Write(VideoCapture::Rec::Unmap, gmmu, gpuAddr, size);
    }
    impl->m_gpuCore->ChangeMapping({Tegra::MappingChange::Type::Unmap, std::move(memory), gpuAddr, 0, size,
                                    Tegra::PTEKind::INVALID, false});
}

uint64_t VideoManager::Host1xMemoryAllocate(uint64_t size)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    std::scoped_lock memory_lock{impl->m_host1x->MemoryMutex()};
    const uint64_t result = impl->m_host1x->MemoryManager().Allocate(size);
    if (capture)
    {
        capture->Write(VideoCapture::Rec::Host1xMemoryAllocate, result, size);
    }
    return result;
}

uint32_t VideoManager::Host1xAllocatorAllocate(uint32_t size)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    std::scoped_lock memory_lock{impl->m_host1x->MemoryMutex()};
    Common::FlatAllocator<uint32_t, 0, 32> & gmmu_allocator = impl->m_host1x->Allocator();
    const uint32_t result = gmmu_allocator.Allocate(static_cast<uint32_t>(size));
    if (capture)
    {
        capture->Write(VideoCapture::Rec::Host1xAllocatorAllocate, result, size);
    }
    return result;
}

void VideoManager::Host1xAllocatorFree(uint32_t address, uint32_t size)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    std::scoped_lock memory_lock{impl->m_host1x->MemoryMutex()};
    impl->m_host1x->Allocator().Free(address, size);
    if (capture)
    {
        capture->Write(VideoCapture::Rec::Host1xAllocatorFree, address, size);
    }
}

void VideoManager::Host1xGMMUMap(uint64_t address, uint64_t virtual_address, uint64_t size)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    std::scoped_lock memory_lock{impl->m_host1x->MemoryMutex()};
    Tegra::MemoryManager & gmmu = impl->m_host1x->GMMU();
    gmmu.Map(static_cast<GPUVAddr>(address), virtual_address, size);
    if (capture)
    {
        capture->Write(VideoCapture::Rec::Host1xGMMUMap, address, virtual_address, size);
    }
}

void VideoManager::Host1xGMMUUnmap(uint64_t address, uint64_t size)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    // Unmapping can publish deferred buffers through the GPU scheduler. Take execution
    // before the Host1x lock, unless this is already the draw thread.
    const Tegra::ExecutionLock execution =
        !impl->m_gpuCore || VideoCore::gpu_thread_role == VideoCore::GpuThreadRole::Draw
            ? Tegra::ExecutionLock{} : impl->m_gpuCore->LockExecution();
    std::scoped_lock memory_lock{impl->m_host1x->MemoryMutex()};
    Tegra::MemoryManager & gmmu = impl->m_host1x->GMMU();
    gmmu.Unmap(static_cast<GPUVAddr>(address), size);
    if (capture)
    {
        capture->Write(VideoCapture::Rec::Host1xGMMUUnmap, address, size);
    }
}

void VideoManager::Host1xMemoryMap(uint64_t address, uint64_t virtualAddress, uint64_t size, uint64_t asid, bool track)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    std::scoped_lock memory_lock{impl->m_host1x->MemoryMutex()};
    impl->m_host1x->MemoryManager().Map(address, virtualAddress, size, Core::Asid{asid}, track);
    if (capture)
    {
        // After the mapping: the record carries the physical pages it resolved to
        capture->WriteMemoryMap(address, virtualAddress, size, asid, track);
    }
}

void VideoManager::Host1xMemoryUnmap(uint64_t address, uint64_t size)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    std::scoped_lock memory_lock{impl->m_host1x->MemoryMutex()};
    if (capture)
    {
        capture->Write(VideoCapture::Rec::Host1xMemoryUnmap, address, size);
    }
    impl->m_host1x->MemoryManager().Unmap(address, size);
}

void VideoManager::Host1xFree(uint64_t regionStart, uint64_t regionSize)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    std::scoped_lock memory_lock{impl->m_host1x->MemoryMutex()};
    if (capture)
    {
        capture->Write(VideoCapture::Rec::Host1xFree, regionStart, regionSize);
    }
    impl->m_host1x->MemoryManager().Free(regionStart, regionSize);
}

void VideoManager::Host1xMemoryTrackContinuity(uint64_t address, uint64_t virtualAddress, uint64_t size, uint64_t asid)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    std::scoped_lock memory_lock{impl->m_host1x->MemoryMutex()};
    impl->m_host1x->MemoryManager().TrackContinuity(address, virtualAddress, size, Core::Asid{asid});
    if (capture)
    {
        capture->Write(VideoCapture::Rec::Host1xTrackContinuity, address, virtualAddress, size, asid);
    }
}

uint64_t VideoManager::Host1xRegisterProcess(IMemory * memory)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    std::scoped_lock memory_lock{impl->m_host1x->MemoryMutex()};
    Core::Asid asid = impl->m_host1x->MemoryManager().RegisterProcess(memory);
    if (capture)
    {
        const uint64_t id = asid.id;
        capture->Write(VideoCapture::Rec::RegisterProcess, id);
    }
    return asid.id;
}

void VideoManager::Host1xUnregisterProcess(uint64_t asid)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    std::scoped_lock memory_lock{impl->m_host1x->MemoryMutex()};
    Tegra::MaxwellDeviceMemoryManager & smmu = impl->m_host1x->MemoryManager();
    if (capture)
    {
        capture->Write(VideoCapture::Rec::UnregisterProcess, asid);
    }
    smmu.UnregisterProcess(Core::Asid{asid});
}

void VideoManager::RequestComposite(VideoFramebufferConfig * layers, uint32_t layerCount, VideoNvFence * fences, uint32_t fenceCount)
{
    std::vector<Tegra::FramebufferConfig> output_layers;
    std::vector<VideoNvFence> output_fences(fences, fences + fenceCount);
    output_layers.reserve(layerCount);

    for (uint32_t i = 0; i < layerCount; i++)
    {
        output_layers.emplace_back(Tegra::FramebufferConfig{
            .address = layers[i].address,
            .offset = layers[i].offset,
            .width = layers[i].width,
            .height = layers[i].height,
            .stride = layers[i].stride,
            .pixel_format = layers[i].pixelFormat,
            .transform_flags = layers[i].transformFlags,
            .crop_rect = Common::Rectangle<int>{layers[i].cropLeft, layers[i].cropTop, layers[i].cropRight, layers[i].cropBottom },
            .blending = layers[i].blending,
            .frame_interval_ns = layers[i].frameIntervalNs,
        });
    }
    if (const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire())
    {
        if (capture->PollTrigger())
        {
            capture->StartHot(*impl->m_gpuCore);
        }
        if (capture->Recording())
        {
            capture->DiffMemory();
            capture->WriteParts(VideoCapture::Rec::Composite, {{&layerCount, sizeof(layerCount)},
                                                               {&fenceCount, sizeof(fenceCount)},
                                                               {layers, sizeof(VideoFramebufferConfig) * layerCount},
                                                               {fences, sizeof(VideoNvFence) * fenceCount}});
            capture->FrameDone();
        }
    }
    impl->m_gpuCore->RequestComposite(std::move(output_layers), std::move(output_fences));
}

void VideoManager::WaitForComposite()
{
    if (impl->m_gpuCore)
    {
        impl->m_gpuCore->WaitForComposite();
    }
}

void VideoManager::CancelPendingComposite()
{
    if (!impl->m_gpuCore)
    {
        return;
    }
    if (const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire())
    {
        // The submissions that signal this frame may never come: the replay must drop it too.
        if (capture->Recording() && impl->m_gpuCore->CompositeAwaitsFences())
        {
            capture->Write(VideoCapture::Rec::CancelComposite);
        }
    }
    impl->m_gpuCore->CancelPendingComposite();
}

void VideoManager::UpdateFramebufferLayout(uint32_t width, uint32_t height)
{
    if (const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire())
    {
        capture->Write(VideoCapture::Rec::FramebufferLayout, width, height);
    }
    RenderWindow & emuWindow = impl->EnsureEmuWindow();
    emuWindow.RefreshRenderSurface();
    emuWindow.UpdateCurrentFramebufferLayout(width, height);
}

bool VideoManager::MapToTouchScreen(float windowX, float windowY, float & touchX, float & touchY) const
{
    if (impl->m_emuWindow == nullptr || impl->m_emuWindow->GetFramebufferLayout().screen.IsEmpty())
    {
        return false;
    }
    const uint32_t framebufferX = static_cast<uint32_t>(std::max(windowX, 0.0f));
    const uint32_t framebufferY = static_cast<uint32_t>(std::max(windowY, 0.0f));
    std::tie(touchX, touchY) = impl->m_emuWindow->MapToTouchScreen(framebufferX, framebufferY);
    return true;
}

void VideoManager::CaptureWaitForSubmissions()
{
    if (impl->m_gpuCore)
    {
        impl->m_gpuCore->WaitForSubmittedCommands();
    }
}

bool VideoManager::CaptureCompositeAwaitsFences()
{
    return impl->m_gpuCore && impl->m_gpuCore->CompositeAwaitsFences();
}

bool VideoManager::CaptureLoadState(uint16_t type, const uint8_t * data, uint32_t size)
{
    if (!impl->m_gpuCore)
    {
        return false;
    }
    Tegra::GPU & gpu = *impl->m_gpuCore;
    const std::span<const uint8_t> payload{data, size};
    bool result = false;
    gpu.RunOnGpuThread([&] {
        if (type == static_cast<uint16_t>(VideoCapture::Rec::SyncpointState))
        {
            result = VideoCapture::StateAccess::LoadSyncpoints(gpu.Host1x().GetSyncpointManager(), payload);
            return;
        }
        if (type != static_cast<uint16_t>(VideoCapture::Rec::ChannelState) || size < sizeof(int32_t))
        {
            return;
        }
        int32_t bindId = 0;
        memcpy(&bindId, data, sizeof(bindId));
        for (const std::shared_ptr<Tegra::Control::ChannelState> & channel : gpu.ChannelStates())
        {
            if (channel->bind_id == bindId && channel->initialized)
            {
                gpu.BindChannel(*channel);
                result = VideoCapture::StateAccess::LoadChannel(*channel, payload.subspan(sizeof(int32_t)));
                return;
            }
        }
    });
    return result;
}

uint32_t VideoManager::GetLinearAppletCaptureBuffer(uint8_t * out, uint32_t out_size, uint32_t * out_width, uint32_t * out_height)
{
    using namespace VideoCore::Capture;
    constexpr uint32_t linear_size = LinearWidth * LinearHeight * BytesPerPixel;
    if (out_width != nullptr)
    {
        *out_width = LinearWidth;
    }
    if (out_height != nullptr)
    {
        *out_height = LinearHeight;
    }
    if (out == nullptr || out_size < linear_size)
    {
        return linear_size;
    }

    std::vector<uint8_t> tiled(TiledSize);
    GetAppletCaptureBuffer(tiled.data(), static_cast<uint32_t>(tiled.size()));
    std::vector<uint8_t> linear(linear_size);
    Tegra::Texture::UnswizzleTexture(linear, tiled, BytesPerPixel, LinearWidth, LinearHeight, LinearDepth, BlockHeight, BlockDepth);
    std::memcpy(out, linear.data(), linear_size);
    return linear_size;
}

bool VideoManager::AttachInterface(VideoInterfaceDevice * device)
{
    Vulkan::Display * display = impl->EnsureDisplay();
    return display != nullptr && device != nullptr && VideoCore::AttachInterface(*display, *device);
}

bool VideoManager::BeginInterfaceFrame(uint32_t width, uint32_t height, VideoInterfaceFrame * frame)
{
    if (!impl->m_display || frame == nullptr || width == 0 || height == 0)
    {
        return false;
    }
    return VideoCore::BeginInterfaceFrame(*impl->m_display, width, height, *frame);
}

void VideoManager::EndInterfaceFrame(const VideoInterfaceArea * gameArea)
{
    VideoCore::EndInterfaceFrame(*impl->m_display, gameArea);
}

void VideoManager::WaitInterfaceIdle()
{
    if (impl->m_display)
    {
        VideoCore::WaitInterfaceIdle(*impl->m_display);
    }
}

void VideoManager::NotifyWindowChanged()
{
    if (impl->m_emuWindow)
    {
        impl->m_emuWindow->RefreshRenderSurface();
    }
}

IChannelState * VideoManager::AllocateChannel()
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    IChannelState * channel = new IChannelStatePtr(*impl->m_gpuCore, impl->m_memoryManagerRegistry, impl->m_gpuCore->AllocateChannel());
    if (capture)
    {
        const int32_t bind_id = channel->BindId();
        capture->Write(VideoCapture::Rec::AllocateChannel, bind_id);
    }
    return channel;
}

void VideoManager::PushGPUEntries(int32_t bindId, const uint64_t * commandList, uint32_t commandListSize, const uint32_t * prefetchCommandlist, uint32_t prefetchCommandlistSize)
{
    Tegra::CommandList entries(commandListSize);
    memcpy(entries.command_lists.data(), commandList, sizeof(uint64_t) * commandListSize);
    if (prefetchCommandlistSize > 0)
    {
        entries.prefetch_command_list.resize(prefetchCommandlistSize);
        memcpy(entries.prefetch_command_list.data(), prefetchCommandlist, sizeof(uint32_t) * prefetchCommandlistSize);
    }
    if (const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire())
    {
        // Held while queuing: the GPU must see submissions in the recorded order
        if (capture->Recording())
        {
            capture->DiffMemory();
            capture->WriteParts(VideoCapture::Rec::Submit, {{&bindId, sizeof(bindId)},
                                                            {&commandListSize, sizeof(commandListSize)},
                                                            {&prefetchCommandlistSize, sizeof(prefetchCommandlistSize)},
                                                            {commandList, sizeof(uint64_t) * commandListSize},
                                                            {prefetchCommandlist, sizeof(uint32_t) * prefetchCommandlistSize}});
        }
        impl->m_gpuCore->PushGPUEntries(bindId, std::move(entries));
        return;
    }
    impl->m_gpuCore->PushGPUEntries(bindId, std::move(entries));
}

void VideoManager::PushCommandBuffer(int32_t bindId, const uint32_t * commandList, uint32_t commandListSize)
{
    Tegra::ChCommandHeaderList cmdlist(commandListSize);
    memcpy(cmdlist.data(), commandList, sizeof(Tegra::ChCommandHeader) * commandListSize);
    impl->m_gpuCore->PushCommandBuffer(bindId, cmdlist);
}

RasterizerDownloadArea VideoManager::HandleRasterizerDownload(const uint8_t * pointer, uint64_t size, RasterizerDownloadArea current_area)
{
    if (impl == nullptr || impl->m_gpuCore == nullptr || impl->m_host1x == nullptr || pointer == nullptr || size == 0)
    {
        return current_area;
    }
    thread_local Common::ScratchBuffer<uint32_t> scratch;
    RasterizerDownloadArea area = current_area;
    impl->m_host1x->MemoryManager().ApplyOpOnPointer(pointer, scratch, [&](DAddr address) {
        const DAddr end_address = address + size;
        if (current_area.pending_result) {
            area.deferred = impl->m_gpuCore->AwaitPendingResult(address, size, current_area.kick) || area.deferred;
            return;
        }
        if (current_area.native_read) {
            const bool deferred = impl->m_gpuCore->OnNativeCPURead(address, size, current_area.shared_page);
            area = {address, end_address, false, true, current_area.shared_page,
                    area.deferred || deferred};
            return;
        }
        if (impl->m_gpuCore->FetchDeferredReadbacks(address, size) &&
            !impl->m_host1x->MemoryManager().IsRegionReadCached(address, size)) {
            return;
        }
        // Check before WaitPendingResults clears the query-only protection bit
        const bool query_only = impl->m_gpuCore->IsReadCachedOnlyForQueryResults(address, size);
        // Fast readback publishes a query payload before the earlier results are written
        impl->m_gpuCore->WaitPendingResults(address, size);
        // Buffer flush areas are preemptive: OnCPURead below won't wait for their downloads
        if (!Settings::IsReadbackWaitSkipped() ||
            impl->m_gpuCore->HasReadCachedProtectedDownloads()) {
            impl->m_gpuCore->WaitProtectedBufferDownloads(address, size);
        }
        if (area.startAddress <= address && end_address <= area.endAddress) [[likely]] {
            return;
        }
        // Only query results kept the page read-cached: once the wait above resolves them
        // (read-cached count drops to 0) or if only query results still hold it, no buffer/texture
        // download is needed. Re-checking IsRegionReadCached closes the race where another cache
        // adds a read-cached region while waiting.
        if ((query_only && !impl->m_host1x->MemoryManager().IsRegionReadCached(address, size)) ||
            impl->m_gpuCore->IsReadCachedOnlyForQueryResults(address, size)) {
            return;
        }
        area = impl->m_gpuCore->OnCPURead(address, size, current_area.release);
    });
    return area;
}

void VideoManager::HandleRasterizerWrite(const uint8_t * pointer, uint64_t size, uint64_t * last_page, RasterizerDirtyCollect collect, void * user_data, bool wait_protected_downloads)
{
    if (impl == nullptr || impl->m_gpuCore == nullptr || impl->m_host1x == nullptr || pointer == nullptr || size == 0)
    {
        return;
    }
    constexpr uint64_t page_bits = 12;
    thread_local Common::ScratchBuffer<uint32_t> scratch;
    impl->m_host1x->MemoryManager().ApplyOpOnPointer(pointer, scratch, [&](DAddr address) {
        const uint64_t subaddress = address >> page_bits;
        // A fence may signal before a download it protects is published: a store must land
        // after the publication, which would otherwise copy the older GPU data over it.
        // Deferred NCE write flushes already keep the CPU store protected by nce_flushing
        // snapshots until GatherGPUDirtyMemory cancels overlapping downloads under cache mutexes.
        if (wait_protected_downloads)
        {
            impl->m_gpuCore->WaitProtectedBufferDownloads(address, size);
        }
        // The bytes around the store have to be in guest memory before the page opens
        impl->m_gpuCore->FetchDeferredReadbacks(address, size);
        impl->m_gpuCore->WaitInPlaceReads(address, size);
        // Even stores on the same page can overwrite different pending GPU writes.
        if (impl->m_gpuCore->PrepareCpuWrite(address, size))
        {
            return;
        }
        bool do_collection = *last_page == subaddress;
        if (!do_collection) [[unlikely]]
        {
            do_collection = impl->m_gpuCore->OnCPUWrite(address, size);
            if (!do_collection)
            {
                return;
            }
            *last_page = subaddress;
        }
        collect(address, size, user_data);
    });
}

void VideoManager::HandleRasterizerCoarseWrite(const uint8_t * pointer, uint64_t size, RasterizerDirtyCollect collect, void * user_data)
{
    thread_local Common::ScratchBuffer<uint32_t> scratch;
    impl->m_host1x->MemoryManager().ApplyOpOnPointer(pointer, scratch, [&](DAddr address) {
        collect(address, size, user_data);
    });
}

void VideoManager::DeregisterHostAction(uint32_t syncpoint_id, uint32_t handle)
{
    impl->m_host1x->GetSyncpointManager().DeregisterHostAction(syncpoint_id, handle);
}

uint32_t VideoManager::HostSyncpointValue(uint32_t id)
{
    return impl->m_host1x->GetSyncpointManager().GetHostSyncpointValue(id);
}

void VideoManager::HostSyncpointIncrement(uint32_t id)
{
    Tegra::Host1x::SyncpointManager & syncpoints = impl->m_host1x->GetSyncpointManager();
    if (VideoCapture::Recorder::IncrementBeforeSnapshot(syncpoints, id))
    {
        return;
    }
    if (const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire())
    {
        capture->Write(VideoCapture::Rec::SyncpointIncrement, id);
    }
    syncpoints.IncrementGuest(id);
    syncpoints.IncrementHost(id);
}

uint32_t VideoManager::HostSyncpointRegisterAction(uint32_t fence_id, uint32_t target_value, HostActionCallback operation, uint32_t slot, void* userData)
{
    return impl->m_host1x->GetSyncpointManager().RegisterHostAction(fence_id, target_value, [operation, userData, slot]() {
        operation(slot, userData);
    });
}

void VideoManager::SyncpointRegisterCompletionAction(uint32_t fence_id, uint32_t target_value, HostActionCallback operation, uint32_t slot, void * userData)
{
    impl->m_host1x->GetSyncpointManager().RegisterCompletionAction(fence_id, target_value, [operation, userData, slot]() {
        operation(slot, userData);
    });
}

bool VideoManager::IsSyncpointCompleted(uint32_t fence_id, uint32_t target_value)
{
    return impl->m_host1x->GetSyncpointManager().IsCompleted(fence_id, target_value);
}

void VideoManager::SyncpointRegisterGuestAction(uint32_t fence_id, uint32_t target_value, HostActionCallback operation, uint32_t slot, void * userData)
{
    impl->m_host1x->GetSyncpointManager().RegisterGuestAction(fence_id, target_value, [operation, userData, slot]() {
        operation(slot, userData);
    });
}


VideoPresentationState VideoManager::GetPresentationState() {
    return VideoCore::presentation_status.Read();
}

void VideoManager::MeasureGpuTime(bool measure)
{
    VideoCore::gpu_time_status.Measure(measure);
}

uint64_t VideoManager::GpuTimeNs()
{
    return VideoCore::gpu_time_status.BusyNs();
}

const char * VideoManager::RendererName()
{
    return VideoCore::ActiveRendererName();
}

uint32_t VideoManager::ShadersBuilding()
{
    if (impl != nullptr && impl->m_gpuCore != nullptr)
    {    
        VideoCore::ShaderNotify & shader_notify = impl->m_gpuCore->ShaderNotify();
        return shader_notify.ShadersBuilding();
    }
    return 0;
}

void VideoManager::ContinueShadersInBackground()
{
    if (impl != nullptr && impl->m_gpuCore != nullptr)
    {
        impl->m_gpuCore->ShaderNotify().RequestBackgroundWarmup();
    }
}

int32_t VideoManager::DisplayStretchPpm()
{
    // Asked for at each emulated refresh: the window may have gone to another display
    if (impl != nullptr)
    {
        VideoCore::display_pace.SetDisplayRate(impl->m_window.RefreshRate());
    }
    VideoCore::display_pace.KeepOneMore(Settings::CurrentInputLagMode() == InputLagMode::Normal);
    return VideoCore::display_pace.StretchPpm();
}

bool VideoManager::DisplayIsPaced()
{
    return VideoCore::display_pace.IsPaced();
}

void VideoManager::BackgroundShaderProgress(uint32_t & done, uint32_t & total)
{
    done = 0;
    total = 0;
    if (impl != nullptr && impl->m_gpuCore != nullptr)
    {
        const VideoCore::ShaderNotify & shader_notify = impl->m_gpuCore->ShaderNotify();
        total = shader_notify.BackgroundWarmupTotal();
        done = std::min(shader_notify.BackgroundWarmupDone(), total);
    }
}

bool VideoManager::UseNvdec()
{
    return impl->m_gpuCore->UseNvdec();
}

void VideoManager::PushCommandBufferWithResources(int32_t bindId, const uint32_t* commandList,
    uint32_t commandListSize, void* resources, void (*release)(void*))
{
    std::shared_ptr<void> lifetime(resources, release);
    Tegra::ChCommandHeaderList cmdlist(commandListSize);
    std::memcpy(cmdlist.data(), commandList, commandListSize * sizeof(uint32_t));
    impl->m_gpuCore->PushCommandBuffer(bindId, cmdlist, std::move(lifetime));
}

void VideoManager::ClearCdmaInstance(uint32_t id)
{
    impl->m_gpuCore->ClearCdmaInstance(id);
}

uint32_t VideoManager::GetAppletCaptureBuffer(uint8_t * out, uint32_t out_size)
{
    constexpr uint32_t required = (uint32_t)VideoCore::Capture::TiledSize;
    if (out == nullptr || out_size < required)
    {
        return required;
    }
    if (impl == nullptr || impl->m_gpuCore == nullptr)
    {
        std::memset(out, 0, required);
        return required;
    }
    std::vector<uint8_t> capture = impl->m_gpuCore->GetAppletCaptureBuffer();
    const uint32_t copy_size =  (uint32_t)(std::min<size_t>(capture.size(), required));
    if (copy_size < required)
    {
        std::memset(out + copy_size, 0, required - copy_size);
    }
    if (copy_size > 0)
    {
        std::memcpy(out, capture.data(), copy_size);
    }
    return required;
}

void VideoManager::InvalidateMemory(const uint8_t * pointer, uint64_t size)
{
    if (impl == nullptr || impl->m_gpuCore == nullptr || impl->m_host1x == nullptr || pointer == nullptr || size == 0)
    {
        return;
    }
    thread_local Common::ScratchBuffer<uint32_t> scratch;
    impl->m_host1x->MemoryManager().ApplyOpOnPointer(pointer, scratch, [&](DAddr address) {
        impl->m_gpuCore->InvalidateRegion(address, size);
    });
}

uint64_t VideoManager::InvalidateNceMemory(const uint8_t * pointer, uint64_t size, uint64_t max_coalesce_size)
{
    if (impl == nullptr || impl->m_gpuCore == nullptr || impl->m_host1x == nullptr || pointer == nullptr || size == 0)
    {
        return size;
    }
    if (max_coalesce_size <= size)
    {
        InvalidateMemory(pointer, size);
        return size;
    }
    constexpr uint64_t page_size = Core::DEVICE_PAGESIZE;
    constexpr DAddr device_limit = DAddr{1} << Tegra::MaxwellDeviceMemoryManager::AS_BITS;
    uint64_t min_invalidated = max_coalesce_size;
    bool any = false;
    thread_local Common::ScratchBuffer<uint32_t> scratch;
    Tegra::MaxwellDeviceMemoryManager & device_memory = impl->m_host1x->MemoryManager();
    device_memory.ApplyOpOnPointer(pointer, scratch, [&](DAddr address) {
        any = true;
        // The faulting page takes the full path, as every CPU write does
        impl->m_gpuCore->InvalidateRegion(address, size);

        // Pages after it are only guessed to be written next: drop only the buffer cache
        // copy, never GPU-written data or another cache's pages. Stop before any page with
        // a second device mapping (alias), because dropping only this mapping's count would
        // make the guest page writable and skip the fault for the aliased mapping.
        uint64_t ahead = 0;
        while (size + ahead + page_size <= max_coalesce_size)
        {
            const DAddr next_addr = address + size + ahead;
            const uint8_t * const next_ptr = pointer + size + ahead;
            if (next_addr >= device_limit || device_memory.GetPointer<uint8_t>(next_addr) != next_ptr ||
                !device_memory.HasSingleDeviceMapping(next_ptr, next_addr))
            {
                break;
            }
            ahead += page_size;
        }
        if (ahead != 0)
        {
            ahead = impl->m_gpuCore->InvalidateRegionAhead(address + size, ahead);
        }
        min_invalidated = std::min(min_invalidated, size + ahead);
    });
    return any ? min_invalidated : size;
}

bool VideoManager::WaitGpuIdle(uint32_t timeoutMs)
{
    return !impl->m_gpuCore || impl->m_gpuCore->WaitIdle(std::chrono::milliseconds{timeoutMs});
}

bool VideoManager::SaveGpuState(void (*write)(const uint8_t * data, uint64_t size, void * userData), void * userData, char * error, uint32_t errorSize)
{
    return Common::SaveStateBlock(write, userData, error, errorSize, [&](Common::StateArchive & ar) { Tegra::SerializeGpuState(*impl->m_gpuCore, impl->m_memoryManagerRegistry, ar); });
}

bool VideoManager::LoadGpuState(const uint8_t * data, uint64_t size, char * error, uint32_t errorSize)
{
    return Common::LoadStateBlock(data, size, error, errorSize, [&](Common::StateArchive & ar) { Tegra::SerializeGpuState(*impl->m_gpuCore, impl->m_memoryManagerRegistry, ar); });
}

void VideoManager::ResetGpuState()
{
    impl->m_gpuCore->RunOnGpuThread([&] { impl->m_memoryManagerRegistry.UnmapAll(); });
}

IChannelState * VideoManager::OpenChannel(int32_t bindId)
{
    for (std::shared_ptr<Tegra::Control::ChannelState> & channel : impl->m_gpuCore->ChannelStates())
    {
        if (channel->bind_id == bindId)
        {
            return new IChannelStatePtr(*impl->m_gpuCore, impl->m_memoryManagerRegistry, std::move(channel));
        }
    }
    return nullptr;
}
