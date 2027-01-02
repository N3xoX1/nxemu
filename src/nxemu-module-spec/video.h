#pragma once
#include "base.h"
#include <stdint.h>

enum class AnisotropyMode : uint32_t
{
    Automatic = 0,
    Default,
    X2,
    X4,
    X8,
    X16,
};

enum class AstcDecodeMode : uint32_t
{
    Cpu = 0,
    Gpu,
    CpuAsynchronous,
};

enum class AstcRecompression : uint32_t
{
    Uncompressed = 0,
    Bc1,
    Bc3,
    Bc7,
};

enum class VSyncMode : uint32_t
{
    Immediate = 0,
    Mailbox,
    Fifo,
    FifoRelaxed,
};

// How long the pictures wait before they are shown
enum class InputLagMode : uint32_t
{
    Normal = 0, // at the refresh of the console, with one more picture ready behind it
    Balanced,   // one picture is kept ready for the moments when the game or the host is late
    Minimal,    // as soon as the pictures are ready
};

enum class VramUsageMode : uint32_t
{
    Conservative = 0,
    Aggressive,
};

enum class RendererBackend : uint32_t
{
    Vulkan = 0,
    Null,
    Metal,
};

enum class FullscreenMode : uint32_t
{
    Borderless = 0,
    Exclusive,
};

enum class NvdecEmulation : uint32_t
{
    Off = 0,
    Cpu,
    Gpu,
};

enum class ResolutionSetup : uint32_t
{
    Res1_2X = 0,
    Res3_4X,
    Res1X,
    Res3_2X,
    Res2X,
    Res3X,
    Res4X,
    Res5X,
    Res6X,
    Res7X,
    Res8X,
};

enum class ScalingFilter : uint32_t
{
    NearestNeighbor = 0,
    Bilinear,
    Bicubic,
    Gaussian,
    ScaleForce,
    Fsr,
    FsrEasu,
    CatmullRom,
    CatmullRomFast,
    ScaleForceFast,
    AutoPerformance,
    AutoQuality,
    MaxEnum,
    // Presentation pipelines only, not persisted as filter choices.
    CasNearest = 16,
    CasBilinear,
    CasCatmullRom,
    CasCatmullRomFast,
    Area, // Downscaling pipeline; selected by the separate downscale setting.
};

enum class AntiAliasing : uint32_t
{
    None = 0,
    Fxaa,
    Smaa,
    Cmaa2Intel,
    SmaaHigh, // Smaa is the Ultra preset; its saved value cannot change.
    MaxEnum,
};

enum class AspectRatio : uint32_t
{
    R16_9 = 0,
    R4_3,
    R21_9,
    R16_10,
    Stretch,
};

nxinterface IMemory;

enum class VideoPixelFormat : uint32_t
{
    NoFormat = 0,
    Rgba8888 = 1,
    Rgbx8888 = 2,
    Rgb888 = 3,
    Rgb565 = 4,
    Bgra8888 = 5,
    Rgba5551 = 6,
    Rgba4444 = 7,
};

enum class VideoTransformFlags : uint32_t
{
    Unset = 0x00,
    FlipH = 0x01,
    FlipV = 0x02,
    Rotate90 = 0x04,
    Rotate180 = 0x03,
    Rotate270 = 0x07,
};

enum class VideoBlendMode : uint32_t
{
    Opaque = 0,
    Premultiplied,
    Coverage,
};

enum : uint32_t
{
    VIDEO_MAX_SYNC_POINTS = 192,
};

struct VideoFramebufferConfig 
{
    uint64_t address;
    uint32_t offset;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    VideoPixelFormat pixelFormat;
    VideoTransformFlags transformFlags;
    int32_t cropLeft;
    int32_t cropTop;
    int32_t cropRight;
    int32_t cropBottom;
    VideoBlendMode blending;
    // Requested guest cadence in host time; zero means unlocked or unknown.
    uint32_t frameIntervalNs = 0;
};

struct VideoNvFence
{
    int32_t id;
    uint32_t value;
};

struct RasterizerDownloadArea 
{
    uint64_t startAddress;
    uint64_t endAddress;
    bool preemtive;
    bool native_read = false;
    // The CPU accessed another guest page of the same host page.
    bool shared_page = false;
    // Result: the shared page awaits an asynchronous copy and stays inaccessible.
    bool deferred = false;
    // Request: report whether a query result the read covers is not written yet.
    bool pending_result = false;
    // Request: also make the GPU write it now.
    bool kick = false;
    // Request: guest memory must hold what the GPU wrote, so that its pages can be read natively.
    bool release = false;
};

nxinterface IChannelState
{
    virtual bool Initialized() const = 0;
    virtual int32_t BindId() const = 0;
    virtual void Init(uint64_t programId) = 0;
    virtual void SetMemoryManager(uint32_t id) = 0;
    virtual void Release() = 0;
};

struct VideoInterfaceDevice
{
    void * getInstanceProcAddr; // PFN_vkGetInstanceProcAddr
    void * instance;            // VkInstance
    void * physicalDevice;      // VkPhysicalDevice
    void * device;              // VkDevice
};

enum class VideoPresentationMode : uint32_t { Unknown, Native, Upscaling, Downscaling };
struct VideoPresentationState {
    VideoPresentationMode mode{VideoPresentationMode::Unknown};
    uint32_t input_width{}, input_height{}, output_width{}, output_height{}, layers{};
    ScalingFilter filter{ScalingFilter::MaxEnum};
};

struct VideoInterfaceFrame
{
    void * commandBuffer; // VkCommandBuffer to record the frame into
    uint64_t image;       // VkImage: R8G8B8A8_UNORM, in TRANSFER_DST_OPTIMAL.
                          // Write premultiplied alpha, leave in SHADER_READ_ONLY_OPTIMAL.
};

struct VideoInterfaceArea
{
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
};

typedef void (*HostActionCallback)(uint32_t slot, void * userData);
typedef void (*RasterizerDirtyCollect)(uint64_t device_address, uint64_t size, void * user_data);

struct ShaderProfileTask
{
    bool importing{}, compact{true};
    uint64_t title_id{};
    const char *cache{}, *recording{}, *game_root{}, *base{}, *update{}, *profile{}, *index{}, *label{};
    // Export only: the installed profile kept first (optional), and the author's
    // revision and note.
    const char *previous{}, *revision{}, *note{};
    // Export only: the author recorded the whole game.
    bool full_game{};
    // Import inspection only (optional): a recorded game version to compare with the profile.
    const char *context{};
    // Export only: keep the predicted recipes no draw confirmed (a base pack's guesses).
    bool keep_unconfirmed{};
};
enum class ShaderProfilePrevious : uint32_t
{
    None,
    Merged,
    Unreadable,
};
struct ShaderProfileResult
{
    uint64_t programs{}, environments{}, graphics{}, compute{}, unresolved{}, missing{}, reused{}, bytes{};
    double seconds{};
    // Recipes kept from the installed profile, and game versions the profile covers.
    uint64_t inherited{}, versions{};
    // Recipes and game versions dropped, oldest first, to stay within the limits.
    uint64_t dropped_recipes{}, dropped_versions{};
    ShaderProfilePrevious previous{};
    // The profile's own description, NUL-terminated UTF-8.
    char label[4097]{}, revision[33]{}, note[1025]{};
    // Import inspection: the author recorded the whole game, and the game
    // versions the recipes were recorded with, one per line ("1.0.0 + update 4.0.1").
    bool full_game{};
    char targets[1025]{};
    // Import inspection with a context: 2 when the profile was exported from that
    // version, 1 when it also covers it, 0 otherwise. Startup prefers them in this order.
    uint32_t context_match{};
    // Import inspection: predicted recipes, and those of them seen drawn. A file holds only recipes
    // drawn in play when every predicted one was seen drawn.
    uint64_t synthetic{}, played{};
    // Export: predicted recipes no draw confirmed, left out.
    uint64_t dropped_unconfirmed{};
};
nxinterface IShaderProfileProgress
{
    virtual bool ProfileProgress(const char * phase, uint64_t completed, uint64_t total) = 0;
};

nxinterface IVideo
{
    virtual bool Initialize() = 0;
    virtual void Shutdown() = 0;
    virtual uint32_t AllocAsEx(uint64_t addressSpaceBits, uint64_t splitAddress, uint64_t bigPageBits, uint64_t pageBits) = 0;
    virtual uint64_t MapBufferEx(uint32_t gmmu, uint64_t gpuAddr, uint64_t deviceAddr, uint64_t size, uint16_t kind, bool isBigPages) = 0;
    virtual uint64_t MapSparse(uint32_t gmmu, uint64_t gpuAddr, uint64_t size, bool isBigPages) = 0;
    virtual void Unmap(uint32_t gmmu, uint64_t gpuAddr, uint64_t size) = 0;
    virtual uint64_t Host1xMemoryAllocate(uint64_t size) = 0;
    virtual uint32_t Host1xAllocatorAllocate(uint32_t size) = 0;
    virtual void Host1xAllocatorFree(uint32_t address, uint32_t size) = 0;
    virtual void Host1xGMMUMap(uint64_t address, uint64_t virtual_address, uint64_t size) = 0;
    virtual void Host1xGMMUUnmap(uint64_t address, uint64_t size) = 0;
    virtual void Host1xMemoryMap(uint64_t address, uint64_t virtualAddress, uint64_t size, uint64_t asid, bool track) = 0;
    virtual void Host1xMemoryUnmap(uint64_t address, uint64_t size) = 0;
    virtual void Host1xFree(uint64_t regionStart, uint64_t regionSize) = 0;
    virtual void Host1xMemoryTrackContinuity(uint64_t address, uint64_t virtualAddress, uint64_t size, uint64_t asid) = 0;
    virtual void RequestComposite(VideoFramebufferConfig * layers, uint32_t layerCount, VideoNvFence * fences, uint32_t fenceCount) = 0;
    virtual uint64_t Host1xRegisterProcess(IMemory * memory) = 0;
    virtual void UpdateFramebufferLayout(uint32_t width, uint32_t height) = 0;
    // A window pixel as a position on the emulated touch screen, from 0 to 1; outside the screen clips to its edge
    virtual bool MapToTouchScreen(float windowX, float windowY, float & touchX, float & touchY) const = 0;
    virtual IChannelState * AllocateChannel() = 0;
    virtual void PushGPUEntries(int32_t bindId, const uint64_t * commandList, uint32_t commandListSize, const uint32_t * prefetchCommandlist, uint32_t prefetchCommandlistSize) = 0;
    virtual void PushCommandBuffer(int32_t bindId, const uint32_t * commandList, uint32_t commandListSize) = 0;
    virtual RasterizerDownloadArea HandleRasterizerDownload(const uint8_t * pointer, uint64_t size, RasterizerDownloadArea current_area) = 0;
    virtual void HandleRasterizerWrite(const uint8_t * pointer, uint64_t size, uint64_t * last_page, RasterizerDirtyCollect collect, void * user_data, bool wait_protected_downloads = true) = 0;
    // A write somewhere in the range, which the GPU caches must not take as covering all of it
    virtual void HandleRasterizerCoarseWrite(const uint8_t * pointer, uint64_t size, RasterizerDirtyCollect collect, void * user_data) = 0;
    virtual void Host1xUnregisterProcess(uint64_t asid) = 0;
    virtual void DeregisterHostAction(uint32_t syncpoint_id, uint32_t handle) = 0;
    virtual uint32_t HostSyncpointValue(uint32_t id) = 0;
    virtual void HostSyncpointIncrement(uint32_t id) = 0;
    virtual uint32_t HostSyncpointRegisterAction(uint32_t fence_id, uint32_t target_value, HostActionCallback operation, uint32_t slot, void * userData) = 0;
    virtual uint32_t ShadersBuilding() = 0;
    // Loading screen: start the game now and build the remaining shaders in the background.
    virtual void ContinueShadersInBackground() = 0;
    // Pipelines the background build has finished, of its total; the total is 0 when none runs.
    virtual void BackgroundShaderProgress(uint32_t & done, uint32_t & total) = 0;
    virtual bool UseNvdec() = 0;
    virtual void ClearCdmaInstance(uint32_t id) = 0;
    virtual uint32_t GetAppletCaptureBuffer(uint8_t * out, uint32_t out_size) = 0;
    virtual void InvalidateMemory(const uint8_t * pointer, uint64_t size) = 0;
    // A native write faulted on [pointer, pointer + size); pages up to max_coalesce_size after it may also
    // be dropped from the buffer cache. Returns the bytes invalidated from pointer.
    virtual uint64_t InvalidateNceMemory(const uint8_t * pointer, uint64_t size, uint64_t max_coalesce_size) = 0;
    virtual void NotifyWindowChanged() = 0;
    virtual uint32_t GetLinearAppletCaptureBuffer(uint8_t * out, uint32_t out_size, uint32_t * out_width, uint32_t * out_height) = 0;
    virtual void WaitForComposite() = 0;
    virtual void CancelPendingComposite() = 0;
    virtual bool AttachInterface(VideoInterfaceDevice * device) = 0;
    virtual bool BeginInterfaceFrame(uint32_t width, uint32_t height, VideoInterfaceFrame * frame) = 0;
    virtual void EndInterfaceFrame(const VideoInterfaceArea * gameArea) = 0;
    virtual void WaitInterfaceIdle() = 0;
    // Owns resources on every path; release exactly once after completion or cancellation,
    // before ClearCdmaInstance returns. The callback must not throw.
    virtual void PushCommandBufferWithResources(int32_t bindId, const uint32_t * commandList, uint32_t commandListSize, void * resources, void (*release)(void *)) = 0;
    // Synchronous offline task. The caller keeps this module alive until return.
    virtual bool ProcessShaderProfile(const ShaderProfileTask & task, IShaderProfileProgress & progress, ShaderProfileResult & result, char * error, uint32_t error_size) = 0;
    // Latest display composition geometry; no GPU wait and no applet-capture state.
    virtual VideoPresentationState GetPresentationState() = 0;
    virtual void MeasureGpuTime(bool measure) = 0;
    virtual uint64_t GpuTimeNs() = 0;
    // The running renderer, not the setting; a setting change waits for the next launch.
    virtual const char * RendererName() = 0;
    // Runs where a host action would without fences passed at decode, which raise the host value earlier
    virtual void SyncpointRegisterCompletionAction(uint32_t fence_id, uint32_t target_value, HostActionCallback operation, uint32_t slot, void * userData) = 0;
    virtual bool IsSyncpointCompleted(uint32_t fence_id, uint32_t target_value) = 0;
    // Runs once the GPU thread has recorded the work up to target_value, which the host GPU may still be running
    virtual void SyncpointRegisterGuestAction(uint32_t fence_id, uint32_t target_value, HostActionCallback operation, uint32_t slot, void * userData) = 0;
    // How much longer (or shorter, when negative) than 1/60 s the emulated display refresh must
    // last to stay with the host display, in parts per million; 0 when it need not
    virtual int32_t DisplayStretchPpm() = 0;
    // True while the host display is actively pacing frames to a regular ~60 Hz FIFO refresh
    virtual bool DisplayIsPaced() = 0;
    // Runs what was submitted and signals its fences, while the game submits nothing. False when some of it still
    // waits for the game at the end of the timeout.
    virtual bool WaitGpuIdle(uint32_t timeoutMs) = 0;
    // The state of the GPU as one block of bytes, for a save state. The GPU has to be idle. Saving also writes what the
    // GPU caches hold to the memory of the game. On failure they return false, with the reason in error.
    virtual bool SaveGpuState(void (*write)(const uint8_t * data, uint64_t size, void * userData), void * userData, char * error, uint32_t errorSize) = 0;
    virtual bool LoadGpuState(const uint8_t * data, uint64_t size, char * error, uint32_t errorSize) = 0;
    // Removes everything that the GPU maps, before the memory of the game is replaced and LoadGpuState is called
    virtual void ResetGpuState() = 0;
    // A channel that LoadGpuState made; null when there is none
    virtual IChannelState * OpenChannel(int32_t bindId) = 0;
    // The system asks for memory: frees what the GPU did not use lately, a little at each frame, or all
    // at once when the emulation is paused and no frame is to come. Does not wait.
    virtual void TrimMemory(bool paused) = 0;
};

EXPORT IVideo * CALL CreateVideo(IRenderWindow & renderWindow, ISystemModules & modules);
EXPORT void CALL DestroyVideo(IVideo * video);
