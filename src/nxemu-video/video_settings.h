#pragma once

#include <algorithm>
#include <string>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-module-spec/video.h>
#include <cstdint>

namespace Settings
{

struct ResolutionScalingInfo
{
    uint32_t up_scale{1};
    uint32_t down_shift{0};
    float up_factor{1.0f};
    float down_factor{1.0f};
    bool active{};
    bool downscale{};

    int32_t ScaleUp(int32_t value) const
    {
        if (value == 0)
        {
            return 0;
        }
        return std::max((value * static_cast<int32_t>(up_scale)) >> static_cast<int32_t>(down_shift), 1);
    }

    uint32_t ScaleUp(uint32_t value) const
    {
        if (value == 0U)
        {
            return 0U;
        }
        return std::max((value * up_scale) >> down_shift, 1U);
    }
};

std::string DescribeGpuAccuracy();
std::string DescribeGpuSyncLevel();
bool IsGpuCommandSynchronizationEnabled();
bool IsGpuThreadSplit();
bool IsStrictComputeOrderingEnabled();
bool IsUntrackedStoreReadbackSkipped();
bool AreCpuReadTexturesCopiedBack();
bool IsGpuReadbackExact();
bool IsReadbackWaitSkipped();
bool IsLegacyFsrEnabled();
InputLagMode CurrentInputLagMode();
void TranslateResolutionInfo(ResolutionSetup setup, ResolutionScalingInfo & info);
void UpdateRescalingInfo();

} // namespace Settings

#ifdef __APPLE__
inline constexpr RendererBackend DefaultRendererBackend = RendererBackend::Metal;
#else
inline constexpr RendererBackend DefaultRendererBackend = RendererBackend::Vulkan;
#endif

struct VideoSettings
{
    RendererBackend renderer_backend;
    int32_t vulkan_device;

    bool use_disk_shader_cache;
    bool global_use_disk_shader_cache;
    // Records which pipelines a game uses, so they can be exported as a .nxshader profile.
    bool record_shader_recipes;
    bool dump_shaders;
    bool use_asynchronous_gpu_emulation;
    bool global_use_asynchronous_gpu_emulation;
    VSyncMode vsync_mode;
    VSyncMode global_vsync_mode;
    NvdecEmulation nvdec_emulation;
    NvdecEmulation global_nvdec_emulation;
    FullscreenMode fullscreen_mode;
    AspectRatio aspect_ratio;
    AspectRatio global_aspect_ratio;

    Settings::ResolutionScalingInfo resolution_info;
    ResolutionSetup resolution_setup;
    ResolutionSetup global_resolution_setup;
    ScalingFilter scaling_filter;
    ScalingFilter global_scaling_filter;
    int32_t custom_scaling_filter; // Last manual upscaler, retained while a preset is active.
    int32_t downscaling_filter; // 0: Bilinear, 1: Area; independent of the upscaler.
    AntiAliasing anti_aliasing;
    AntiAliasing global_anti_aliasing;
    int32_t fsr_sharpening_slider;
    int32_t global_fsr_sharpening_slider;
    int32_t cas_sharpening_slider;
    bool fsr_legacy_benchmark;

    uint8_t bg_red;
    uint8_t bg_green;
    uint8_t bg_blue;

    AstcRecompression astc_recompression; // since the start of the renderer: the textures it holds depend on it
    AstcRecompression game_astc_recompression; // for the next start
    AstcRecompression global_astc_recompression;
    VramUsageMode vram_usage_mode;
    VramUsageMode global_vram_usage_mode;
    bool renderer_force_max_clock;
    bool global_renderer_force_max_clock;
    AstcDecodeMode accelerate_astc;
    AstcDecodeMode global_accelerate_astc;
    AnisotropyMode max_anisotropy;
    AnisotropyMode global_max_anisotropy;
    bool async_presentation;
    bool global_async_presentation;
    bool use_reactive_flushing;
    bool global_use_reactive_flushing;
    bool background_gpu_readbacks;
    bool global_background_gpu_readbacks;
    bool skip_readback_wait;
    bool global_skip_readback_wait;
    bool gpu_command_synchronization;
    bool global_gpu_command_synchronization;
    bool split_gpu_thread;
    bool global_split_gpu_thread;
    bool strict_compute_ordering;
    bool global_strict_compute_ordering;
    bool skip_untracked_store_readback;
    bool global_skip_untracked_store_readback;
    bool ignore_d24_depth_bias; // Only where 24-bit depth is kept in a float buffer
    bool global_ignore_d24_depth_bias;
    bool copy_back_cpu_read_textures;
    bool global_copy_back_cpu_read_textures;

    bool check_modified_textures;
    bool wait_for_async_flush;
    bool precise_occlusion_queries;
    bool accurate_conditional_rendering;
    bool resume_query_counters;
    bool use_calculated_index_bounds;
    bool safe_dma_reads;
    DmaAccuracy dma_accuracy;
    bool exact_gpu_readback;
    bool fences_wait_for_gpu_thread;

    bool use_asynchronous_shaders;
    bool global_use_asynchronous_shaders;
    bool use_fast_gpu_time;
    bool global_use_fast_gpu_time;
    bool use_vulkan_driver_pipeline_cache;
    bool global_use_vulkan_driver_pipeline_cache;
    bool enable_compute_pipelines;
    bool use_video_framerate;
    bool global_use_video_framerate;
    int32_t input_lag_mode;
    int32_t global_input_lag_mode;
    bool barrier_feedback_loops;
    bool global_barrier_feedback_loops;
    bool fast_shader_math;
    bool global_fast_shader_math;
    bool skip_conditional_render_wait;
    bool global_skip_conditional_render_wait;

    bool renderer_debug;
    bool renderer_shader_feedback;
    bool enable_nsight_aftermath;
    bool disable_shader_loop_safety_checks;
    bool enable_renderdoc_hotkey;
    bool disable_buffer_reorder;
};

extern VideoSettings videoSettings;

void SetupVideoSetting(void);
void CleanupVideoSetting(void);
void SaveVideoSettings(void);
