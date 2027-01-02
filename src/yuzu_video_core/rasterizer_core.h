// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <mutex>
#include <optional>
#include <span>
#include <utility>

#include "common/alignment.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/frame_log.h"
#include <cstdint>
#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/program_table.h"
#include "yuzu_video_core/ir/state_changes.h"
#include "yuzu_video_core/ir/transfer_command.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/memory_budget.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/recursive_mutex.h"
#include "yuzu_video_core/texture_cache/types.h"
#include "nxemu-video/video_settings.h"

namespace VideoCommon {

/// The two regions of a texture draw, in the texels the host gave the images
struct DrawTextureRegions {
    DrawTextureRegions(const IR::DrawTextureCommand& command, bool dst_rescaled, bool src_rescaled)
        : dst{{Scale(command.dst_x0, dst_rescaled), Scale(command.dst_y0, dst_rescaled)},
              {Scale(command.dst_x1, dst_rescaled), Scale(command.dst_y1, dst_rescaled)}},
          src{{Scale(command.src_x0, src_rescaled), Scale(command.src_y0, src_rescaled)},
              {Scale(command.src_x1, src_rescaled), Scale(command.src_y1, src_rescaled)}} {}

    [[nodiscard]] static int32_t Scale(float value, bool rescaled) {
        const int32_t size = static_cast<int32_t>(value);
        return rescaled ? videoSettings.resolution_info.ScaleUp(size) : size;
    }

    Region2D dst;
    Region2D src;
};

/// What the Vulkan and Metal rasterizers do the same way: guest memory against the caches, the
/// guest's signals, uniform bindings, channels and frames.
///
/// Derived gives its objects: Gpu, DeviceMemory, CoherenceManager, Lifetime, GpuScheduler, Staging,
/// Buffers, Textures, Pipelines, Fences, DmaEngine and CoherenceMode. It also says how the host counts queries:
/// - FlushQueryResults waits for the results of a range and writes them to guest memory
/// - HasUnwrittenQueryResults tells if there are any
/// - DropQueryResults forgets those the GPU engines have overwritten
/// - DropQueryResultsOnCpuWrite is the same for a write of the guest CPU or an unmapping
/// - ProtectsQueryResults tells if a page of the range is unreadable until a result is written
/// - HoldsQueryResultPage tells if one page is
/// and what its other hooks below do. They are plain calls: nothing here is virtual again.
template <class Derived>
class RasterizerCore : public VideoCore::RasterizerInterface,
                       protected ChannelSetupCaches<ChannelInfo> {
public:
    struct FrameDraws {
        uint32_t total{};
        uint32_t skipped{};             ///< Skipped while their pipeline compiles
        bool new_render_targets{}; ///< Some image was drawn to for the first time
    };
    /// Returns the draws since the previous call
    [[nodiscard]] FrameDraws TakeFrameDraws() {
        bool new_render_targets{};
        {
            std::scoped_lock lock{Self().Textures().mutex};
            new_render_targets = Self().Textures().TakeNewRenderTargets();
        }
        return {std::exchange(frame_draws, 0), std::exchange(frame_skipped_draws, 0),
                new_render_targets};
    }

    // Uniform buffers

    void BindGraphicsUniformBuffer(size_t stage, uint32_t index, GPUVAddr gpu_addr, uint32_t size) override {
        Self().Buffers().BindGraphicsUniformBuffer(stage, index, gpu_addr, size);
    }

    void DisableGraphicsUniformBuffer(size_t stage, uint32_t index) override {
        Self().Buffers().DisableGraphicsUniformBuffer(stage, index);
    }

    bool PrefetchUniform(size_t stage, uint32_t index, DAddr device_addr, uint32_t max_size,
                         UniformPrefetch& prefetch) override {
        return Self().Buffers().PrefetchUniform(stage, index, device_addr, max_size, prefetch);
    }

    uint64_t UniformPrefetchPosition() override {
        return Self().Buffers().UniformPrefetchPosition();
    }

    void ApplyUniformPrefetch(size_t stage, uint32_t index, const UniformPrefetch& prefetch) override {
        Self().Buffers().ApplyUniformPrefetch(stage, index, prefetch);
    }

    void ResetUniformPrefetch(uint64_t position) override {
        Self().Buffers().ResetUniformPrefetch(position);
    }

    // Reads of guest memory

    void FlushRegion(DAddr addr, uint64_t size, CacheType which = CacheType::All) override {
        FlushCaches(addr, size, which, false);
    }

    void FlushNativeRegion(DAddr addr, uint64_t size) override {
        FlushCaches(addr, size, CacheType::All, true);
    }

    bool MustFlushRegion(DAddr addr, uint64_t size, CacheType which = CacheType::All) override {
        which = Self().DeviceMemory().FilterFlushCaches(addr, size, which);
        if (True(which & CacheType::BufferCache) &&
            Self().Buffers().MayHaveGpuWrites(addr, size)) {
            std::scoped_lock lock{Self().Buffers().mutex};
            if (Self().Buffers().IsRegionGpuModified(addr, size)) {
                return true;
            }
        }
        // Query results not yet written to guest memory must be flushed at any accuracy.
        if (True(which & CacheType::QueryCache) && Self().HasUnwrittenQueryResults(addr, size)) {
            return true;
        }
        // Answering yes makes the engine read a render target back through guest memory
        if (!videoSettings.check_modified_textures) {
            return false;
        }
        if (True(which & CacheType::TextureCache)) {
            std::scoped_lock lock{Self().Textures().mutex};
            return Self().Textures().IsRegionGpuModified(addr, size);
        }
        return false;
    }

    RasterizerDownloadArea GetFlushArea(DAddr addr, uint64_t size) override {
        if (True(Self().DeviceMemory().FilterFlushCaches(addr, size, CacheType::TextureCache))) {
            std::scoped_lock lock{Self().Textures().mutex};
            if (const std::optional<RasterizerDownloadArea> area =
                    Self().Textures().GetFlushArea(addr, size)) {
                return *area;
            }
        }
        if constexpr (Derived::FLUSH_AREAS_INCLUDE_BUFFERS) {
            std::scoped_lock lock{Self().Buffers().mutex};
            if (const std::optional<RasterizerDownloadArea> area =
                    Self().Buffers().GetFlushArea(addr, size)) {
                return *area;
            }
        }
        return RasterizerDownloadArea{
            .startAddress = Common::AlignDown(addr, Core::DEVICE_PAGESIZE),
            .endAddress = Common::AlignUp(addr + size, Core::DEVICE_PAGESIZE),
            .preemtive = true,
        };
    }

    bool ReleasePublishedImages(DAddr addr, uint64_t size) override {
        if (False(Self().DeviceMemory().FilterFlushCaches(addr, size, CacheType::TextureCache))) {
            return true;
        }
        std::scoped_lock lock{Self().Textures().mutex};
        return Self().Textures().ReleasePublishedImages(addr, size);
    }

    bool MayFlushSharedPage(DAddr addr, uint64_t size) override {
        return Self().Buffers().MayHaveGpuWrites(addr, size) ||
               Self().Textures().MayHaveUnpublishedReadImage(addr, size);
    }

    VideoCore::SharedPageAccess ObserveSharedPage(DAddr addr, uint64_t size) override {
        bool deferred = false;
        {
            std::scoped_lock lock{Self().Buffers().mutex};
            if (Self().Buffers().IsRegionGpuModified(addr, size)) {
                if (!Self().Buffers().IsGpuModifiedRegionProtected(addr, size)) {
                    return VideoCore::SharedPageAccess::Flush;
                }
                if (!Settings::IsReadbackWaitSkipped() ||
                    Self().Buffers().HasReadCachedProtectedDownloads()) {
                    deferred = true;
                }
            }
        }
        std::scoped_lock lock{Self().Textures().mutex};
        if (Self().Textures().ObserveReadImages(addr, size)) {
            return VideoCore::SharedPageAccess::Flush;
        }
        return deferred ? VideoCore::SharedPageAccess::Deferred
                        : VideoCore::SharedPageAccess::Current;
    }

    bool MayHaveComputeWrites(DAddr addr, uint64_t size) override {
        return Self().CoherenceManager().MayHaveComputeWrites(addr, size);
    }

    uint64_t ComputeWriteEpoch() override {
        return Self().CoherenceManager().ComputeWriteEpoch();
    }

    bool AwaitsProtectedDownload(DAddr addr, uint64_t size) override {
        return ((!Settings::IsReadbackWaitSkipped() ||
                 Self().Buffers().HasReadCachedProtectedDownloads()) &&
                Self().Buffers().AwaitsProtectedDownload(addr, size)) ||
               Self().ProtectsQueryResults(addr, size);
    }

    bool HasReadCachedProtectedDownloads() const override {
        return Self().Buffers().HasReadCachedProtectedDownloads() ||
               Self().Textures().HasReadCachedProtectedDownloads();
    }

    bool MayDeferReadback(DAddr addr, uint64_t size) const override {
        return Self().Buffers().MayDeferReadback(addr, size);
    }

    void OpenWatchedReadbacks(DAddr addr, uint64_t size) override {
        std::scoped_lock lock{Self().Buffers().mutex};
        Self().Buffers().OpenWatchedReadbacks(addr, size);
    }

    void FetchDeferredReadbacks(DAddr addr, uint64_t size) override {
        std::scoped_lock lock{Self().Buffers().mutex};
        Self().Buffers().FetchDeferredReadbacks(addr, size);
    }

    void WaitProtectedBufferDownloads(DAddr addr, uint64_t size) override {
        Self().Buffers().WaitProtectedDownload(addr, size);
        Self().Textures().WaitProtectedDownload(addr, size);
    }

    bool IsReadCachedOnlyForQueryResults(DAddr addr, uint64_t size) const override {
        // Other caches may track the page, but none needs a download on a CPU read
        const DAddr end = addr + size;
        for (DAddr page = Common::AlignDown(addr, Core::DEVICE_PAGESIZE); page < end;
             page += Core::DEVICE_PAGESIZE) {
            if (!Self().HoldsQueryResultPage(page) ||
                !Self().DeviceMemory().IsReadCachedOnce(page, Core::DEVICE_PAGESIZE)) {
                return false;
            }
        }
        return true;
    }

    bool CommitReadbacksForEarlySignal() override {
        // Without CPU faults on pending readbacks, fast readback accepts stale reads.
        if (!Self().DeviceMemory().ProtectsReadCachedPages()) {
            return true;
        }
        // Readbacks are protected when they are committed, and the CPU can read them as soon as
        // the signal is published.
        bool pending;
        {
            Common::ScopedLockBoth lock{Self().Buffers().mutex, Self().Textures().mutex};
            pending = Self().Buffers().HasUncommittedFlushes() ||
                      Self().Textures().HasUncommittedFlushes();
        }
        if (pending) {
            Self().Fences().SignalReference();
        }
        Common::ScopedLockBoth lock{Self().Buffers().mutex, Self().Textures().mutex};
        return !Self().Textures().HasUnprotectedDownloads() &&
               !Self().Buffers().HasUnprotectedDownloads();
    }

    void DiscardReadbacksForEarlySignal(DAddr addr, uint64_t size) override {
        std::scoped_lock lock{Self().Buffers().mutex};
        if (Self().Buffers().IsRegionGpuModified(addr, size)) {
            Self().Buffers().EngineWriteMemory(addr, size);
        }
    }

    // Writes to guest memory

    void InvalidateRegion(DAddr addr, uint64_t size, CacheType which = CacheType::All) override {
        if (addr == 0 || size == 0) {
            return;
        }
        if (True(which & CacheType::TextureCache)) {
            std::scoped_lock lock{Self().Textures().mutex};
            Self().Textures().WriteMemory(addr, size, InDrawThread());
        }
        if (True(which & CacheType::BufferCache)) {
            std::scoped_lock lock{Self().Buffers().mutex};
            Self().Buffers().WriteMemory(addr, size);
        }
        if (True(which & CacheType::QueryCache)) {
            Self().DropQueryResults(addr, size);
        }
        if (True(which & CacheType::ShaderCache)) {
            Self().Pipelines().InvalidateRegion(addr, size);
        }
    }

    void InnerInvalidation(std::span<const std::pair<DAddr, std::size_t>> sequences) override {
        InvalidateSequences(sequences, false);
    }

    void InnerConstBufferInvalidation(
        std::span<const std::pair<DAddr, std::size_t>> sequences) override {
        InvalidateSequences(sequences, true);
    }

    void AccelerateInlineToMemory(GPUVAddr address, size_t copy_size,
                                  std::span<const uint8_t> memory) override {
        Coherence::Manager& coherence = Self().CoherenceManager();
        Coherence::ScopedDependencyCommand dep_cmd;
        if (coherence.DependenciesEnabled() && gpu_memory) [[unlikely]] {
            Coherence::PhysicalDependencyTracker& deps = coherence.Dependencies();
            dep_cmd.Begin(&deps, Coherence::CommandDescriptor{
                                     .kind = Coherence::CommandClass::InlineUpload,
                                     .tick = Self().GpuScheduler().CurrentTick(),
                                     .mapping_gen = coherence.MappingGeneration(),
                                     .gpu_mapping_gen = gpu_memory->MappingGeneration(),
                                 });
            deps.AddGuestAccess(*gpu_memory, Self().DeviceMemory(), address, copy_size,
                                Coherence::AccessIntent::Write, Coherence::AccessStage::Transfer);
        }
        // Kepler uploads the compute launch descriptor this way: guest memory needs the bytes too
        const std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(address);
        if (!cpu_addr) [[unlikely]] {
            gpu_memory->WriteBlock(address, memory.data(), copy_size);
            return;
        }
        gpu_memory->WriteBlockUnsafe(address, memory.data(), copy_size);
        {
            std::scoped_lock lock{Self().Buffers().mutex};
            if (!Self().Buffers().InlineMemory(*cpu_addr, copy_size, memory)) {
                Self().Buffers().EngineWriteMemory(*cpu_addr, copy_size);
            }
        }
        {
            std::scoped_lock lock{Self().Textures().mutex};
            Self().Textures().WriteMemory(*cpu_addr, copy_size, InDrawThread());
        }
        Self().Pipelines().InvalidateRegion(*cpu_addr, copy_size);
        Self().DropQueryResults(*cpu_addr, copy_size);
    }

    bool PrepareCpuWrite(DAddr addr, uint64_t size) override {
        Self().Buffers().PrepareCpuWrite(addr, size);
        Self().DropQueryResultsOnCpuWrite(addr, size);
        return Self().IsCachedOnlyForQueryResults(addr, size);
    }

    bool OnCPUWrite(DAddr addr, uint64_t size) override {
        if (addr == 0 || size == 0) {
            return false;
        }
        const CacheType caches = Self().DeviceMemory().FilterFlushCaches(
            addr, size, CacheType::BufferCache | CacheType::TextureCache);
        if (True(caches & CacheType::BufferCache)) {
            std::scoped_lock lock{Self().Buffers().mutex};
            if (Self().Buffers().OnCPUWrite(addr, size)) {
                return true;
            }
        } else {
            Self().OnCpuWriteOutsideBuffers(addr, size);
        }
        if (True(caches & CacheType::TextureCache)) {
            std::scoped_lock lock{Self().Textures().mutex};
            Self().Textures().WriteMemory(addr, size);
        }
        Self().Pipelines().InvalidateRegion(addr, size);
        if (caches != CacheType::None) {
            // Direct CPU fault handled without deferring to GPUDirtyMemoryManager / OnCacheInvalidation.
            Self().CoherenceManager().RecordDeviceWrite(
                Self().DeviceMemory(), addr, size,
                [&] { return Self().GpuScheduler().CurrentTick(); });
        }
        return false;
    }

    void OnCacheInvalidation(DAddr addr, uint64_t size) override {
        if (addr == 0 || size == 0) {
            return;
        }
        Self().DropQueryResultsOnCpuWrite(addr, size);
        {
            std::scoped_lock lock{Self().Textures().mutex};
            Self().Textures().WriteMemory(addr, size);
        }
        {
            std::scoped_lock lock{Self().Buffers().mutex};
            Self().Buffers().WriteMemory(addr, size);
        }
        Self().Pipelines().InvalidateRegion(addr, size);
    }

    void OnCoarseCacheInvalidation(DAddr addr, uint64_t size) override {
        if (addr == 0 || size == 0) {
            return;
        }
        const CacheType caches = Self().DeviceMemory().FilterFlushCaches(
            addr, size, CacheType::BufferCache | CacheType::TextureCache);
        if (True(caches & CacheType::TextureCache)) {
            std::scoped_lock lock{Self().Textures().mutex};
            Self().Textures().WriteMemory(addr, size);
        }
        if (True(caches & CacheType::BufferCache)) {
            std::scoped_lock lock{Self().Buffers().mutex};
            Self().Buffers().CoarseWriteMemory(addr, size);
        }
        Self().Pipelines().InvalidateRegion(addr, size);
    }

    uint64_t OnCacheInvalidationAhead(DAddr addr, uint64_t size) override {
        if (addr == 0 || size == 0) {
            return 0;
        }
        // Checks GPU writes and invalidates under one lock: a draw can not mark the range
        // GPU-modified in between
        std::scoped_lock lock{Self().Buffers().mutex};
        return Self().Buffers().WriteMemoryAhead(addr, size);
    }

    void OnGuestSynchronization() override {
        // Writes to pages already CPU-modified go unreported
        Self().Buffers().OnGuestSynchronization();
        Self().Textures().OnGuestSynchronization();
    }

    void InvalidateGPUCache() override {
        Self().Gpu().InvalidateGPUCache();
    }

    void UnmapMemory(DAddr addr, uint64_t size) override {
        Self().DropQueryResultsOnCpuWrite(addr, size);
        {
            std::scoped_lock lock{Self().Textures().mutex};
            Self().Textures().UnmapMemory(addr, size);
        }
        {
            std::scoped_lock lock{Self().Buffers().mutex};
            Self().Buffers().DropDeferredReadbacks(addr, size);
            Self().Buffers().InvalidateMemory(addr, size);
        }
        Self().Pipelines().OnCacheInvalidation(addr, size);
    }

    void ModifyGPUMemory(size_t as_id, GPUVAddr addr, uint64_t size,
                         bool preserve_contents = false) override {
        std::scoped_lock lock{Self().Textures().mutex};
        Self().Textures().UnmapGPUMemory(as_id, addr, size, preserve_contents);
    }

    void FinishGPUMemoryChanges() override {
        std::scoped_lock lock{Self().Textures().mutex};
        Self().Textures().UpdateSparseImages();
    }

    // Signals to the guest. PrepareGuestSignal records what the guest may read after one.

    void SignalFence(std::function<void()>&& func) override {
        Self().PrepareGuestSignal();
        // The guest takes this signal as the GPU being done with everything before it
        Self().Fences().SignalCompletedFence(std::move(func));
    }

    void WaitForFence() override {
        Self().PrepareGuestSignal();
        // The fence thread takes the cache locks
        Self().ReleaseDrawLocks();
        Self().Fences().WaitForFence();
    }

    void SyncOperation(std::function<void()>&& func) override {
        Self().PrepareGuestSignal();
        Self().Fences().SyncOperation(std::move(func));
    }

    void SignalSyncPoint(uint32_t value) override {
        Self().PrepareGuestSignal();
        Self().Fences().SignalSyncPoint(value);
    }

    void SignalSyncPointPassedAtDecode(uint32_t value) override {
        Self().PrepareGuestSignal();
        Self().Fences().SignalSyncPointPassedAtDecode(value);
    }

    void ReleaseFences(bool force = true) override {
        Self().ReleaseDrawLocks();
        Self().Fences().WaitPendingFences(force);
    }

    // Channels, copies and frames

    void InitializeChannel(Tegra::Control::ChannelState& channel) override {
        CreateChannel(channel);
        {
            Common::ScopedLockBoth lock{Self().Buffers().mutex, Self().Textures().mutex};
            Self().Textures().CreateChannel(channel);
            Self().Buffers().CreateChannel(channel);
        }
        Self().Pipelines().CreateChannel(channel);
        Self().OnChannelCreated(channel);
    }

    void BindChannel(Tegra::Control::ChannelState& channel) override {
        const int32_t channel_id = channel.bind_id;
        BindToChannel(channel_id);
        {
            Common::ScopedLockBoth lock{Self().Buffers().mutex, Self().Textures().mutex};
            Self().Textures().BindToChannel(channel_id);
            Self().Buffers().BindToChannel(channel_id);
        }
        Self().Pipelines().BindToChannel(channel_id);
        SetDrawBlocks(&channel.Graphics().Blocks());
        Self().OnChannelBound(channel);
    }

    void ReleaseChannel(int32_t channel_id) override {
        Self().BeforeChannelReleased(channel_id);
        EraseChannel(channel_id);
        if (current_channel_id == UNSET_CHANNEL) {
            // The blocks belong to the channel
            SetDrawBlocks(nullptr);
        }
        {
            Common::ScopedLockBoth lock{Self().Buffers().mutex, Self().Textures().mutex};
            Self().Textures().EraseChannel(channel_id);
            Self().Buffers().EraseChannel(channel_id);
        }
        Self().Pipelines().EraseChannel(channel_id);
    }

    bool AccelerateSurfaceCopy(const IR::BlitSurface& src, const IR::BlitSurface& dst,
                               const IR::BlitConfig& copy_config) override {
        std::scoped_lock lock{Self().Textures().mutex};
        return Self().Textures().BlitImage(dst, src, copy_config);
    }

    VideoCore::AccelerateDMAInterface& AccessAccelerateDMA() override {
        return Self().DmaEngine();
    }

    void LoadDiskResources(uint64_t title_id, std::stop_token stop_loading,
                           const VideoCore::DiskResourceLoadCallback& callback,
                           std::string_view content_identity = {}, std::string_view game_path = {},
                           std::string_view game_context = {},
                           VideoCore::ShaderImportRequest* import = nullptr) override {
        Self().Pipelines().LoadDiskResources(title_id, stop_loading, callback, content_identity,
                                             game_path, game_context, import);
    }

    void TickFrame() override {
        IR::OnFrame();
        Self().OnFrameEnd();
        if (Self().Lifetime().GetStats().pending_objects != 0) {
            Self().Lifetime().RefreshTimelines();
        }
        if (Self().CoherenceManager().DependenciesEnabled()) [[unlikely]] {
            Coherence::PhysicalDependencyTracker& deps = Self().CoherenceManager().Dependencies();
            TimelinePoint completed{};
            completed.ticks[static_cast<std::size_t>(QueueId::Graphics)] =
                Self().GpuScheduler().GetMasterSemaphore().KnownGpuTick();
            if (deps.PruneOnCompleteEnabled()) {
                (void)deps.PruneCompleted(completed);
            } else {
                deps.CollectRetiredResources(completed);
            }
            deps.RecordFrameSample();
        }
        Self().Fences().TickFrame();
        Self().Staging().TickFrame();
        {
            std::scoped_lock lock{Self().Textures().mutex};
            Self().Textures().TickFrame();
        }
        {
            std::scoped_lock lock{Self().Buffers().mutex};
            Self().Buffers().TickFrame();
        }
        Self().AfterFrameEnd();
        FrameLog::EndFrame();
    }

protected:
    /// Where the state of the draws is, in the bound channel. Null without a channel.
    void SetDrawBlocks(const IR::DrawBlocks* blocks) {
        ir_draw = blocks;
        Self().Buffers().ir_draw = blocks;
        Self().Textures().ir_draw = blocks;
        Self().Pipelines().ir_draw = blocks;
    }

    /// State of the current channel and arguments of its last draw, null without a channel
    const IR::DrawBlocks* ir_draw{};
    uint32_t frame_draws{};
    uint32_t frame_skipped_draws{};
    MemoryUsageAccount memory_usage{};

    /// Ties the caches to the ticks of the GPU and to the coherence manager. For the end of the
    /// constructor of Derived, once its objects exist.
    void ConnectCaches() {
        decltype(Self().GpuScheduler().GetMasterSemaphore()) ticks =
            Self().GpuScheduler().GetMasterSemaphore();
        Self().Lifetime().BindQueueAtomics(QueueId::Graphics, ticks.CurrentTickPtr(),
                                           ticks.KnownGpuTickPtr(), [&ticks]() -> uint64_t {
                                               ticks.Refresh();
                                               return ticks.KnownGpuTick();
                                           });
        Self().Textures().SetLifetimeManager(&Self().Lifetime());
        Self().Buffers().SetLifetimeManager(&Self().Lifetime());
        memory_usage.Configure(Self().Textures().GetDeviceLocalMemory(),
                               Self().Textures().CanReportMemoryUsage());
        Self().Textures().SetMemoryUsageAccount(&memory_usage);
        Self().Buffers().SetMemoryUsageAccount(&memory_usage);
        Self().Pipelines().SetMemoryUsageAccount(&memory_usage);
        Self().Textures().SetCoherenceManager(&Self().CoherenceManager(), Self().CoherenceMode());
        if (Self().CoherenceMode() != Coherence::ManagerMode::Off ||
            Self().CoherenceManager().DependenciesEnabled()) {
            Self().DeviceMemory().SetCoherenceManager(&Self().CoherenceManager());
        }
    }

    /// Undoes it, for the start of the destructor of Derived, while the caches and the scheduler are
    /// all still there. The fence worker uses them until it joins.
    void DisconnectCaches() {
        // Not the pipelines: their workers may still read the account, which outlives them
        Self().Buffers().SetMemoryUsageAccount(nullptr);
        Self().Textures().SetMemoryUsageAccount(nullptr);
        Self().DeviceMemory().SetCoherenceManager(nullptr);
        if (Self().CoherenceMode() != Coherence::ManagerMode::Off) {
            Self().CoherenceManager().OnFrame(1);
        }
        Self().Textures().DrainGCReadbacks();
    }

    /// Tells the access order tracker, when it runs, that the host reads the predicate of a draw
    void RecordPredicateAccess(const IR::Predicate& predicate) {
        Coherence::Manager& manager = Self().CoherenceManager();
        if (!manager.DependenciesEnabled() || !predicate.ReadsMemory() || predicate.address == 0)
            [[likely]] {
            return;
        }
        Coherence::PhysicalDependencyTracker& deps = manager.Dependencies();
        const uint64_t bytes = predicate.mode != IR::Predicate::Mode::Conditional ? 24 : 8;
        Coherence::ScopedDependencyCommand dep_cmd(
            &deps, Coherence::CommandDescriptor{
                       .kind = Coherence::CommandClass::Query,
                       .tick = Self().GpuScheduler().CurrentTick(),
                       .mapping_gen = manager.MappingGeneration(),
                       .gpu_mapping_gen = gpu_memory->MappingGeneration(),
                   });
        deps.AddGuestAccess(
            *gpu_memory, Self().DeviceMemory(), predicate.address, bytes,
            Coherence::AccessIntent::Read, Coherence::AccessStage::Query,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Query});
    }

private:
    [[nodiscard]] Derived& Self() noexcept {
        return static_cast<Derived&>(*this);
    }
    [[nodiscard]] const Derived& Self() const noexcept {
        return static_cast<const Derived&>(*this);
    }

    /// Images the draw thread overwrites stay tracked
    [[nodiscard]] static bool InDrawThread() noexcept {
        return VideoCore::gpu_thread_role == VideoCore::GpuThreadRole::Draw;
    }

    void FlushCaches(DAddr addr, uint64_t size, CacheType which, bool native_read) {
        if (addr == 0 || size == 0) {
            return;
        }
        // Pages no cache registered are skipped without taking any lock.
        which = Self().DeviceMemory().FilterFlushCaches(addr, size, which);
        if (which == CacheType::None) {
            return;
        }
        const FrameLog::Part frame_part{FrameTime::Readback};
        if (True(which & CacheType::TextureCache)) {
            std::scoped_lock lock{Self().Textures().mutex};
            Self().Textures().DownloadMemory(addr, size, native_read);
        }
        // Draws read conditions and arguments next to data of the caches: most reads need nothing
        if (True(which & CacheType::BufferCache) && Self().Buffers().MayNeedDownload(addr, size)) {
            std::scoped_lock lock{Self().Buffers().mutex};
            Self().Buffers().DownloadMemory(addr, size);
        }
        if (True(which & CacheType::QueryCache)) {
            Self().FlushQueryResults(addr, size);
        }
    }

    void InvalidateSequences(std::span<const std::pair<DAddr, std::size_t>> sequences,
                             bool const_buffer_uploads) {
        // Mostly constant buffer data written before a draw: skip the caches with nothing in those
        // pages
        CacheType caches = CacheType::None;
        for (const auto& [addr, size] : sequences) {
            caches |= Self().DeviceMemory().FilterFlushCaches(
                addr, size,
                CacheType::TextureCache | CacheType::QueryCache | CacheType::ShaderCache);
        }
        if (True(caches & CacheType::TextureCache)) {
            std::scoped_lock lock{Self().Textures().mutex};
            const bool keep_tracked = InDrawThread();
            for (const auto& [addr, size] : sequences) {
                Self().Textures().WriteMemory(addr, size, keep_tracked);
            }
        }
        {
            std::scoped_lock lock{Self().Buffers().mutex};
            for (const auto& [addr, size] : sequences) {
                // Maxwell3D journals constant buffer uploads for the bindings that read them
                if (const_buffer_uploads) {
                    Self().Buffers().ConstBufferWriteMemory(addr, size);
                } else {
                    Self().Buffers().EngineWriteMemory(addr, size);
                }
            }
        }
        if (True(caches & CacheType::QueryCache)) {
            for (const auto& [addr, size] : sequences) {
                Self().DropQueryResults(addr, size);
            }
        }
        if (True(caches & CacheType::ShaderCache)) {
            Self().Pipelines().InvalidateRegions(sequences);
        } else {
            // Shaders marked for removal by an unmap still leave the lookup cache here
            Self().Pipelines().SyncGuestHost();
        }
    }
};

} // namespace VideoCommon
