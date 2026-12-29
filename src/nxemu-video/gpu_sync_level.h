#pragma once
#include "video_settings_identifiers.h"
#include <cstdint>
#include <nxemu-core/settings/identifiers.h>

// What a game can see of the work the host GPU has not finished yet.
enum class GpuSyncLevel : int32_t
{
    Exact,   // Every result is in guest memory when the guest sees the fence: the reference for tests
    Fast,    // The fence may be early, but touching a result that is not there yet waits for it
    Relaxed, // Some results may be old, approximate or skipped
};

struct GpuSyncSetting
{
    const char * name;
    const char * system; // The user's setting for all games, nullptr when the core resolves it
    const char * active;
    bool strict;             // The value that keeps the guarantee
    GpuSyncLevel loosest;    // The loosest level that still needs the strict value
};

// Every setting that trades synchronization for speed. The other GPU accuracy features are not part
// of a level: check_modified_textures and use_calculated_index_bounds may hide bugs to fix.
constexpr GpuSyncSetting GpuSyncSettings[] = {
    {"exact_readback", nullptr, NXCoreSetting::GpuExactReadback, true, GpuSyncLevel::Exact},
    {"wait_for_async_flush", nullptr, NXCoreSetting::GpuWaitForAsyncFlush, true, GpuSyncLevel::Exact},
    {"background_gpu_readbacks", NXVideoSetting::SystemBackgroundGpuReadbacks, NXVideoSetting::GameBackgroundGpuReadbacks, false, GpuSyncLevel::Exact},
    {"fences_wait_for_gpu_thread", nullptr, NXCoreSetting::GpuFencesWaitForGpuThread, true, GpuSyncLevel::Fast},
    {"patches_wait_for_gpu_fences", nullptr, NXCoreSetting::GpuPatchesWaitForGpuFences, true, GpuSyncLevel::Fast},
    {"safe_dma_reads", nullptr, NXCoreSetting::GpuSafeDmaReads, true, GpuSyncLevel::Fast},
    {"precise_occlusion_queries", nullptr, NXCoreSetting::GpuPreciseOcclusionQueries, true, GpuSyncLevel::Fast},
    {"accurate_conditional_rendering", nullptr, NXCoreSetting::GpuAccurateConditionalRendering, true, GpuSyncLevel::Fast},
    {"resume_query_counters", nullptr, NXCoreSetting::GpuResumeQueryCounters, true, GpuSyncLevel::Fast},
    // The pages of a skipped wait are not read protected: the guest may read what was there before
    {"skip_readback_wait", NXVideoSetting::SystemSkipReadbackWait, NXVideoSetting::GameSkipReadbackWait, false, GpuSyncLevel::Fast},
    {"skip_untracked_store_readback", NXVideoSetting::SystemSkipUntrackedStoreReadback, NXVideoSetting::GameSkipUntrackedStoreReadback, false, GpuSyncLevel::Fast},
    {"skip_conditional_render_wait", NXVideoSetting::SystemSkipConditionalRenderWait, NXVideoSetting::GameSkipConditionalRenderWait, false, GpuSyncLevel::Fast},
};

constexpr bool GpuSyncValue(const GpuSyncSetting & setting, GpuSyncLevel level)
{
    return level <= setting.loosest ? setting.strict : !setting.strict;
}

// The strictest level whose guarantees all hold. isActive(setting) returns its current value.
template <typename IsActive>
constexpr GpuSyncLevel ResolveGpuSyncLevel(IsActive && isActive)
{
    GpuSyncLevel level = GpuSyncLevel::Exact;
    for (const GpuSyncSetting & setting : GpuSyncSettings)
    {
        if (isActive(setting) != setting.strict)
        {
            const GpuSyncLevel allowed = setting.loosest == GpuSyncLevel::Exact ? GpuSyncLevel::Fast : GpuSyncLevel::Relaxed;
            level = allowed > level ? allowed : level;
        }
    }
    return level;
}

constexpr const char * GpuSyncLevelName(GpuSyncLevel level)
{
    return level == GpuSyncLevel::Exact ? "Exact" : level == GpuSyncLevel::Fast ? "Fast" : "Relaxed";
}
