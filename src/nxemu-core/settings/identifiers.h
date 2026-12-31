#pragma once
#include <stdint.h>

enum class EmulationState : int32_t
{
    Stopped,
    Starting,
    LoadingRom,
    RomLoaded,
    Running,
    Paused,
    Stopping,
};

enum class GpuInitializationState : int32_t
{
    Preparing,
    Ready,
    Failed,
    // A shader import session: shaders are imported and built, the game never runs.
    Finished,
    // The graphics device stopped responding while running; stop emulation cleanly.
    DeviceLost,
};

enum class DmaAccuracy : int32_t
{
    Default,
    Unsafe,
    Safe,
};

namespace NXCoreSetting
{
constexpr const char * AppBaseDirectory = "nxcore:AppBaseDirectory";
constexpr const char * AppDirectory = "nxcore:AppDirectory";
constexpr const char * ConfigFile = "nxcore:ConfigFile";
constexpr const char * GameFile = "nxcore:GameFile";
constexpr const char * GameName = "nxcore:GameName";
constexpr const char * GameTitleId = "nxcore:GameTitleId";
constexpr const char * ModuleDirectory = "nxcore:ModuleDirectory";
constexpr const char * GameDefaultsFile = "nxcore:GameDefaultsFile";
constexpr const char * ModuleLoader = "nxcore:ModuleLoader";
constexpr const char * ModuleCpu = "nxcore:ModuleCpu";
constexpr const char * ModuleVideo = "nxcore:ModuleVideo";
constexpr const char * ModuleOs = "nxcore:ModuleOs";
constexpr const char * ModuleInput = "nxcore:ModuleInput";
constexpr const char * ModuleAudio = "nxcore:ModuleAudio";
constexpr const char * ShowLogConsole = "nxcore:ShowLogConsole";
constexpr const char * LogFilter = "nxcore:LogFilter";
constexpr const char * UseDebugAsserts = "nxcore:UseDebugAsserts";
constexpr const char * DebugSettingsEnabled = "nxcore:DebugSettingsEnabled";
constexpr const char * EmulationRunning = "nxcore:EmulationRunning";
constexpr const char * EmulationState = "nxcore:EmulationState";
constexpr const char * GameLoadResult = "nxcore:GameLoadResult";
constexpr const char * Has39BitAddressSpace = "nxcore:Has39BitAddressSpace";
constexpr const char * Has36BitAddressSpace = "nxcore:Has36BitAddressSpace";
constexpr const char * Is64BitProgram = "nxcore:Is64BitProgram";
constexpr const char * DisplayedFrames = "nxcore:DisplayedFrames";
// Runtime-only readiness state; never a configurable user preference.
constexpr const char * GpuInitializationState = "nxcore:GpuInitializationState";
constexpr const char * ShuttingDown = "nxcore:ShuttingDown";
constexpr const char * DiskCacheLoadStage = "nxcore:DiskCacheLoadStage";
constexpr const char * DiskCacheLoadCurrent = "nxcore:DiskCacheLoadCurrent";
constexpr const char * DiskCacheLoadTotal = "nxcore:DiskCacheLoadTotal";
constexpr const char * DiskCacheLoadTick = "nxcore:DiskCacheLoadTick";
// Runtime-only: a .nxshader file to import while the game loads, then stop before it runs,
// and the reason the import failed (empty when it succeeded).
constexpr const char * ShaderImportFile = "nxcore:ShaderImportFile";
constexpr const char * ShaderImportError = "nxcore:ShaderImportError";
// Runtime-only: true while ExeFS patches or cheats keep this run from recording shaders.
constexpr const char * ShaderRecordingOff = "nxcore:ShaderRecordingOff";
constexpr const char * GpuHookLibDir = "nxcore:GpuHookLibDir";
constexpr const char * GpuCustomDriverDir = "nxcore:GpuCustomDriverDir";
constexpr const char * GpuCustomDriverName = "nxcore:GpuCustomDriverName";
constexpr const char * GpuFileRedirectDir = "nxcore:GpuFileRedirectDir";
constexpr const char * SystemLanguageIndex = "nxcore:SystemLanguageIndex";
constexpr const char * SystemGpuAccuracy = "nxcore:SystemGpuAccuracy";
constexpr const char * GameGpuAccuracy = "nxcore:GameGpuAccuracy";
constexpr const char * SystemDmaAccuracy = "nxcore:SystemDmaAccuracy";
constexpr const char * GameDmaAccuracy = "nxcore:GameDmaAccuracy";
constexpr const char * SystemGpuCustomCheckModifiedTextures = "nxcore:SystemGpuCustomCheckModifiedTextures";
constexpr const char * SystemGpuCustomWaitForAsyncFlush = "nxcore:SystemGpuCustomWaitForAsyncFlush";
constexpr const char * SystemGpuCustomPreciseOcclusionQueries = "nxcore:SystemGpuCustomPreciseOcclusionQueries";
constexpr const char * SystemGpuCustomAccurateConditionalRendering = "nxcore:SystemGpuCustomAccurateConditionalRendering";
constexpr const char * SystemGpuCustomResumeQueryCounters = "nxcore:SystemGpuCustomResumeQueryCounters";
constexpr const char * SystemGpuCustomUseCalculatedIndexBounds = "nxcore:SystemGpuCustomUseCalculatedIndexBounds";
constexpr const char * SystemGpuCustomSafeDmaReads = "nxcore:SystemGpuCustomSafeDmaReads";
constexpr const char * SystemGpuCustomExactReadback = "nxcore:SystemGpuCustomExactReadback";
constexpr const char * SystemGpuCustomFencesWaitForGpuThread = "nxcore:SystemGpuCustomFencesWaitForGpuThread";
constexpr const char * SystemGpuCustomPatchesWaitForGpuFences = "nxcore:SystemGpuCustomPatchesWaitForGpuFences";
constexpr const char * SystemGpuCustomPayloadsWaitForOcclusionReports = "nxcore:SystemGpuCustomPayloadsWaitForOcclusionReports";
constexpr const char * GameGpuCustomCheckModifiedTextures = "nxcore:GameGpuCustomCheckModifiedTextures";
constexpr const char * GameGpuCustomWaitForAsyncFlush = "nxcore:GameGpuCustomWaitForAsyncFlush";
constexpr const char * GameGpuCustomPreciseOcclusionQueries = "nxcore:GameGpuCustomPreciseOcclusionQueries";
constexpr const char * GameGpuCustomAccurateConditionalRendering = "nxcore:GameGpuCustomAccurateConditionalRendering";
constexpr const char * GameGpuCustomResumeQueryCounters = "nxcore:GameGpuCustomResumeQueryCounters";
constexpr const char * GameGpuCustomUseCalculatedIndexBounds = "nxcore:GameGpuCustomUseCalculatedIndexBounds";
constexpr const char * GameGpuCustomSafeDmaReads = "nxcore:GameGpuCustomSafeDmaReads";
constexpr const char * GameGpuCustomExactReadback = "nxcore:GameGpuCustomExactReadback";
constexpr const char * GameGpuCustomFencesWaitForGpuThread = "nxcore:GameGpuCustomFencesWaitForGpuThread";
constexpr const char * GameGpuCustomPatchesWaitForGpuFences = "nxcore:GameGpuCustomPatchesWaitForGpuFences";
constexpr const char * GameGpuCustomPayloadsWaitForOcclusionReports = "nxcore:GameGpuCustomPayloadsWaitForOcclusionReports";
// Runtime-only: the GPU behaviors the accuracy settings resolve to for the current game.
constexpr const char * GpuCheckModifiedTextures = "nxcore:GpuCheckModifiedTextures";
constexpr const char * GpuWaitForAsyncFlush = "nxcore:GpuWaitForAsyncFlush";
constexpr const char * GpuPreciseOcclusionQueries = "nxcore:GpuPreciseOcclusionQueries";
constexpr const char * GpuAccurateConditionalRendering = "nxcore:GpuAccurateConditionalRendering";
constexpr const char * GpuResumeQueryCounters = "nxcore:GpuResumeQueryCounters";
constexpr const char * GpuUseCalculatedIndexBounds = "nxcore:GpuUseCalculatedIndexBounds";
constexpr const char * GpuSafeDmaReads = "nxcore:GpuSafeDmaReads";
constexpr const char * GpuDmaAccuracy = "nxcore:GpuDmaAccuracy";
constexpr const char * GpuExactReadback = "nxcore:GpuExactReadback";
constexpr const char * GpuFencesWaitForGpuThread = "nxcore:GpuFencesWaitForGpuThread";
constexpr const char * GpuPatchesWaitForGpuFences = "nxcore:GpuPatchesWaitForGpuFences";
constexpr const char * GpuPayloadsWaitForOcclusionReports = "nxcore:GpuPayloadsWaitForOcclusionReports";

} // namespace NXCoreSetting