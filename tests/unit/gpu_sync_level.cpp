#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <nxemu-core/settings/gpu_accuracy.h>
#include <nxemu-video/gpu_sync_level.h>

namespace
{
int failures = 0;

void Check(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

const GpuSyncSetting * Find(const char * active)
{
    for (const GpuSyncSetting & setting : GpuSyncSettings)
    {
        if (strcmp(setting.active, active) == 0)
        {
            return &setting;
        }
    }
    return nullptr;
}

const char * ActiveSetting(GpuAccuracyFeature feature)
{
    using F = GpuAccuracyFeature;
    switch (feature)
    {
    case F::WaitForAsyncFlush: return NXCoreSetting::GpuWaitForAsyncFlush;
    case F::PreciseOcclusionQueries: return NXCoreSetting::GpuPreciseOcclusionQueries;
    case F::AccurateConditionalRendering: return NXCoreSetting::GpuAccurateConditionalRendering;
    case F::ResumeQueryCounters: return NXCoreSetting::GpuResumeQueryCounters;
    case F::SafeDmaReads: return NXCoreSetting::GpuSafeDmaReads;
    case F::ExactReadback: return NXCoreSetting::GpuExactReadback;
    case F::FencesWaitForGpuThread: return NXCoreSetting::GpuFencesWaitForGpuThread;
    case F::PatchesWaitForGpuFences: return NXCoreSetting::GpuPatchesWaitForGpuFences;
    default: return nullptr;
    }
}

// Not a trade between synchronization and speed
constexpr uint32_t OutsideLevels = FeatureBit(GpuAccuracyFeature::CheckModifiedTextures) | FeatureBit(GpuAccuracyFeature::UseCalculatedIndexBounds);

struct Choices
{
    GpuAccuracy preset;
    bool backgroundReadbacks;
    bool skipReadbackWait;
};

GpuSyncLevel Level(const Choices & choices)
{
    const uint32_t features = PresetGpuFeatures(choices.preset);
    return ResolveGpuSyncLevel([&](const GpuSyncSetting & setting) {
        for (uint32_t bit = 0; bit < 32; bit++)
        {
            const char * active = ActiveSetting(static_cast<GpuAccuracyFeature>(1u << bit));
            if (active != nullptr && strcmp(active, setting.active) == 0)
            {
                return (features & (1u << bit)) != 0;
            }
        }
        return strcmp(setting.active, NXVideoSetting::GameBackgroundGpuReadbacks) == 0 ? choices.backgroundReadbacks
             : strcmp(setting.active, NXVideoSetting::GameSkipReadbackWait) == 0       ? choices.skipReadbackWait
                                                                                      : false;
    });
}
} // namespace

int main()
{
    // Every feature of the strictest preset has a place
    const uint32_t features = PresetGpuFeatures(GpuAccuracy::Extreme) & ~OutsideLevels;
    for (uint32_t bit = 0; bit < 32; bit++)
    {
        if ((features & (1u << bit)) != 0)
        {
            const char * active = ActiveSetting(static_cast<GpuAccuracyFeature>(1u << bit));
            Check(active != nullptr && Find(active) != nullptr, "a GPU accuracy feature has no level");
        }
    }

    // The values of a level resolve to that level, and one looser value leaves it
    for (const GpuSyncLevel level : {GpuSyncLevel::Exact, GpuSyncLevel::Fast, GpuSyncLevel::Relaxed})
    {
        Check(ResolveGpuSyncLevel([level](const GpuSyncSetting & setting) { return GpuSyncValue(setting, level); }) == level,
              "the values of a level do not give that level");
    }
    for (const GpuSyncSetting & loosened : GpuSyncSettings)
    {
        const GpuSyncLevel level = ResolveGpuSyncLevel([&loosened](const GpuSyncSetting & setting) {
            return &setting == &loosened ? !setting.strict : setting.strict;
        });
        Check(level == (loosened.loosest == GpuSyncLevel::Exact ? GpuSyncLevel::Fast : GpuSyncLevel::Relaxed), loosened.name);
        Check((loosened.system != nullptr) == (strncmp(loosened.active, "nxvideo:", 8) == 0), "wrong scope of a setting");
    }

    Check(Level({GpuAccuracy::Extreme, false, false}) == GpuSyncLevel::Exact, "Extreme without background readbacks is Exact");
    Check(Level({GpuAccuracy::High, true, false}) == GpuSyncLevel::Fast, "High with background readbacks is Fast");
    Check(Level({GpuAccuracy::High, true, true}) == GpuSyncLevel::Relaxed, "a skipped readback wait is Relaxed");
    Check(Level({GpuAccuracy::Normal, false, false}) == GpuSyncLevel::Relaxed, "Normal is Relaxed");
    return failures == 0 ? 0 : 1;
}
