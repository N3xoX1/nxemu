#pragma once
#include "identifiers.h"
#include <stdint.h>

enum class GpuAccuracy : int32_t
{
    Normal = 0,
    High,
    Extreme,
    Automatic,
    Custom,
};

enum class GpuAccuracyFeature : uint32_t
{
    CheckModifiedTextures = 1u << 0,
    WaitForAsyncFlush = 1u << 1,
    PreciseOcclusionQueries = 1u << 2,
    AccurateConditionalRendering = 1u << 3,
    ResumeQueryCounters = 1u << 4,
    UseCalculatedIndexBounds = 1u << 5,
    SafeDmaReads = 1u << 6,
    ExactReadback = 1u << 7,
    ForcedDmaSafe = 1u << 8,
    ForcedDmaUnsafe = 1u << 9,
    FencesWaitForGpuThread = 1u << 10,
    PatchesWaitForGpuFences = 1u << 11,
    PayloadsWaitForOcclusionReports = 1u << 12,
};

constexpr uint32_t FeatureBit(GpuAccuracyFeature feature)
{
    return static_cast<uint32_t>(feature);
}

constexpr bool HasGpuFeature(uint32_t features, GpuAccuracyFeature feature)
{
    return (features & FeatureBit(feature)) != 0;
}

constexpr uint32_t PresetGpuFeatures(GpuAccuracy preset)
{
    using F = GpuAccuracyFeature;
    uint32_t flags = FeatureBit(F::FencesWaitForGpuThread) | FeatureBit(F::PatchesWaitForGpuFences) |
                     FeatureBit(F::PayloadsWaitForOcclusionReports);
    if (preset == GpuAccuracy::Normal)
    {
#ifdef ANDROID
        // Resuming query counters in each new command buffer is problematic on Android drivers.
        return flags;
#else
        return flags | FeatureBit(F::ResumeQueryCounters);
#endif
    }
    flags |= FeatureBit(F::CheckModifiedTextures) |
             FeatureBit(F::PreciseOcclusionQueries) |
             FeatureBit(F::AccurateConditionalRendering) |
             FeatureBit(F::ResumeQueryCounters) |
             FeatureBit(F::UseCalculatedIndexBounds) |
             FeatureBit(F::SafeDmaReads);
    if (preset == GpuAccuracy::Extreme)
    {
        flags |= FeatureBit(F::WaitForAsyncFlush) | FeatureBit(F::ExactReadback);
    }
    return flags;
}

#ifdef ANDROID
constexpr GpuAccuracy PlatformGpuPreset = GpuAccuracy::Normal;
#else
constexpr GpuAccuracy PlatformGpuPreset = GpuAccuracy::High;
#endif

struct GpuAccuracyOverrides
{
    uint32_t mask{};
    uint32_t values{};

    void Set(GpuAccuracyFeature feature, bool enabled)
    {
        const uint32_t bit = FeatureBit(feature);
        mask |= bit;
        values = (values & ~bit) | (enabled ? bit : 0);
    }

    void SetDmaMode(DmaAccuracy mode)
    {
        if (mode == DmaAccuracy::Default)
        {
            const uint32_t dma = FeatureBit(GpuAccuracyFeature::SafeDmaReads) |
                                 FeatureBit(GpuAccuracyFeature::ForcedDmaSafe) | FeatureBit(GpuAccuracyFeature::ForcedDmaUnsafe);
            mask &= ~dma;
            values &= ~dma;
        }
        else
        {
            Set(GpuAccuracyFeature::SafeDmaReads, mode == DmaAccuracy::Safe);
            Set(GpuAccuracyFeature::ForcedDmaSafe, mode == DmaAccuracy::Safe);
            Set(GpuAccuracyFeature::ForcedDmaUnsafe, mode == DmaAccuracy::Unsafe);
        }
    }

    uint32_t Apply(uint32_t base) const
    {
        return (base & ~mask) | values;
    }
};

inline uint32_t ResolveGpuFeatures(GpuAccuracy level, const GpuAccuracyOverrides & title, const GpuAccuracyOverrides & custom,
                                   DmaAccuracy memoryReads)
{
    const GpuAccuracy preset = level == GpuAccuracy::Automatic || level == GpuAccuracy::Custom ? PlatformGpuPreset : level;
    const uint32_t titled = title.Apply(PresetGpuFeatures(preset));
    const uint32_t flags = level == GpuAccuracy::Custom ? custom.Apply(titled) : titled;
    GpuAccuracyOverrides forcedMemoryReads;
    forcedMemoryReads.SetDmaMode(memoryReads);
    return forcedMemoryReads.Apply(flags);
}
