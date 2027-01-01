// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "nxemu-module-spec/base.h"

#include <string>
#include <string_view>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/polyfill_thread.h"
#include "yuzu_video_core/buffer_cache/uniform_stream_reuse.h"
#include "yuzu_video_core/cache_types.h"
#include "yuzu_video_core/load_progress.h"
#include "yuzu_video_core/ir/transfer_command.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/ir/compute_command.h"
#include "yuzu_video_core/ir/control_command.h"
#include "yuzu_video_core/ir/ir_types.h"

namespace Tegra {
class MemoryManager;
namespace Control {
struct ChannelState;
}
} // namespace Tegra

nxinterface ISystemloader;

namespace VideoCore {

/// Draw records the host GPU work. Decode runs DmaPusher ahead of it when the GPU work is split.
enum class GpuThreadRole : uint8_t { None, Draw, Decode };
inline thread_local GpuThreadRole gpu_thread_role{};

// What a renderer needs of the loading game besides its shader cache, and the shader file to import
// into the local cache, if any. The renderer sets imported, or explains in error why nothing was
// imported.
struct ShaderImportRequest {
    std::string file; // empty: nothing to import
    bool imported{};
    std::string error;
    ISystemloader* loader{};
    bool import_only{true};
    std::string build; // version of NXEmu
    std::string base_version, update_version; // of the game; the second is empty without an update
};

/// How guest memory sharing a host page with a CPU access can be exposed.
enum class SharedPageAccess {
    Current,  ///< Guest memory is current.
    Flush,    ///< Guest memory must be downloaded first.
    Deferred, ///< An asynchronous copy will publish it, and keeps it inaccessible until then.
};

class AccelerateDMAInterface {
public:
    virtual ~AccelerateDMAInterface() = default;

    /// Return false to keep the tracked CPU fallback.
    virtual bool BufferCopy(const VideoCommon::IR::BufferCopyCommand&) = 0;

    virtual bool BufferClear(const VideoCommon::IR::BufferClearCommand&) = 0;

    virtual bool ImageToBuffer(const VideoCommon::IR::ImageCopy& copy_info,
                               const VideoCommon::IR::ImageOperand& src,
                               const VideoCommon::IR::BufferOperand& dst) = 0;

    virtual bool BufferToImage(const VideoCommon::IR::ImageCopy& copy_info,
                               const VideoCommon::IR::BufferOperand& src,
                               const VideoCommon::IR::ImageOperand& dst) = 0;

    // Only consumes the transfer when both images can be copied on the host GPU.
    virtual bool ImageToImage(Tegra::MemoryManager&, const VideoCommon::IR::ImageCopy&,
                              const VideoCommon::IR::ImageOperand&,
                              const VideoCommon::IR::ImageOperand&) {
        return false;
    }
};

class RasterizerInterface {
public:
    virtual ~RasterizerInterface() = default;

    /// Dispatches a draw invocation
    virtual void Draw(bool is_indexed, uint32_t instance_count) = 0;

    /// Dispatches an indirect draw invocation
    /// Returns false when the host needs the parameters of the draw on the CPU, nothing is drawn
    virtual bool DrawIndirect() {
        return true;
    }

    /// Dispatches an draw texture invocation
    virtual void DrawTexture(const VideoCommon::IR::DrawTextureCommand&) = 0;

    /// Clear the current framebuffer
    virtual void Clear(const VideoCommon::IR::ClearCommand&) = 0;

    /// Dispatches a compute shader invocation
    virtual void DispatchCompute(const VideoCommon::IR::ComputeCommand& command) = 0;

    /// Resets the counter of a query
    virtual void ResetCounter(VideoCommon::QueryType type) = 0;

    /// Records a GPU query and caches it
    virtual void Query(const VideoCommon::IR::QueryCommand&) = 0;

    /// Signal an uniform buffer binding
    virtual void BindGraphicsUniformBuffer(size_t stage, uint32_t index, GPUVAddr gpu_addr,
                                           uint32_t size) = 0;

    /// Signal disabling of a uniform buffer
    virtual void DisableGraphicsUniformBuffer(size_t stage, uint32_t index) = 0;

    virtual bool PrefetchUniform(size_t stage, uint32_t index, DAddr device_addr, uint32_t max_size,
                                 VideoCommon::UniformPrefetch& prefetch) {
        return false;
    }
    virtual uint64_t UniformPrefetchPosition() {
        return 0;
    }
    virtual void ApplyUniformPrefetch(size_t stage, uint32_t index,
                                      const VideoCommon::UniformPrefetch& prefetch) {}
    virtual void ResetUniformPrefetch(uint64_t position) {}

    /// Run func once the GPU has completed the work before it, without blocking the caller
    virtual void SignalFence(std::function<void()>&& func) = 0;

    /// Returns the last value a semaphore was released with, when the work before the release is
    /// recorded but guest memory does not hold the value yet
    [[nodiscard]] virtual std::optional<uint32_t> PendingSemaphoreValue(GPUVAddr addr) {
        return std::nullopt;
    }

    /// Signal a fence and wait for its deferred synchronization operations to complete.
    virtual void WaitForFence() = 0;

    /// Send an operation to be done after a certain amount of flushes.
    virtual void SyncOperation(std::function<void()>&& func) = 0;

    /// Signal a GPU based syncpoint as a fence
    virtual void SignalSyncPoint(uint32_t value) = 0;

    /// SignalSyncPoint for a syncpoint whose host value the decode thread raised already
    virtual void SignalSyncPointPassedAtDecode(uint32_t value) = 0;

    /// Signal a GPU based reference as point
    virtual void SignalReference() = 0;

    /// Release all pending fences.
    virtual void ReleaseFences(bool force = true) = 0;

    /// Notify rasterizer that any caches of the specified region should be flushed to Switch memory
    virtual void FlushRegion(DAddr addr, uint64_t size,
                             VideoCommon::CacheType which = VideoCommon::CacheType::All) = 0;

    /// Synchronize native reads while retaining GPU cache ownership.
    virtual void FlushNativeRegion(DAddr addr, uint64_t size) { FlushRegion(addr, size); }

    /// Lock-free: false proves that guest memory sharing a host page with a CPU access is not
    /// behind data the guest reads.
    virtual bool MayFlushSharedPage(DAddr addr, uint64_t size) { return true; }

    /// Lock-free: false proves that no compute dispatch ever wrote this memory
    virtual bool MayHaveComputeWrites(DAddr addr, uint64_t size) { return true; }

    /// Lock-free: changes when MayHaveComputeWrites may answer true for more memory
    virtual uint64_t ComputeWriteEpoch() { return 0; }

    /// Check if guest memory sharing a host page with a CPU access is behind data the guest
    /// reads, and let later asynchronous publications keep it current.
    virtual SharedPageAccess ObserveSharedPage(DAddr addr, uint64_t size) {
        return SharedPageAccess::Flush;
    }
    /// Lock-free: true when guest memory sharing a host page with a CPU access may wait for an
    /// asynchronous copy that keeps it inaccessible until it is published.
    virtual bool AwaitsProtectedDownload(DAddr addr, uint64_t size) { return false; }
    virtual bool HasReadCachedProtectedDownloads() const { return false; }
    virtual void WaitProtectedBufferDownloads(DAddr addr, uint64_t size) {}

    /// Lock-free: true when the GPU may have written the range without a copy to guest memory. Its
    /// pages are protected, and FetchDeferredReadbacks copies them on the GPU thread.
    virtual bool MayDeferReadback(DAddr addr, uint64_t size) const { return false; }
    virtual void FetchDeferredReadbacks(DAddr addr, uint64_t size) {}
    /// Opens the pages around a range that are protected to see whether the guest accesses them
    virtual void OpenWatchedReadbacks(DAddr addr, uint64_t size) {}

    /// Commit the pending readbacks. Return true when the CPU cannot see any readback in
    /// flight before its publication, so a GPU signal may be published ahead of the GPU.
    virtual bool CommitReadbacksForEarlySignal() { return true; }

    /// A GPU signal is about to be published at addr ahead of the GPU: a pending readback of
    /// the region holds an older value and must not write it back over the signal.
    virtual void DiscardReadbacksForEarlySignal(DAddr addr, uint64_t size) {}

    /// True when a query result in the region is not written to guest memory yet.
    /// Backends (such as Metal) may perform a bounded wait on already-submitted GPU work
    /// and resolve ready results inline before returning.
    virtual bool HasPendingResult(DAddr addr, uint64_t size) { return false; }

    /// Append the ranges of a region holding pending query results that the GPU already
    /// copied into its buffers: guest memory there still holds an older value.
    virtual void GpuWrittenResults(DAddr addr, uint64_t size,
                                   std::vector<std::pair<DAddr, uint64_t>>& ranges) {}

    /// Check if the the specified memory area requires flushing to CPU Memory.
    virtual bool MustFlushRegion(DAddr addr, uint64_t size,
                                 VideoCommon::CacheType which = VideoCommon::CacheType::All) = 0;

    virtual RasterizerDownloadArea GetFlushArea(DAddr addr, uint64_t size) = 0;

    /// Stop protecting the images of a region that guest memory already has a copy of. Returns
    /// false when it still misses what the GPU wrote to one of them.
    virtual bool ReleasePublishedImages(DAddr addr, uint64_t size) { return true; }

    /// Notify rasterizer that any caches of the specified region should be invalidated
    virtual void InvalidateRegion(DAddr addr, uint64_t size,
                                  VideoCommon::CacheType which = VideoCommon::CacheType::All) = 0;

    virtual void InnerInvalidation(std::span<const std::pair<DAddr, std::size_t>> sequences) {
        for (const auto& [cpu_addr, size] : sequences) {
            InvalidateRegion(cpu_addr, size);
        }
    }

    virtual void InnerConstBufferInvalidation(
        std::span<const std::pair<DAddr, std::size_t>> sequences) {
        InnerInvalidation(sequences);
    }

    /// Notify rasterizer that any caches of the specified region are desync with guest
    virtual void OnCacheInvalidation(DAddr addr, uint64_t size) = 0;

    /// The CPU wrote somewhere in the range, not necessarily all of it
    virtual void OnCoarseCacheInvalidation(DAddr addr, uint64_t size) {
        OnCacheInvalidation(addr, size);
    }

    /// The CPU will likely write the range next, but has not yet. Only the buffer cache drops
    /// its copy, from the start of the range up to the first page the GPU wrote: other caches
    /// keep their pages protected and see the real write. Returns the bytes invalidated.
    virtual uint64_t OnCacheInvalidationAhead(DAddr addr, uint64_t size) {
        return 0;
    }

    virtual bool OnCPUWrite(DAddr addr, uint64_t size) = 0;

    /// Lock-free: true when the region is cached only to keep pending query results
    /// unreadable. No other cache tracks CPU accesses there.
    virtual bool IsCachedOnlyForQueryResults(DAddr addr, uint64_t size) const {
        return false;
    }
    virtual bool IsReadCachedOnlyForQueryResults(DAddr addr, uint64_t size) const {
        return false;
    }

    /// The guest may have written memory it ordered before this point, without reporting it
    virtual void OnGuestSynchronization() {}

    virtual void WaitInPlaceReads(DAddr addr, uint64_t size) {}
    /// GPU thread only
    virtual void ServiceInPlaceWaits() {}
    virtual void StopInPlaceWaits() {}

    /// GPU thread only: before work that may wait for another thread, and when it runs out of work
    virtual void ReleaseDrawLocks() {}

    /// Sync memory between guest and host.
    virtual void InvalidateGPUCache() = 0;

    /// Unmap memory range
    virtual void UnmapMemory(DAddr addr, uint64_t size) = 0;

    /// Invalidate textures before changing GPU backing memory or its layout.
    /// Preserve their contents when the physical backing keeps its data.
    virtual void ModifyGPUMemory(size_t as_id, GPUVAddr addr, uint64_t size,
                                 bool preserve_contents = false) = 0;

    /// Called once the changes announced by ModifyGPUMemory are made. One call can end several.
    virtual void FinishGPUMemoryChanges() {}

    /// Notify the host renderer to wait for previous primitive and compute operations.
    virtual void WaitForIdle() = 0;

    void Synchronize(VideoCommon::IR::SyncCommand command) {
        using Operation = VideoCommon::IR::SyncOperation;
        switch (command.operation) {
        case Operation::WaitForIdle:
            return WaitForIdle();
        case Operation::FragmentBarrier:
            return FragmentBarrier();
        case Operation::TiledCacheBarrier:
            return TiledCacheBarrier();
        case Operation::Signal:
            return SignalSyncPoint(command.value);
        case Operation::SignalAtDecode:
            return SignalSyncPointPassedAtDecode(command.value);
        }
    }

    /// Notify the host renderer to wait for reads and writes to render targets and flush caches.
    virtual void FragmentBarrier() = 0;

    /// Notify the host renderer to make available previous render target writes.
    virtual void TiledCacheBarrier() = 0;

    /// Notify the rasterizer to send all written commands to the host GPU.
    virtual void FlushCommands() = 0;

    /// Notify rasterizer that a frame is about to finish
    virtual void TickFrame() = 0;

    virtual bool AccelerateConditionalRendering() {
        return false;
    }

    virtual bool TryFlushQueryResults(DAddr addr, uint64_t size) {
        return true;
    }

    /// Attempt to use a faster method to perform a surface copy
    [[nodiscard]] virtual bool AccelerateSurfaceCopy(
        const VideoCommon::IR::BlitSurface& src, const VideoCommon::IR::BlitSurface& dst,
        const VideoCommon::IR::BlitConfig& copy_config) {
        return false;
    }

    [[nodiscard]] virtual AccelerateDMAInterface& AccessAccelerateDMA() = 0;

    virtual void AccelerateInlineToMemory(GPUVAddr address, size_t copy_size, std::span<const uint8_t> memory) = 0;

    /// Initialize disk cached resources for the game being emulated
    virtual void LoadDiskResources(uint64_t title_id, std::stop_token stop_loading,  const DiskResourceLoadCallback& callback, std::string_view content_identity = {}, std::string_view game_path = {}, std::string_view game_context = {}, ShaderImportRequest* import = nullptr) {}

    virtual void InitializeChannel(Tegra::Control::ChannelState& channel) {}

    virtual void BindChannel(Tegra::Control::ChannelState& channel) {}

    virtual void ReleaseChannel(int32_t channel_id) {}

    /// Returns true when the rasterizer has Draw Transform Feedback capabilities
    virtual bool HasDrawTransformFeedback() {
        return false;
    }
};
} // namespace VideoCore
