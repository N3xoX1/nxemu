#include <nxemu-core/settings/gpu_accuracy.h>

int main()
{
    using F = GpuAccuracyFeature;
    using P = GpuAccuracy;
    const auto normal = PresetGpuFeatures(P::Normal);
    const auto high = PresetGpuFeatures(P::High);
    const auto extreme = PresetGpuFeatures(P::Extreme);
#ifdef ANDROID
    constexpr uint32_t normalCounters = 0;
#else
    constexpr uint32_t normalCounters = FeatureBit(F::ResumeQueryCounters);
#endif
    constexpr uint32_t waits = FeatureBit(F::FencesWaitForGpuThread) | FeatureBit(F::PatchesWaitForGpuFences) |
                               FeatureBit(F::PayloadsWaitForOcclusionReports);
    if ((normal & waits) != waits || (high & waits) != waits || (extreme & waits) != waits)
    {
        return 7;
    }
    if (normal != (normalCounters | waits) || !(high & FeatureBit(F::PreciseOcclusionQueries)) ||
        (high & FeatureBit(F::WaitForAsyncFlush)) || (high & FeatureBit(F::ExactReadback)) ||
        !(extreme & FeatureBit(F::ExactReadback)) || !(extreme & FeatureBit(F::WaitForAsyncFlush)))
    {
            return 1;
    }

    GpuAccuracyOverrides title;
    title.Set(F::WaitForAsyncFlush, true);
    title.Set(F::PreciseOcclusionQueries, false);
    GpuAccuracyOverrides custom;
    custom.Set(F::ExactReadback, true);
    custom.Set(F::WaitForAsyncFlush, false);
    const auto Resolve = [&](P level, DmaAccuracy memoryReads) { return ResolveGpuFeatures(level, title, custom, memoryReads); };
    const auto platform = PresetGpuFeatures(PlatformGpuPreset);
    const auto titled = [&](uint32_t preset) { return title.Apply(preset); };
    if (Resolve(P::Automatic, DmaAccuracy::Default) != titled(platform))
    {
        return 2;
    }
    if (Resolve(P::Normal, DmaAccuracy::Default) != titled(normal) || Resolve(P::High, DmaAccuracy::Default) != titled(high) ||
        Resolve(P::Extreme, DmaAccuracy::Default) != titled(extreme))
    {
            return 3;
    }
    if (Resolve(P::Custom, DmaAccuracy::Default) != custom.Apply(titled(platform)))
    {
        return 4;
    }
    auto flags = Resolve(P::Normal, DmaAccuracy::Safe);
    if (!(flags & FeatureBit(F::SafeDmaReads)) || !(flags & FeatureBit(F::ForcedDmaSafe)))
    {
        return 5;
    }
    flags = Resolve(P::Custom, DmaAccuracy::Unsafe);
    if ((flags & FeatureBit(F::SafeDmaReads)) || !(flags & FeatureBit(F::ForcedDmaUnsafe)) || (flags & FeatureBit(F::ForcedDmaSafe)) ||
        !(flags & FeatureBit(F::ExactReadback)) || (flags & FeatureBit(F::WaitForAsyncFlush)) || (flags & FeatureBit(F::PreciseOcclusionQueries)))
    {
            return 6;
    }
    return 0;
}
