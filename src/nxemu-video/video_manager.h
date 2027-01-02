#pragma once
#include <nxemu-module-spec/cpu.h>
#include <nxemu-module-spec/video.h>
#include <memory>

namespace Tegra {
class MemoryManager;
}

class VideoManager :
    public IVideo
{
public:
    VideoManager(IRenderWindow & window, ISystemModules & modules);
    ~VideoManager();

    void SystemReady(IFunctionHooks & functionHooks);
    void EmulationStarting();
    void EmulationStopping(bool wait);

    // IVideo
    bool Initialize() override;
    void Shutdown() override;
    uint32_t AllocAsEx(uint64_t addressSpaceBits, uint64_t splitAddress, uint64_t bigPageBits, uint64_t pageBits) override;
    uint64_t MapBufferEx(uint32_t gmmu, uint64_t gpuAddr, uint64_t deviceAddr, uint64_t size, uint16_t kind, bool isBigPages) override;
    uint64_t MapSparse(uint32_t gmmu, uint64_t gpuAddr, uint64_t size, bool isBigPages) override;
    void Unmap(uint32_t gmmu, uint64_t gpuAddr, uint64_t size) override;
    uint64_t Host1xMemoryAllocate(uint64_t size) override;
    uint32_t Host1xAllocatorAllocate(uint32_t size) override;
    void Host1xAllocatorFree(uint32_t address, uint32_t size) override;
    void Host1xGMMUMap(uint64_t address, uint64_t virtual_address, uint64_t size) override;
    void Host1xGMMUUnmap(uint64_t address, uint64_t size) override;
    void Host1xMemoryMap(uint64_t address, uint64_t virtualAddress, uint64_t size, uint64_t asid, bool track) override;
    void Host1xMemoryUnmap(uint64_t address, uint64_t size) override;
    void Host1xFree(uint64_t regionStart, uint64_t regionSize) override;
    void Host1xMemoryTrackContinuity(uint64_t address, uint64_t virtualAddress, uint64_t size, uint64_t asid) override;
    uint64_t Host1xRegisterProcess(IMemory* memory) override;
    void Host1xUnregisterProcess(uint64_t asid) override;
    void RequestComposite(VideoFramebufferConfig * layers, uint32_t layerCount, VideoNvFence * fences, uint32_t fenceCount) override;
    void WaitForComposite() override;
    void CancelPendingComposite() override;
    bool AttachInterface(VideoInterfaceDevice * device) override;
    bool BeginInterfaceFrame(uint32_t width, uint32_t height, VideoInterfaceFrame * frame) override;
    void EndInterfaceFrame(const VideoInterfaceArea * gameArea) override;
    void WaitInterfaceIdle() override;
    void UpdateFramebufferLayout(uint32_t width, uint32_t height) override;
    bool MapToTouchScreen(float windowX, float windowY, float & touchX, float & touchY) const override;
    IChannelState * AllocateChannel() override;
    void PushGPUEntries(int32_t bindId, const uint64_t * commandList, uint32_t commandListSize, const uint32_t * prefetchCommandlist, uint32_t prefetchCommandlistSize) override;
    void PushCommandBuffer(int32_t bindId, const uint32_t * commandList, uint32_t commandListSize) override;
    RasterizerDownloadArea HandleRasterizerDownload(const uint8_t * pointer, uint64_t size, RasterizerDownloadArea current_area) override;
    void HandleRasterizerWrite(const uint8_t * pointer, uint64_t size, uint64_t * last_page, RasterizerDirtyCollect collect, void * user_data, bool wait_protected_downloads = true) override;
    void HandleRasterizerCoarseWrite(const uint8_t * pointer, uint64_t size, RasterizerDirtyCollect collect, void * user_data) override;
    void DeregisterHostAction(uint32_t syncpoint_id, uint32_t handle) override;
    uint32_t HostSyncpointValue(uint32_t id) override;
    void HostSyncpointIncrement(uint32_t id) override;
    uint32_t HostSyncpointRegisterAction(uint32_t fence_id, uint32_t target_value, HostActionCallback operation, uint32_t slot, void * userData) override;
    void SyncpointRegisterCompletionAction(uint32_t fence_id, uint32_t target_value, HostActionCallback operation, uint32_t slot, void * userData) override;
    bool IsSyncpointCompleted(uint32_t fence_id, uint32_t target_value) override;
    void SyncpointRegisterGuestAction(uint32_t fence_id, uint32_t target_value, HostActionCallback operation, uint32_t slot, void * userData) override;
    bool WaitGpuIdle(uint32_t timeoutMs) override;
    bool SaveGpuState(void (*write)(const uint8_t * data, uint64_t size, void * userData), void * userData, char * error, uint32_t errorSize) override;
    bool LoadGpuState(const uint8_t * data, uint64_t size, char * error, uint32_t errorSize) override;
    void ResetGpuState() override;
    IChannelState * OpenChannel(int32_t bindId) override;
    uint32_t ShadersBuilding() override;
    void ContinueShadersInBackground() override;
    void BackgroundShaderProgress(uint32_t & done, uint32_t & total) override;
    int32_t DisplayStretchPpm() override;
    bool DisplayIsPaced() override;
    void TrimMemory(bool paused) override;
    const char * RendererName() override;
    VideoPresentationState GetPresentationState() override;
    void MeasureGpuTime(bool measure) override;
    uint64_t GpuTimeNs() override;
    bool UseNvdec() override;
    void ClearCdmaInstance(uint32_t id) override;
    void PushCommandBufferWithResources(int32_t bindId, const uint32_t* commandList,
        uint32_t commandListSize, void* resources, void (*release)(void*)) override;
    uint32_t GetAppletCaptureBuffer(uint8_t * out, uint32_t out_size) override;
    void InvalidateMemory(const uint8_t * pointer, uint64_t size) override;
    uint64_t InvalidateNceMemory(const uint8_t * pointer, uint64_t size, uint64_t max_coalesce_size) override;
    void NotifyWindowChanged() override;
    uint32_t GetLinearAppletCaptureBuffer(uint8_t * out, uint32_t out_size, uint32_t * out_width, uint32_t * out_height) override;
    /// GPU capture replay: loads a SyncpointState or ChannelState record payload
    void CaptureWaitForSubmissions();
    [[nodiscard]] bool CaptureCompositeAwaitsFences();
    bool CaptureLoadState(uint16_t type, const uint8_t * data, uint32_t size);
    bool ProcessShaderProfile(const ShaderProfileTask& task,IShaderProfileProgress& progress,
        ShaderProfileResult& result,char* error,uint32_t error_size) override;

private:
    VideoManager() = delete;
    VideoManager(const VideoManager&) = delete;
    VideoManager& operator=(const VideoManager&) = delete;

    struct Impl;
    std::unique_ptr<Impl> impl;
};
