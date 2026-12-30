#pragma once

#include <stdint.h>

#ifndef NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION
#define NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION 0
#endif

struct PerformanceCaptureConfig
{
    int32_t renderer_backend{};
    int32_t gpu_accuracy{};
    int32_t dma_accuracy{};
    int32_t vsync_mode{};
    int32_t vulkan_device{};
    int32_t cpu_backend{};
    int32_t cpu_accuracy{};
    int32_t docked_mode{};
    int32_t memory_layout{};
    int32_t speed_limit{};
    int32_t astc_decode_mode{};
    int32_t nvdec_emulation{};
    int32_t resolution_setup{};
    int32_t scaling_filter{};
    int32_t anti_aliasing{};
    int32_t anisotropic_filtering{};
    int32_t astc_recompression{};
    int32_t vram_usage_mode{};
    int32_t fsr_sharpness{};
    float resolution_factor{1.0f};
    uint64_t cpu_options_mask{};
    bool nce_enabled{};
    bool gpu_command_synchronization{};
    bool use_speed_limit{};
    bool use_multi_core{};
    bool cpu_hle_synchronization_requested{};
    bool cpu_hle_synchronization_active{};
    bool async_gpu{};
    bool async_presentation{};
    bool async_shader_building{};
    bool disk_pipeline_cache{};
    bool vulkan_pipeline_cache{};
    bool force_maximum_clocks{};
    bool reactive_flushing{};
    bool fast_gpu_time{};
    bool sync_to_video_framerate{};
    bool barrier_feedback_loops{};
};

enum class PerformanceInvalidation : uint32_t {
    Paused = 1, ConfigurationChanged = 2, Hidden = 4, Shutdown = 8
};

// Shared by the OS and video modules; its members are in common/performance_capture.h
struct PerformanceCaptureSharedState;
