#pragma once
#include "base.h"
#include <stdint.h>
#include <stop_token>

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
};

enum class VSyncMode : uint32_t
{
    Immediate = 0,
    Mailbox,
    Fifo,
    FifoRelaxed,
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

struct VideoFramebufferConfig 
{
    uint64_t address;
    uint32_t offset;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t pixelFormat;
    uint32_t transformFlags;
    int32_t cropLeft;
    int32_t cropTop;
    int32_t cropRight;
    int32_t cropBottom;
    uint32_t blending;
    // Requested guest cadence in host time; zero means unlocked or unknown.
    uint32_t frameIntervalNs = 0;
    uint32_t blockHeightLog2 = 4;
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

enum class VideoStreamFormat : uint32_t
{
    Rgba8 = 0,
    Bgra8,
    Nv12,
};

struct VideoStreamImage
{
    VideoStreamFormat format;
    uint32_t width;
    uint32_t height;
    uint64_t pitch;
    uint64_t chromaOffset;
};

struct VideoStreamPicture
{
    uint32_t width;
    uint32_t height;
    uint64_t timestamp;
};

// Decodes a movie in software or with the host's decoder, into a queue of pictures.
nxinterface IVideoStreamDecoder
{
    virtual void Decode(const uint8_t * data, uint32_t size, uint64_t timestamp) = 0;
    // The stream ended: gives the pictures the decoder still holds
    virtual void Drain() = 0;
    virtual void Reset() = 0;
    // The index counts from the front of the queue. False when it is past its end
    virtual bool GetPicture(uint32_t index, VideoStreamPicture & picture) = 0;
    virtual void DropPicture() = 0;
    // Writes the front picture, scaled to the image
    virtual bool Render(const VideoStreamImage & image, uint8_t * out, uint64_t size) = 0;
    virtual void Release() = 0;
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
    virtual bool WaitHost(uint32_t syncpoint_id, uint32_t expected_value, std::stop_token stop) = 0;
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
    virtual uint32_t SyncpointRegisterGuestAction(uint32_t fence_id, uint32_t target_value, HostActionCallback operation, uint32_t slot, void * userData) = 0;
    virtual void DeregisterGuestAction(uint32_t syncpoint_id, uint32_t handle) = 0;
    virtual uint32_t GuestSyncpointValue(uint32_t id) = 0;
    // Switch 2: the page at gpu_address reads as the value of each syncpoint. Returns their count
    virtual uint32_t SetSyncpointPage(uint64_t gpu_address) = 0;
    // Null when there is no decoder for the stream, named like "video/vp9"
    virtual IVideoStreamDecoder * CreateStreamDecoder(const char * mimeType) = 0;
};

EXPORT IVideo * CALL CreateVideo(IRenderWindow & renderWindow, ISystemModules & modules);
EXPORT void CALL DestroyVideo(IVideo * video);
