// SPDX-FileCopyrightText: 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <queue>

#include "common/thread_worker.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/texture_cache/hash.h"
#include "common/literals.h"
#include "yuzu_video_core/lru_cache.h"
#include "yuzu_video_core/memory_budget.h"
#include "common/polyfill_ranges.h"
#include "common/range_sets.h"
#include "yuzu_video_core/recursive_mutex.h"
#include "common/scratch_buffer.h"
#include "yuzu_video_core/slot_vector.h"
#include "yuzu_video_core/bindings/draw_bindings.h"
#include "yuzu_video_core/compatible_formats.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/lifetime/resource_lifetime.h"
#include "yuzu_video_core/ir/transfer_command.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/attachment_dependencies.h"
#include "yuzu_video_core/texture_cache/descriptor_table.h"
#include "yuzu_video_core/texture_cache/image_view_descriptor_index.h"
#include "yuzu_video_core/texture_cache/image_base.h"
#include "yuzu_video_core/texture_cache/image_info.h"
#include "yuzu_video_core/texture_cache/image_view_base.h"
#include "yuzu_video_core/texture_cache/sampler_info.h"
#include "yuzu_video_core/texture_cache/render_targets.h"
#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/gpu_write_history.h"
#include "yuzu_video_core/texture_cache/readback_page_tracker.h"
#include "yuzu_video_core/texture_cache/types.h"
#include "yuzu_video_core/textures/texture.h"

namespace Tegra {
namespace Control {
struct ChannelState;
}
} // namespace Tegra

namespace VideoCommon::IR {
struct ClearCommand;
struct ComputeCommand;
struct DrawBlocks;
}

namespace Shader {
enum class ImageFormat : uint32_t;
}

namespace VideoCommon {

class CpuReadTextures;

using Tegra::Texture::TICEntry;
using Tegra::Texture::TSCEntry;
using VideoCore::Surface::PixelFormat;
using namespace Common::Literals;

struct ImageViewInOut {
    uint32_t index{};
    bool blacklist{};
    std::optional<Shader::ImageFormat> storage_format{};
    /// Entry of a table indexed by the shader, which may never sample it
    bool is_table{};
    /// Compute shadow instructions need a depth-capable view even for an R32F TIC.
    bool depth_compare{};
    /// Size queries do not depend on prior attachment writes.
    bool dimensions_only{};
    bool uses_dimensions_storage{};
    ImageViewId id{};
};

struct RuntimeTextureTable {
    struct Entry {
        uint32_t index;
        ImageViewId view;

        bool operator==(const Entry&) const = default;
    };
    // Empty and invalid TIC entries are represented by the null view at the backend.
    std::vector<Entry> images;
    std::vector<SamplerId> samplers;
    // View of each entry, null ones included
    std::vector<ImageViewId> views;
    uint64_t version{};
    // Entries that differ from version changed_since, where only views of images changed.
    // Older versions differ in ways that are not listed.
    std::vector<uint32_t> changed_entries;
    uint64_t changed_since{};
};

/// What a guest texture table read by shaders held when it was last prepared
struct RuntimeTableState {
    RuntimeTextureTable table;
    std::vector<TICEntry> tics, tic_scratch;
    std::vector<TSCEntry> tscs, tsc_scratch;
    // Entries whose descriptor changed or whose view was removed
    std::vector<uint32_t> stale_entries;
    // Image of each entry, null for buffers and null views
    std::vector<ImageId> entry_images;
    // Images of the entries, and those that an overlap with other sample counts can change. An image
    // that left the table can remain in both lists until they are built again: it has no reference
    // left.
    std::vector<ImageId> images;
    std::vector<ImageId> msaa_images;
    // Entries using each image slot
    std::vector<uint32_t> image_references;
    size_t next_touched_image{};
    size_t removed_views_seen{};
    uint64_t snapshot_epoch{};
    uint64_t view_epoch{};
    uint64_t prepared_frame = std::numeric_limits<uint64_t>::max();
    uint64_t cpu_modified_epoch{};
    uint64_t msaa_overlap_epoch{};
    uint64_t alias_dirty_epoch{};
    uint64_t dirty_aliases_seen{};
    bool has_deferred_rt_aliases{};
    uint64_t mapping_generation{};
    const void* channel{};
    GPUVAddr tic_addr{};
    GPUVAddr tsc_addr{};

    [[nodiscard]] bool Uses(ImageId id) const noexcept {
        return id.index < image_references.size() && image_references[id.index] != 0;
    }
};

struct AsyncDecodeContext {
    ImageId image_id{};
    Common::ScratchBuffer<uint8_t> decoded_data;
    boost::container::small_vector<BufferImageCopy, 16> copies;
    /// The image was deleted and its slot may be reused.
    std::atomic_bool cancelled{false};
    std::atomic_bool complete{false};
};

using TextureCacheGPUMap = std::unordered_map<uint64_t, std::vector<ImageId>, Common::IdentityHash<uint64_t>>;
using TextureCacheCPUMap = std::unordered_map<uint64_t, std::vector<ImageMapId>, Common::IdentityHash<uint64_t>>;
using SparseViews = std::unordered_map<ImageId, boost::container::small_vector<ImageViewId, 16>>;

class TextureCacheChannelInfo : public ChannelInfo {
public:
    TextureCacheChannelInfo() = delete;
    TextureCacheChannelInfo(Tegra::Control::ChannelState& state) noexcept;
    TextureCacheChannelInfo(const TextureCacheChannelInfo& state) = delete;
    TextureCacheChannelInfo& operator=(const TextureCacheChannelInfo&) = delete;

    DescriptorTable<TICEntry> graphics_image_table{gpu_memory};
    DescriptorTable<TSCEntry> graphics_sampler_table{gpu_memory};
    std::vector<SamplerId> graphics_sampler_ids;
    std::vector<ImageViewId> graphics_image_view_ids;

    DescriptorTable<TICEntry> compute_image_table{gpu_memory};
    DescriptorTable<TSCEntry> compute_sampler_table{gpu_memory};
    std::vector<SamplerId> compute_sampler_ids;
    std::vector<ImageViewId> compute_image_view_ids;

    std::unordered_map<TICEntry, ImageViewId> image_views;
    std::unordered_map<TSCEntry, SamplerId> samplers;

    TextureCacheGPUMap* gpu_page_table;
    TextureCacheGPUMap* sparse_page_table;
    size_t gpu_page_table_index{};
};

template <class P>
class TextureCache : public VideoCommon::ChannelSetupCaches<TextureCacheChannelInfo> {
    /// Address shift for caching images into a hash table
    static constexpr uint64_t YUZU_PAGEBITS = 20;

    static constexpr bool ENABLE_VALIDATION = P::ENABLE_VALIDATION;
    static constexpr bool HAS_DEVICE_MEMORY_INFO = P::HAS_DEVICE_MEMORY_INFO;
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = P::IMPLEMENTS_ASYNC_DOWNLOADS;

    static constexpr size_t UNSET_CHANNEL{std::numeric_limits<size_t>::max()};

    static constexpr MemoryBudget::Floor MEMORY_FLOOR{.expected = 1_GiB + 125_MiB, .critical = 1_GiB + 625_MiB};
    static constexpr uint64_t COSTLY_KEEP_TICKS = 300;
    // Frames in which every image of a runtime texture table is marked used once. They are less
    // than the age at which the garbage collector takes an image for each level of memory use: 10
    // frames from the critical level, 25 from the expected one and 300 below.
    static constexpr uint64_t RUNTIME_TABLE_CRITICAL_TOUCH_FRAMES = 8;
    static constexpr uint64_t RUNTIME_TABLE_EXPECTED_TOUCH_FRAMES = 20;
    static constexpr uint64_t RUNTIME_TABLE_IDLE_TOUCH_FRAMES = 128;
    // Frames after which a slower pace comes back
    static constexpr uint64_t RUNTIME_TABLE_TOUCH_HOLD_FRAMES = 300;

    using Runtime = typename P::Runtime;
    static constexpr bool SUPPORTS_ASYNC_GC =
        IMPLEMENTS_ASYNC_DOWNLOADS && requires(Runtime& backend, uint64_t tick) {
            backend.CurrentTick();
            backend.IsFree(tick);
            backend.Wait(tick);
            backend.Flush();
        };
    using Image = typename P::Image;
    using ImageAlloc = typename P::ImageAlloc;
    using Sampler = typename P::Sampler;
    using Framebuffer = typename P::Framebuffer;
    using AsyncBuffer = typename P::AsyncBuffer;
    using BufferType = typename P::BufferType;

    struct BlitImages {
        ImageId dst_id;
        ImageId src_id;
        PixelFormat dst_format;
        PixelFormat src_format;
    };

public:
    using ImageView = typename P::ImageView;

    /// The render targets and the descriptor tables come from these blocks, set by the rasterizer.
    const VideoCommon::IR::DrawBlocks* ir_draw{};

    explicit TextureCache(Runtime&, Tegra::MaxwellDeviceMemoryManager&);

    /// The id of an erased view is reused at once: a backend that hands out bindless slots by
    /// view frees the old view's slot first
    void ReleaseBindlessSlot(ImageViewId image_view_id, bool immediate = false) {
        if constexpr (requires { runtime.ReleaseBindlessView(image_view_id, immediate); }) {
            runtime.ReleaseBindlessView(image_view_id, immediate);
        }
    }
    ~TextureCache();

    [[nodiscard]] Runtime& GetRuntime() noexcept {
        return runtime;
    }

    /// Drain deferred GC copies before the backend's submission dependencies are destroyed.
    void DrainGCReadbacks();

    /// Notify the cache that a new frame has been queued
    void SetLifetimeManager(ResourceLifetimeManager* manager) noexcept {
        sentenced_images.Attach(manager);
        sentenced_image_view.Attach(manager);
        sentenced_framebuffers.Attach(manager);
    }

    void SetCoherenceManager(Coherence::Manager* manager,
                             Coherence::ManagerMode mode = Coherence::ManagerMode::Off) noexcept {
        coherence_manager = manager;
        coherence_mode = mode;
    }

    void SetMemoryUsageAccount(MemoryUsageAccount* account) noexcept {
        memory_usage = account;
    }

    [[nodiscard]] uint64_t GetDeviceLocalMemory() const noexcept {
        if constexpr (HAS_DEVICE_MEMORY_INFO) {
            return runtime.GetDeviceLocalMemory();
        } else {
            return 0;
        }
    }

    [[nodiscard]] bool CanReportMemoryUsage() const noexcept {
        return runtime.CanReportMemoryUsage();
    }

    [[nodiscard]] EvictionReuploadCounter::Stats EvictionStats() const noexcept {
        return eviction_reuploads.GetStats();
    }

    /// Set once, before the GPU thread starts.
    void SetCpuReadTextures(CpuReadTextures* textures) noexcept {
        cpu_read_textures = textures;
    }

    [[nodiscard]] bool ReadsBackForCpu() const noexcept {
        return cpu_read_textures != nullptr;
    }

    void QueueDownloadsForCpu();

    void TickFrame();

    /// Frees every image not used in the last frames, for a system that asks for memory back: a few
    /// at each frame, or all of them now, with a wait for the GPU, when no frame is to come.
    void TrimMemory(bool now);

    /// Return a constant reference to the given image view id
    [[nodiscard]] const ImageView& GetImageView(ImageViewId id) const noexcept;

    /// Return a reference to the given image view id
    [[nodiscard]] ImageView& GetImageView(ImageViewId id) noexcept;

    /// Get the imageview from the graphics descriptor table in the specified index
    [[nodiscard]] ImageView& GetImageView(uint32_t index) noexcept;

    /// Mark an image as modified from the GPU
    void MarkModification(ImageId id);

    /// Fill image_view_ids with the graphics images in indices
    template <bool has_blacklists>
    void FillGraphicsImageViews(std::span<ImageViewInOut> views);

    /// Refresh the shader-indexed TIC/TSC prefixes and prepare the live image views.
    const RuntimeTextureTable& PrepareGraphicsTextureTable(uint32_t images, uint32_t samplers,
                                                           bool render_targets_changed = false);

    /// Same for the compute TIC/TSC tables. Views are prepared on every call.
    const RuntimeTextureTable& PrepareComputeTextureTable(
        const VideoCommon::IR::ComputeCommand& command, uint32_t images, uint32_t samplers);

    [[nodiscard]] uint64_t ImageViewEpoch() const noexcept {
        return image_view_epoch;
    }

    [[nodiscard]] uint64_t RuntimeTableEpoch() const noexcept {
        return runtime_table_epoch;
    }

    [[nodiscard]] uint64_t FrameTick() const noexcept {
        return frame_tick;
    }

    [[nodiscard]] uint64_t CpuModifiedEpoch() const noexcept {
        return cpu_modified_epoch;
    }

    [[nodiscard]] uint64_t ImageStructureEpoch() const noexcept {
        return image_structure_epoch;
    }

    [[nodiscard]] uint64_t AliasDirtyEpoch() const noexcept {
        return alias_dirty_epoch;
    }

    [[nodiscard]] bool RuntimeTablesTracked() const noexcept {
        return runtime_tables_tracked;
    }

    [[nodiscard]] size_t RuntimeTrackedTicCount() const noexcept {
        return runtime_tracked_tic_count;
    }

    [[nodiscard]] size_t RuntimeTrackedTscCount() const noexcept {
        return runtime_tracked_tsc_count;
    }

    void EnsureRuntimeDescriptorTracking(size_t min_tics, size_t min_tscs) {
        const size_t tic_entries =
            static_cast<size_t>(channel_state->graphics_image_table.Limit()) + 1;
        const size_t tsc_entries =
            static_cast<size_t>(channel_state->graphics_sampler_table.Limit()) + 1;
        if (runtime_tracked_tic_count > tic_entries || runtime_tracked_tsc_count > tsc_entries)
            [[unlikely]] {
            // Entries past a lowered limit resolve to null now
            UntrackRuntimeDescriptorTables();
        }
        const size_t tic_count =
            std::min<size_t>(std::max(min_tics, runtime_tracked_tic_count), tic_entries);
        const size_t tsc_count =
            std::min<size_t>(std::max(min_tscs, runtime_tracked_tsc_count), tsc_entries);
        const GraphicsTables tables = CurrentGraphicsTables();
        TrackRuntimeDescriptorTables(tables.images, tic_count, tables.samplers, tsc_count,
                                     gpu_memory->MappingGeneration());
    }

    /// Where the image and sampler descriptors of graphics draws are
    struct GraphicsTables {
        GPUVAddr images;
        GPUVAddr samplers;
        uint32_t last_image;
        uint32_t last_sampler;
    };
    [[nodiscard]] GraphicsTables CurrentGraphicsTables() const;

    [[nodiscard]] bool IsBoundRenderTarget(ImageId image_id) const;

    [[nodiscard]] const RenderTargets& CurrentRenderTargets() const noexcept {
        return render_targets;
    }

    /// Images of the views that an alias can make stale without a new epoch, for example
    /// when the alias is the bound render target and its sync is deferred
    template <typename OutVec>
    void CollectAliasedViewImages(std::span<const ImageViewInOut> views, OutVec& out) const {
        out.clear();
        for (const ImageViewInOut& view : views) {
            if (!view.id || view.id == NULL_IMAGE_VIEW_ID) {
                continue;
            }
            const ImageId image_id = slot_image_views[view.id].image_id;
            if (!image_id) {
                continue;
            }
            const ImageBase& image = slot_images[image_id];
            const bool can_be_stale =
                !image.aliased_images.empty() ||
                (image.info.num_samples != 1 && !image.overlapping_images.empty());
            if (can_be_stale && std::ranges::find(out, image_id) == out.end()) {
                out.push_back(image_id);
            }
        }
    }

    [[nodiscard]] bool AnyAliasesDirty(std::span<const ImageId> images) const noexcept {
        return std::ranges::any_of(images,
                                   [this](ImageId id) { return slot_images[id].aliases_dirty; });
    }

    template <typename OutVec>
    void CollectBoundRenderTargetViews(std::span<const ImageViewInOut> views,
                                       OutVec& out_rt_views, uint32_t& out_max_tic) const {
        out_rt_views.clear();
        boost::container::small_vector<ImageId, 16> rt_images;
        const auto add_rt_and_aliases = [&](ImageViewId target_id) {
            if (!target_id) {
                return;
            }
            const ImageId img_id = slot_image_views[target_id].image_id;
            if (std::ranges::find(rt_images, img_id) == rt_images.end()) {
                rt_images.push_back(img_id);
            }
            for (const AliasedImage& alias : slot_images[img_id].aliased_images) {
                if (std::ranges::find(rt_images, alias.id) == rt_images.end()) {
                    rt_images.push_back(alias.id);
                }
            }
        };
        for (const ImageViewId ct_id : render_targets.color_buffer_ids) {
            add_rt_and_aliases(ct_id);
        }
        add_rt_and_aliases(render_targets.depth_buffer_id);
        uint32_t max_tic = 0;
        if (rt_images.empty()) {
            for (const ImageViewInOut& v : views) {
                max_tic = std::max(max_tic, v.index);
            }
            out_max_tic = max_tic;
            return;
        }
        const ImageId* const rt_data = rt_images.data();
        const size_t num_rts = rt_images.size();
        for (const ImageViewInOut& v : views) {
            max_tic = std::max(max_tic, v.index);
            if (!v.id) {
                continue;
            }
            const ImageView& view = slot_image_views[v.id];
            if (view.IsBuffer()) {
                continue;
            }
            const ImageId img_id = view.image_id;
            for (size_t i = 0; i < num_rts; ++i) {
                if (rt_data[i] == img_id) {
                    out_rt_views.push_back(v);
                    break;
                }
            }
        }
        out_max_tic = max_tic;
    }

    /// Keeps blacklisted images from scaling up while a draw reuses its resolved views
    void ResetBlacklistedScaleRatings(std::span<const ImageViewInOut> views);

    /// Fill image_view_ids with the compute images in indices
    void FillComputeImageViews(std::span<ImageViewInOut> views);

    // Filter a direct TIC entry before creating/uploading an unrelated image.
    bool IsCompute3DImage(uint32_t index, bool is_integer, bool is_signed);

    /// Handle feedback loops during draws.
    void CheckFeedbackLoop(std::span<const ImageViewInOut> views);

    /// Leaves a guest barrier to the next draws. False when the open pass has to end now:
    /// CheckFeedbackLoop does not know what it wrote.
    [[nodiscard]] bool DeferReadBarrier();

    /// Marks the render targets a draw writes, for the feedback loop checks of later draws.
    void MarkRenderTargetsWritten(uint32_t color_mask, bool depth);

    /// For a draw that keeps its render targets prepared and skips UpdateRenderTargets: marks
    /// them as UpdateRenderTargets does targets that did not change. They are GPU-modified again
    /// after a download, newest in modification order and used in this frame. Nothing is done
    /// while none of that can differ from the last time.
    void MarkRenderTargetsModified()
    {
        if (rt_mark.targets_generation == render_targets_generation &&
            rt_mark.modification_tick == modification_tick && rt_mark.frame_tick == frame_tick &&
            rt_mark.gpu_modified_clears == gpu_modified_clears &&
            rt_mark.readback_tick == RenderTargetMarkReadbackTick() &&
            coherence_mode == Coherence::ManagerMode::Off) [[likely]]
        {
            return;
        }
        MarkRenderTargetsModifiedSlow();
    }

    /// Marks the color render target at `index` as cleared in the command buffer being recorded
    void MarkColorTargetCleared(size_t index);

    void RecordClearAccesses(uint64_t tick, const VideoCommon::IR::ClearCommand& clear);
    void RecordImageTransferAccesses(uint64_t tick, ImageId image_id, const Image& image,
                                     const SubresourceLayers& subresource, GPUVAddr buffer,
                                     uint64_t size, bool upload);
    void RecordGraphicsImageAccesses(std::span<const ImageViewInOut> views, uint32_t color_write_mask,
                                     bool depth_read, bool depth_write, bool has_runtime_table);
    void RecordImageViewAccesses(std::span<const ImageViewInOut> views,
                                 Coherence::AccessStage sampled_stage,
                                 Coherence::AccessStage storage_stage, bool has_runtime_table);
    void RecordComputeImageAccesses(std::span<const ImageViewInOut> views, bool has_runtime_table);
    void RecordDrawTextureAccesses(uint64_t tick, const ImageView& src_view);
    void RecordPresentAccess(uint64_t tick, const ImageView& view);

    /// Get the sampler from the graphics descriptor table in the specified index
    Sampler* GetGraphicsSampler(uint32_t index);

    /// Get the sampler id from the graphics descriptor table in the specified index
    SamplerId GetGraphicsSamplerId(uint32_t index);

    /// Get the sampler id from the compute descriptor table in the specified index
    SamplerId GetComputeSamplerId(uint32_t index);

    /// Return a constant reference to the given sampler id
    [[nodiscard]] const Sampler& GetSampler(SamplerId id) const noexcept;

    /// Return a reference to the given sampler id
    [[nodiscard]] Sampler& GetSampler(SamplerId id) noexcept;

    /// Returns true if the image backing @p id has been modified by the GPU
    /// (render target, shadow map, storage image, etc.) rather than being a
    /// static CPU-uploaded texture.
    [[nodiscard]] const Image& GetImage(ImageId id) const noexcept {
        return slot_images[id];
    }

    [[nodiscard]] bool IsImageGpuModified(ImageId id) const noexcept {
        return id && True(slot_images[id].flags & ImageFlagBits::GpuModified);
    }

    /// True when a command recorded since the last submission fills the image. Commands moved ahead
    /// of that submission would read what it held before.
    [[nodiscard]] bool IsImageWrittenInSubmission(ImageId id) const noexcept {
        return slot_images[id].host_content_tick == runtime.CurrentTick();
    }
    [[nodiscard]] bool AreViewsWrittenInSubmission(std::span<const ImageViewInOut> views) const {
        return std::ranges::any_of(views, [this](const ImageViewInOut& view) {
            return IsImageWrittenInSubmission(slot_image_views[view.id].image_id);
        });
    }

    /// True when marking the image as written while it was not can lose guest data. Another image
    /// then holds the same guest memory, and the last one marked wins: its alias copies or its
    /// readback would overwrite newer data. Images flushed by force also download for nothing.
    [[nodiscard]] bool NeedsExactWrites(ImageId id) const noexcept {
        if (!id) {
            return false;
        }
        const ImageBase& image = slot_images[id];
        return !image.aliased_images.empty() || !image.overlapping_images.empty() ||
               image.info.forced_flushed;
    }

    /// Refresh the state for graphics image view and sampler descriptors
    void SynchronizeGraphicsDescriptors();

    /// Raised when a texture handle may resolve to another view or sampler: descriptor tables
    /// moved or written, images created, deleted or rescaled, mappings changed
    [[nodiscard]] uint64_t ViewBindingSignal() const noexcept {
        return view_binding_signal.Value();
    }

    /// False when writes to the graphics descriptor tables can't be seen: then a handle may
    /// resolve differently at any draw
    [[nodiscard]] bool GraphicsTablesTracked() const noexcept {
        return tables_tracked;
    }

    /// Prepares already-resolved views for sampling without re-reading guest descriptor tables.
    void PrepareImageViewsForSample(std::span<const ImageViewInOut> views,
                                    bool targets_pending = false) {
        for (const ImageViewInOut& view : views) {
            if (view.id != NULL_IMAGE_VIEW_ID && view.id != ImageViewId{}) {
                if constexpr (requires(const ImageView& v) { v.HasDimensionsStorage(); }) {
                    if (!targets_pending && view.uses_dimensions_storage &&
                        slot_image_views[view.id].HasDimensionsStorage() &&
                        IsBoundRenderTarget(slot_image_views[view.id].image_id)) {
                        const Image& image = slot_images[slot_image_views[view.id].image_id];
                        lru_cache.Touch(image.lru_index, frame_tick);
                        continue;
                    }
                }
                PrepareImageViewForSample(view.id);
            }
        }
    }

    /// Changes each time the render targets are looked up again from the guest registers, by a
    /// draw or by a clear
    [[nodiscard]] uint64_t RenderTargetsGeneration() const noexcept {
        return render_targets_generation;
    }

    /// True when no currently bound render target needs a CPU upload or alias synchronization.
    [[nodiscard]] bool AreRenderTargetsClean() const noexcept {
        const auto clean_rt = [this](ImageViewId view_id) noexcept {
            if (!view_id || view_id == NULL_IMAGE_VIEW_ID) {
                return true;
            }
            const ImageViewBase& view = slot_image_views[view_id];
            if (view.IsBuffer()) {
                return true;
            }
            const Image& image = slot_images[view.image_id];
            return !image.aliases_dirty && False(image.flags & ImageFlagBits::CpuModified) &&
                   (image.info.num_samples == 1 || image.overlapping_images.empty());
        };
        for (const ImageViewId color_id : render_targets.color_buffer_ids) {
            if (!clean_rt(color_id)) {
                return false;
            }
        }
        return clean_rt(render_targets.depth_buffer_id);
    }

    [[nodiscard]] uint64_t ViewContentSignal() const noexcept {
        return view_content_signal.Value();
    }

    /// Writes to pages already CPU-modified go unreported until the guest synchronizes
    void OnGuestSynchronization() noexcept {
        view_content_signal.Raise();
    }

    /// Call before guest memory is written without WriteMemory (accelerated DMA buffer writes).
    /// Marks overlapping images CPU-modified so stale VRAM contents cannot overwrite the new
    /// bytes, and bumps descriptor epochs when the write reaches descriptor tables. A
    /// GPU-modified image the write covers only in part, or that a write with gaps (dense_write
    /// false: rows with padding) overlaps, is published to guest memory first, so its bytes
    /// outside the write stay current.
    void NotifyUnsafeWrite(GPUVAddr gpu_addr, size_t size, ImageId exclude_id, bool dense_write);

    /// Counts the images brought up to date from newer aliases.
    [[nodiscard]] uint64_t AliasSyncCount() const noexcept {
        return alias_sync_count;
    }
    /// Refresh the state for compute image view and sampler descriptors
    void SynchronizeComputeDescriptors(const VideoCommon::IR::ComputeCommand& dispatch);

    /// Updates the Render Targets if they can be rescaled
    /// @retval True if the Render Targets have been rescaled.
    bool RescaleRenderTargets(const VideoCommon::IR::ClearCommand* clear = nullptr);

    /// Update bound render targets and upload memory if necessary
    /// @param is_clear True when the render targets are being used for clears
    void UpdateRenderTargets(bool is_clear, const VideoCommon::IR::ClearCommand* clear = nullptr);

    /// True when every bound render target was drawn to in most of the recent frames, so that a
    /// draw skipped now is redrawn by a later frame. UpdateRenderTargets should be called before this
    [[nodiscard]] bool RenderTargetsDrawnBefore() const;

    /// True when an image was drawn to for the first time since the previous call
    [[nodiscard]] bool TakeNewRenderTargets() {
        return std::exchange(has_new_render_targets, false);
    }

    /// Image view bound as a color render target, null when none is
    /// UpdateRenderTargets should be called before this
    [[nodiscard]] ImageViewId ColorBufferViewId(size_t index) const noexcept {
        return render_targets.color_buffer_ids[index];
    }

    /// Find a framebuffer with the currently bound render targets
    /// UpdateRenderTargets should be called before this
    Framebuffer* GetFramebuffer();

    /// Isolate one attachment/layer for helper draws. NUM_RT selects depth/stencil.
    Framebuffer* GetClearFramebuffer(size_t color_attachment, uint32_t layer);

    /// Mark images in a range as modified from the CPU
    /// The GPU thread sets keep_tracked for its own writes: they cause no page fault, so the images
    /// stay tracked until the next upload, instead of protecting the same pages again. A later
    /// CPU access releases them.
    void WriteMemory(DAddr cpu_addr, size_t size, bool keep_tracked = false);

    template <typename BufferHandle>
    void UpdateImagesFromBuffer(DAddr cpu_addr, size_t size, BufferHandle buffer,
                                uint64_t buffer_offset);

    /// Download contents of host images to guest memory in a region
    void DownloadMemory(DAddr cpu_addr, size_t size, bool native_read = false);

    std::optional<RasterizerDownloadArea> GetFlushArea(DAddr cpu_addr, uint64_t size);

    /// Stop protecting the images of a region that an asynchronous download wrote to guest
    /// memory since the last GPU write. Returns false when a download is still needed.
    [[nodiscard]] bool ReleasePublishedImages(DAddr cpu_addr, uint64_t size);

    /// Remove images in a region
    void UnmapMemory(DAddr cpu_addr, size_t size);

    /// Remove images in a region
    void UnmapGPUMemory(size_t as_id, GPUVAddr gpu_addr, size_t size,
                        bool preserve_contents = false);

    /// Once the pages are changed: finds the memory of the sparse images UnmapGPUMemory kept
    void UpdateSparseImages();

    /// Blit an image with the given parameters
    bool BlitImage(const VideoCommon::IR::BlitSurface& dst,
                   const VideoCommon::IR::BlitSurface& src,
                   const VideoCommon::IR::BlitConfig& copy);

    /// Try to find a cached image view in the given CPU address
    [[nodiscard]] std::pair<ImageView*, bool> TryFindFramebufferImageView(
        const Tegra::FramebufferConfig& config, DAddr cpu_addr);

    /// Return true when there are uncommitted images to be downloaded
    [[nodiscard]] bool HasUncommittedFlushes() const noexcept;

    /// Return true when the last committed downloads could be read by the CPU before they are
    /// published
    [[nodiscard]] bool LastCommitUnprotected() const noexcept {
        return !pending_unprotected_downloads.empty() && pending_unprotected_downloads.back();
    }

    /// Return true when a committed download the CPU can read before its publication is
    /// still in flight
    [[nodiscard]] bool HasUnprotectedDownloads() const noexcept {
        return unprotected_downloads != 0;
    }

    /// Lock-free: true when at least one committed batch marked its pages read-cached.
    /// Keeps hot-toggling skip_readback_wait on mid-game from bypassing already-committed batches.
    [[nodiscard]] bool HasReadCachedProtectedDownloads() const noexcept {
        return full_read_cached_batches.load(std::memory_order_acquire) != 0;
    }

    /// Lock-free: true when the region may hold a committed download that keeps it unreadable
    /// by the CPU until it is published
    [[nodiscard]] bool AwaitsProtectedDownload(DAddr addr, size_t size) const noexcept {
        return coherence_manager &&
               coherence_manager->AwaitsProtectedDownload(
                   Coherence::Manager::ProtectedDomain::Image, addr, size);
    }

    void WaitProtectedDownload(DAddr addr, size_t size) const noexcept {
        if (coherence_manager) {
            coherence_manager->WaitProtectedDownload(
                Coherence::Manager::ProtectedDomain::Image, addr, size);
        }
    }

    /// Commit asynchronous downloads
    void CommitAsyncFlushes();

    /// Pop asynchronous downloads
    void PopAsyncFlushes();

    [[nodiscard]] ImageId DmaImageId(const VideoCommon::IR::ImageCopy& copy_info,
                                     const VideoCommon::IR::ImageOperand& operand, bool is_upload);

    [[nodiscard]] bool DmaImageToImage(const VideoCommon::IR::ImageCopy& copy_info,
                                       const VideoCommon::IR::ImageOperand& src,
                                       const VideoCommon::IR::ImageOperand& dst);

    [[nodiscard]] VideoCore::Surface::PixelFormat ImageFormat(ImageId image_id) const noexcept {
        return slot_images[image_id].info.format;
    }

    [[nodiscard]] std::pair<Image*, BufferImageCopy> DmaBufferImageCopy(
        const VideoCommon::IR::ImageCopy& copy_info,
        const VideoCommon::IR::BufferOperand& buffer_operand,
        const VideoCommon::IR::ImageOperand& image_operand, ImageId image_id, bool modifies_image);

    void DownloadImageIntoBuffer(Image* image, BufferType buffer, size_t buffer_offset,
                                 std::span<const VideoCommon::BufferImageCopy> copies);

    /// Return true when a CPU region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(DAddr addr, size_t size);

    /// Return true when an image the guest reads back has GPU writes missing from guest memory
    [[nodiscard]] bool HasUnpublishedReadImage(DAddr addr, size_t size);

    /// Lock-free: false proves that no image the guest reads back has unpublished data here.
    /// Lock-free: false proves that no compute dispatch ever wrote an image in this memory
    [[nodiscard]] bool MayHaveComputeWrites(DAddr addr, size_t size) const noexcept {
        return coherence_manager ? coherence_manager->MayHaveComputeWrites(addr, size) : true;
    }

    /// Lock-free: changes when a dispatch writes an image page no dispatch wrote before
    [[nodiscard]] uint64_t ComputeWriteEpoch() const noexcept {
        return coherence_manager ? coherence_manager->ComputeWriteEpoch() : 0;
    }

    /// The images marked modified meanwhile are written by a compute dispatch
    void SetComputeBinding(bool binding) noexcept {
        binding_compute = binding;
    }

    [[nodiscard]] bool MayHaveUnpublishedReadImage(DAddr addr, size_t size) const noexcept {
        return unpublished_read_pages.Any(addr, size);
    }

    /// The guest accesses a page of an image it reads back. Returns whether that page must be
    /// downloaded now; afterwards asynchronous publications include it.
    [[nodiscard]] bool ObserveReadImages(DAddr addr, size_t size);

    [[nodiscard]] bool IsRescaling() const noexcept;

    [[nodiscard]] bool IsRescaling(const ImageViewBase& image_view) const noexcept;

    /// Create channel state.
    void CreateChannel(Tegra::Control::ChannelState& channel) final override;

    /// Prepare an image to be used
    void PrepareImage(ImageId image_id, bool is_modification, bool invalidate,
                      const SubresourceRange* write = nullptr, uint32_t width = 0);

    Common::RecursiveMutex mutex{"texture cache"};
    /// Set when a render target with PreemtiveDownload is unbound so the rasterizer
    /// can commit its readback copy promptly instead of waiting for the next guest fence.
    std::atomic<bool> has_pending_readback_commit{false};

private:
    /// Iterate over all page indices in a range
    template <typename Func>
    static void ForEachCPUPage(DAddr addr, size_t size, Func&& func) {
        static constexpr bool RETURNS_BOOL = std::is_same_v<std::invoke_result<Func, uint64_t>, bool>;
        const uint64_t page_end = (addr + size - 1) >> YUZU_PAGEBITS;
        for (uint64_t page = addr >> YUZU_PAGEBITS; page <= page_end; ++page) {
            if constexpr (RETURNS_BOOL) {
                if (func(page)) {
                    break;
                }
            } else {
                func(page);
            }
        }
    }

    template <typename Func>
    static void ForEachGPUPage(GPUVAddr addr, size_t size, Func&& func) {
        static constexpr bool RETURNS_BOOL = std::is_same_v<std::invoke_result<Func, uint64_t>, bool>;
        const uint64_t page_end = (addr + size - 1) >> YUZU_PAGEBITS;
        for (uint64_t page = addr >> YUZU_PAGEBITS; page <= page_end; ++page) {
            if constexpr (RETURNS_BOOL) {
                if (func(page)) {
                    break;
                }
            } else {
                func(page);
            }
        }
    }

    void OnGPUASRegister(size_t map_id) final override;

    void OnChannelErase(size_t storage_id) final override;

    /// Runs the Garbage Collector.
    uint64_t RunGarbageCollector(bool now = false);
    /// Evicts the images whose readback is done, and nothing else
    uint64_t FinishGCReadbacks(bool now = false);
    void InvalidateCollectedImages();

    void PrepareRenderTargets(bool is_clear, const VideoCommon::IR::ClearCommand* clear);

    /// Fills image_view_ids in the image views in indices
    template <bool has_blacklists, bool compute = false>
    void FillImageViews(DescriptorTable<TICEntry>& table,
                        std::span<ImageViewId> cached_image_view_ids,
                        std::span<ImageViewInOut> views);

    /// Find or create an image view in the guest descriptor table
    ImageViewId VisitImageView(DescriptorTable<TICEntry>& table,
                               std::span<ImageViewId> cached_image_view_ids, uint32_t index,
                               const TICEntry* snapshot = nullptr, bool revalidate_null = false);

    ImageViewId PrepareVisitedImageView(ImageViewId image_view_id);

    /// Find or create a framebuffer with the given render target parameters
    FramebufferId GetFramebufferId(const RenderTargets& key);

    /// Refresh the contents (pixel data) of an image
    void RefreshContents(Image& image, ImageId image_id);

    /// Uploads only what the dirty spans cover, and what was written back to guest memory since
    /// they were started. Returns false when the image needs a full upload.
    bool UploadPartialImageContents(Image& image, DirtySpanTracker dirty_spans,
                                    uint64_t readback_serial);

    /// The image is up to date with guest memory, or replaces it
    void ClearDirtySpans(ImageBase& image);

    /// Writes the downloaded contents of an image to guest memory
    void WriteBackImage(Tegra::MemoryManager& image_memory, const ImageBase& image,
                        std::span<const BufferImageCopy> copies, std::span<const uint8_t> memory);

    /// Writes what the GPU put in the image to guest memory, when it has not been yet: another
    /// image is about to take its place without a copy between them.
    void SaveContents(Image& image);

    /// Uploads a large image in 32 MiB chunks instead of one staging buffer of its size.
    bool UploadInChunks(Image& image);

    /// Uploads only the pages of a sparse image that have memory, and clears the others once.
    bool UploadSparseImage(Image& image, const DirtySpanTracker& dirty_spans,
                           uint64_t readback_serial);

    /// Clears sorted guest ranges. The plan must handle the layout of the image.
    void ClearSpans(Image& image, std::span<const DirtyByteSpan> spans);

    /// Uploads sorted guest ranges in chunks. The plan must handle the layout of the image.
    void UploadSpansInChunks(Image& image, std::span<const DirtyByteSpan> spans);

    /// Whether a new sparse image is worth memory for its tiles in use only
    bool WantsTiles(const ImageInfo& info, GPUVAddr gpu_addr) const;

    /// Gives memory to the tiles of the image that these sorted guest ranges touch. Returns true
    /// when some that lacked it can have it now: their contents must be uploaded again.
    [[nodiscard]] bool UpdateTiles(Image& image, std::span<const DirtyByteSpan> mapped);

    /// Whether UploadSparseImage handles the image
    bool CanUploadSparsePages(const Image& image) const;

    /// Whether a change of some of its pages can keep the image and upload only these pages
    bool CanKeepSparseImage(const Image& image) const;

    /// Calls func(address, size) for the device memory of an image: all of it at cpu_addr, unless
    /// its pages are apart or some have no memory
    template <typename Func>
    void ForEachMappedRange(Tegra::MemoryManager& memory, GPUVAddr gpu_addr, DAddr cpu_addr,
                            size_t size, Func&& func) const;

    /// Links a sparse image to the images that share the memory it has now. Returns false when it
    /// has to be joined with one of them, like a new image.
    [[nodiscard]] bool UpdateSparseOverlaps(ImageId image_id, Image& image,
                                            Tegra::MemoryManager& memory);

    /// For images that share memory but do not fit each other
    void LinkOverlap(ImageId lhs_id, ImageId rhs_id);
    void UnlinkOverlap(ImageId lhs_id, ImageId rhs_id);

    /// Adds the device memory of a sparse image to the page table
    void InsertSparseMaps(ImageId image_id, const Image& image, Tegra::MemoryManager& memory);
    void RemoveSparseMaps(ImageId image_id);

    /// The device memory that the sparse maps of an image cover
    [[nodiscard]] std::vector<std::pair<DAddr, uint64_t>> SparseMapRanges(ImageId image_id) const;

    /// Forces the next use of an image to find the memory it has now
    void MarkImageRemapped(ImageId image_id, Image& image,
                           boost::container::small_vector<ImageViewId, 16>& remapped_views);
    void ForgetRemappedViews(std::span<const ImageViewId> remapped_views);

    /// Upload data from guest to an image
    template <typename StagingBuffer>
    void UploadImageContents(Image& image, StagingBuffer& staging_buffer);

    /// Find or create an image view from a guest descriptor
    [[nodiscard]] ImageViewId FindImageView(const TICEntry& config);

    /// Create a new image view from a guest descriptor
    [[nodiscard]] ImageViewId CreateImageView(const TICEntry& config);

    /// Find or create an image from the given parameters
    [[nodiscard]] ImageId FindOrInsertImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                            RelaxedOptions options = RelaxedOptions{},
                                            bool discard_contents = false);

    /// Find an image from the given parameters
    [[nodiscard]] ImageId FindImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                    RelaxedOptions options);

    /// Create an image from the given parameters
    [[nodiscard]] ImageId InsertImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                      RelaxedOptions options, bool discard_contents = false);

    /// Create a new image and join perfectly matching existing images
    /// Remove joined images from the cache
    [[nodiscard]] ImageId JoinImages(const ImageInfo& info, GPUVAddr gpu_addr, DAddr cpu_addr,
                                     bool discard_contents);

    [[nodiscard]] ImageId FindDMAImage(const ImageInfo& info, GPUVAddr gpu_addr);

    /// Return a blit image pair from the given guest blit parameters
    [[nodiscard]] std::optional<BlitImages> GetBlitImages(
        const VideoCommon::IR::BlitSurface& dst, const VideoCommon::IR::BlitSurface& src,
        const VideoCommon::IR::BlitConfig& copy);

    /// Find or create a sampler from a guest descriptor sampler
    [[nodiscard]] SamplerId FindSampler(const TSCEntry& config);

    /// Find or create an image view for the given color buffer index
    [[nodiscard]] ImageViewId FindColorBuffer(size_t index,
                                              const VideoCommon::IR::ClearCommand* clear = nullptr);

    /// Find or create an image view for the depth buffer
    [[nodiscard]] ImageViewId FindDepthBuffer(const VideoCommon::IR::ClearCommand* clear = nullptr);

    /// Find or create a view for a render target with the given image parameters
    [[nodiscard]] ImageViewId FindRenderTargetView(const ImageInfo& info, GPUVAddr gpu_addr,
                                                   bool discard_contents = false,
                                                   uint32_t base_layer = 0);

    [[nodiscard]] bool CanDiscardOnClear(const ImageInfo& info, bool is_color, size_t index,
                                         const VideoCommon::IR::ClearCommand* clear);

    /// Iterates over all the images in a region calling func
    template <typename Func>
    void ForEachImageInRegion(DAddr cpu_addr, size_t size, Func&& func);

    template <typename Func>
    void ForEachImageInRegionGPU(size_t as_id, GPUVAddr gpu_addr, size_t size, Func&& func);

    template <typename Func>
    void ForEachSparseImageInRegion(size_t as_id, GPUVAddr gpu_addr, size_t size, Func&& func);

    template <typename Func>
    void ForEachImageInPageTable(TextureCacheGPUMap& page_table, GPUVAddr gpu_addr, size_t size,
                                 Func& func);

    /// The last modified image of a list that has one at least
    [[nodiscard]] ImageId NewestImage(std::span<const ImageId> image_ids) const;

    /// Iterates over all the images in a region calling func
    template <typename Func>
    void ForEachSparseSegment(ImageBase& image, Func&& func);

    /// Find or create an image view in the given image with the passed parameters
    [[nodiscard]] ImageViewId FindOrEmplaceImageView(ImageId image_id, const ImageViewInfo& info);

    /// Moves an image to storage with the full view format list. Its views keep their ids
    void AllowAllViewFormats(ImageId image_id);

    void PrepareTargetViewFormats();

    /// Register image in the page table
    void RegisterImage(ImageId image);

    /// Unregister image from the page table
    void UnregisterImage(ImageId image);

    /// Track CPU reads and writes for image
    void TrackImage(ImageBase& image, ImageId image_id);

    /// Stop tracking CPU reads and writes for image
    void UntrackImage(ImageBase& image, ImageId image_id);

    /// Delete image from the cache
    void DeleteImage(ImageId image, bool immediate_delete = false,
                     std::vector<ImageViewId>* deferred_views = nullptr,
                     bool defer_descriptor_invalidation = false);

    void InvalidateImageTables();

    /// Remove image views references from the cache
    void LogChangedViews(std::span<const ImageViewId> views);
    void RemoveImageViewReferences(std::span<const ImageViewId> removed_views);

    ImageViewDescriptorIndex<ImageViewId, TICEntry> image_view_descriptors;

    /// Remove framebuffers using the given image views from the cache
    void RemoveFramebuffers(std::span<const ImageViewId> removed_views);

    /// True when preparing another image can copy from this one
    [[nodiscard]] bool HasAliasReaders(const ImageBase& image) const;
    void InvalidateAliasPublications(ImageBase& image);
    /// Mark an image as modified from the GPU
    void SetImageModificationTick(ImageBase& image, uint64_t tick, bool is_bound_rt = false,
                                  const SubresourceRange* write = nullptr, uint32_t width = 0);
    void MarkModification(ImageBase& image, ImageId image_id, const SubresourceRange* write = nullptr,
                          uint32_t width = 0);
    /// Note that the submission being recorded fills the image. Call it after the commands:
    /// recording them can submit what came before, to get memory for them.
    void MarkHostContents(ImageBase& image);
    /// Queue a preemptive readback once per batch for CPU-observed images.
    void QueuePreemptiveDownload(ImageBase& image, ImageId image_id);
    void QueueDownload(ImageBase& image, ImageId image_id);
    void AwaitReadback(ImageBase& image, ImageId image_id, const SubresourceRange* write = nullptr);
    void MarkUnpublishedRead(ImageBase& image);
    void RefreshUnpublishedRead(DAddr addr, size_t size);
    void UpdateNativeReadTracking(ImageBase& image, ImageId image_id);
    void NotifyNativeImageModification(ImageBase& image, ImageId image_id);

    /// Synchronize image aliases, copying data if needed
    void SynchronizeAliases(ImageId image_id);
    uint64_t alias_sync_count = 0;

    /// Syncs, now, the aliases of the bound targets that draws sampled after them.
    void SyncEagerAliases();

    /// Bring newer 1x depth contents into an MSAA depth image mapped on the same memory
    void SynchronizeMsaaDepthAliases(ImageId image_id);

    /// Records the first frame in which the image of the view is drawn to
    void MarkRenderTarget(ImageViewId view_id);

    /// Prepare an image view to be used
    void PrepareImageView(ImageViewId image_view_id, bool is_modification, bool invalidate);

    /// Execute copies from one image to the other, even if they are incompatible
    void CopyImage(ImageId dst_id, ImageId src_id, std::vector<ImageCopy> copies);

    /// Scale copy regions to the host size when the source image is rescaled
    void ScaleImageCopies(const ImageBase& dst, const ImageBase& src,
                          std::vector<ImageCopy>& copies) const;

    /// Bind an image view as render target, downloading resources preemtively if needed
    void BindRenderTarget(ImageViewId* old_id, ImageViewId new_id);

    /// Create a render target from a given image and image view parameters
    [[nodiscard]] std::pair<FramebufferId, ImageViewId> RenderTargetFromImage(
        ImageId, const ImageViewInfo& view_info);

    /// Returns true if the current clear parameters clear the whole image of a given image view
    [[nodiscard]] bool IsFullClear(ImageViewId id, bool is_color, size_t index,
                                   const VideoCommon::IR::ClearCommand* clear);

    [[nodiscard]] std::pair<uint32_t, uint32_t> PrepareDmaImage(ImageId dst_id, GPUVAddr base_addr,
                                                      bool mark_as_modified);

    bool ImageCanRescale(ImageBase& image);
    void InvalidateScale(Image& image);
    bool ScaleUp(Image& image);
    bool ScaleDown(Image& image);
    void KeepNativeIfLevelIsMissing(ImageId image_id, int32_t level);
    void ResyncMissingLevels(const Image& image);
    uint64_t GetScaledImageSizeBytes(const ImageBase& image);

    /// Images under one unsafe write
    struct UnsafeWriteImages {
        /// Their queued downloads hold older bytes than the write, GPU-modified or not
        boost::container::small_vector<ImageId, 16> overwritten;
        /// GPU-current images whose bytes outside the write must reach guest memory first
        boost::container::small_vector<ImageId, 4> publish;
    };
    void CollectUnsafeWriteImages(DAddr begin, size_t size, ImageId exclude_id, bool dense_write,
                                  UnsafeWriteImages& images);
    void ApplyUnsafeWrite(const UnsafeWriteImages& images);

    void MarkImageCpuModified(ImageId image_id, Image& image, bool keep_tracked = false);

    void QueueAsyncDecode(Image& image, ImageId image_id);
    void CancelAsyncDecode(ImageId image_id);
    void TickAsyncDecode();
    bool QueueGCReadback(ImageId id);
    /// Images the GPU wrote later cover all the guest memory of the image
    [[nodiscard]] bool IsCoveredByNewerWrites(ImageId id, const ImageBase& image);
    uint64_t PollGCReadbacks(bool now);
    [[nodiscard]] uint64_t ImageBaseBytes(const ImageBase& image) noexcept;
    /// With the scaled copy
    [[nodiscard]] uint64_t ImageTrackedBytes(const ImageBase& image) noexcept;
    void CancelPendingDownloads(ImageId id);
    /// CancelPendingDownloads for several images, in one walk of the queued downloads
    void CancelPendingDownloads(std::span<const ImageId> ids);
    void CancelGCReadback(ImageId id);

    /// Id of the address space an image was created in, or nullopt if it is gone
    std::optional<size_t> ImageAddressSpace(const ImageBase& image) const;

    /// Memory manager of the address space an image was created in, or null if it is gone
    Tegra::MemoryManager* ImageGpuMemory(const ImageBase& image) const;

    Runtime& runtime;

    Tegra::MaxwellDeviceMemoryManager& device_memory;
    std::deque<TextureCacheGPUMap> gpu_page_table_storage;

    /// The framebuffer GetFramebuffer last returned, and for which targets.
    FramebufferId last_framebuffer_id{};
    RenderTargets last_framebuffer_key{};
    RenderTargets render_targets;

    /// Targets already marked written at last_rt_written_tick for last_rt_written_framebuffer.
    uint64_t last_rt_written_tick{};
    FramebufferId last_rt_written_framebuffer{};
    uint32_t last_rt_written_color_mask{};
    bool last_rt_written_depth{};
    AttachmentDependencies<ImageViewId, NUM_RT + 1> attachment_dependencies;

    void MarkRenderTargetsModifiedSlow();

    /// Records that every render target was just marked as MarkRenderTargetsModified does
    void NoteRenderTargetsMarked() noexcept
    {
        rt_mark = RenderTargetMark{
            .targets_generation = render_targets_generation,
            .modification_tick = modification_tick,
            .frame_tick = frame_tick,
            .readback_tick = RenderTargetMarkReadbackTick(),
            .gpu_modified_clears = gpu_modified_clears,
        };
    }

    [[nodiscard]] uint64_t RenderTargetMarkReadbackTick() noexcept
    {
        if constexpr (requires { runtime.ReadbackTickSource(); })
        {
            // The same tick CurrentTick() returns, without a call on every draw
            if (!readback_tick_source) [[unlikely]]
            {
                readback_tick_source = runtime.ReadbackTickSource();
            }
            return readback_tick_source->load(std::memory_order_acquire);
        }
        else if constexpr (requires { runtime.CurrentTick(); })
        {
            return runtime.CurrentTick();
        }
        else
        {
            return 0;
        }
    }


    std::unordered_map<RenderTargets, FramebufferId> framebuffers;
    std::unordered_map<ImageViewId, boost::container::small_vector<RenderTargets, 4>> view_framebuffers;

    TextureCacheCPUMap page_table;
    SparseViews sparse_views;
    struct SparseChange {
        ImageId image_id;
        size_t as_id;
        GPUVAddr gpu_addr;
        size_t size;
    };
    /// Between UnmapGPUMemory and UpdateSparseImages
    std::vector<SparseChange> sparse_changes;

    DAddr virtual_invalid_space{};

    bool has_deleted_images = false;
    bool has_new_render_targets = false;
    bool is_rescaling = false;

    /// Pass in which each descriptor index was last visited by FillImageViews, and its view
    std::vector<uint32_t> visited_pass;
    std::vector<ImageViewId> visited_view_ids;
    uint32_t current_visit_pass = 0;
    uint64_t total_used_memory = 0;
    uint64_t dimensions_memory = 0;
    MemoryTrim memory_trim;
    /// RAM the system lacks, counted as used when the driver does not report the usage
    uint64_t system_shortage = 0;
    MemoryBudget memory_levels;

    bool PublishObservedReadback(const ImageBase& image, std::span<const BufferImageCopy> copies,
                                 std::span<const uint8_t> memory, uint64_t observation_serial,
                                 Tegra::MemoryManager* publication_memory = nullptr);
    void MarkReadbackSynchronized(Image& image);
    ReadbackPageTracker readback_pages;
    // Pages that may hold an image the guest reads back with GPU writes not published yet.
    // Set on the GPU thread before a later fence can signal, cleared after publication.
    AtomicPageBits<34, 12> unpublished_read_pages;

    struct PendingDownload {
        size_t async_buffer_id;
        Common::SlotId object_id;
        uint64_t observation_serial{};
        bool observed_partial{};
        size_t observed_address_space{};
        // Staging bytes reserved at commit; the image slot may be reused before the pop.
        size_t staging_bytes{};
        // The image was deleted after its copy was recorded; skip publication.
        bool discarded{};
        // Modification and GPU write ticks of the contents the copy records.
        uint64_t modification_tick{};
        uint64_t gpu_write_tick{};
    };
    /// Whether a CPU read of these downloads before their publication waits for it
    bool DownloadsProtected(std::span<const PendingDownload> downloads);
    void ProtectCommittedDownloads();
    void ReleaseDownloadProtection();
    bool TryDownloadObservedImage(Image& image, AsyncBuffer& map, PendingDownload& download);

    // Keeps, across a writeback of an image, the guest bytes of overlapping images that the
    // GPU wrote after it: an older alias must not overwrite them.
    class NewerOverlapGuard {
    public:
        NewerOverlapGuard(TextureCache& cache, ImageId id, const ImageBase& image, uint64_t write_tick);
        ~NewerOverlapGuard();

        /// Newer GPU writes cover the whole image: publishing it would change no byte
        [[nodiscard]] bool Covered() const noexcept {
            return covered;
        }

    private:
        TextureCache& cache;
        bool covered{};
        boost::container::small_vector<std::pair<DAddr, std::vector<uint8_t>>, 2> saved;
    };

    /// The stores dropped by FillImageViews are logged once
    bool reported_merged_store{};

    Common::SlotVector<Image> slot_images;
    Common::SlotVector<ImageMapView> slot_map_views;
    Common::SlotVector<ImageView> slot_image_views;
    Common::SlotVector<ImageAlloc> slot_image_allocs;
    Common::SlotVector<Sampler> slot_samplers;
    Common::SlotVector<Framebuffer> slot_framebuffers;

    std::vector<PendingDownload> uncommitted_downloads;
    std::vector<ImageId> images_awaiting_readback;
    ReadbackBudget readback_budget;
    std::deque<std::vector<PendingDownload>> committed_downloads;
    // Per committed download list: the pages kept unreadable (or tracked for store ordering)
    // until publication, or whether the CPU may read them before it
    std::deque<boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>> pending_protected_ranges;
    // Coalesced 4 KiB page runs whose read_cached_counts were incremented on commit.
    std::deque<boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>> pending_read_cached_ranges;
    std::atomic<uint32_t> full_read_cached_batches{0};
    std::deque<bool> pending_unprotected_downloads;
    size_t unprotected_downloads = 0;
    /// Committed downloads above this size keep the fence waiting, as the buffer cache does
    static constexpr uint64_t MAX_PROTECTED_DOWNLOAD_BYTES = 1_MiB;
    /// Images compute dispatches wrote, tracked in Coherence::Manager
    bool binding_compute{};
    std::deque<std::vector<AsyncBuffer>> async_buffers;
    std::deque<AsyncBuffer> async_buffers_death_ring;

    struct LRUItemParams {
        using ObjectType = ImageId;
        using TickType = uint64_t;
    };
    Common::LeastRecentlyUsedCache<LRUItemParams, 2> lru_cache;

    static constexpr size_t TICKS_TO_DESTROY = 8;
    TimelineDestructionQueue<Image, TICKS_TO_DESTROY> sentenced_images;
    TimelineDestructionQueue<ImageView, TICKS_TO_DESTROY> sentenced_image_view;
    TimelineDestructionQueue<Framebuffer, TICKS_TO_DESTROY> sentenced_framebuffers;
    CpuReadTextures* cpu_read_textures = nullptr;
    Coherence::Manager* coherence_manager = nullptr;
    Coherence::ManagerMode coherence_mode = Coherence::ManagerMode::Off;

    std::unordered_map<GPUVAddr, ImageAllocId> image_allocs_table;

    Common::ScratchBuffer<uint8_t> swizzle_data_buffer;
    Common::ScratchBuffer<uint8_t> unswizzle_data_buffer;
    // Large, one-off texture conversions must not pin their scratch capacity for the
    // rest of a session. These counters are updated at the frame boundary, where
    // no temporary GpuGuestMemory span can still refer to either buffer.
    uint32_t swizzle_scratch_small_frames = 0;
    uint32_t unswizzle_scratch_small_frames = 0;
    size_t peak_swizzle_scratch_bytes = 0;
    size_t peak_unswizzle_scratch_bytes = 0;

    uint64_t modification_tick = 0;
    uint64_t frame_tick = 0;

    void TrackGraphicsDescriptorTables(GPUVAddr tic_addr, uint32_t tic_limit, GPUVAddr tsc_addr,
                                       uint32_t tsc_limit);
    void UntrackGraphicsDescriptorTables();
    void ClearGraphicsDescriptorCleanBits() noexcept {
        for (size_t c : active_channel_ids) {
            TextureCacheChannelInfo& channel_info = channel_storage[c];
            channel_info.graphics_image_table.InvalidateClean();
            channel_info.graphics_sampler_table.InvalidateClean();
        }
    }
    [[nodiscard]] bool CanUseGraphicsDescriptorCache() const noexcept {
        return tables_tracked && tracked_channel == channel_state;
    }
    void PrepareImageViewForSample(ImageViewId image_view_id) {
        const ImageViewBase& image_view = slot_image_views[image_view_id];
        if (image_view.IsBuffer()) {
            return;
        }
        const ImageId image_id = image_view.image_id;
        const Image& image = slot_images[image_id];
        if (image.last_eager_use_frame == frame_tick && !image.aliases_dirty &&
            False(image.flags & ImageFlagBits::CpuModified) &&
            (image.info.num_samples == 1 || image.overlapping_images.empty())) [[likely]] {
            return;
        }
        PrepareImage(image_id, false, false);
    }
    [[nodiscard]] bool OverlapsDescriptorTables(DAddr addr, size_t size) const noexcept;
    [[nodiscard]] bool OverlapsDescriptorTablesGPU(GPUVAddr gpu_addr, size_t size) const noexcept;
    /// Brings a table up to date with its guest descriptors, and prepares its images for sampling
    void PrepareRuntimeTable(RuntimeTableState& state, DescriptorTable<TICEntry>& tic_table,
                             DescriptorTable<TSCEntry>& tsc_table,
                             std::span<ImageViewId> cached_view_ids, GPUVAddr tic_addr,
                             GPUVAddr tsc_addr, size_t image_count, size_t sampler_count,
                             bool tracked, bool targets_dirty);
    void ResolveRuntimeTable(RuntimeTableState& state, DescriptorTable<TICEntry>& tic_table,
                             std::span<ImageViewId> cached_view_ids, bool revalidate_null);
    /// Returns false when an image was deleted before all stale entries were resolved
    bool ResolveStaleRuntimeEntries(RuntimeTableState& state,
                                    DescriptorTable<TICEntry>& tic_table,
                                    std::span<ImageViewId> cached_view_ids);
    /// Finds the entries of the views removed since the last call. Returns false when the log of
    /// removed views no longer goes back that far.
    bool FindRemovedRuntimeEntries(RuntimeTableState& state);
    void SetRuntimeEntry(RuntimeTableState& state, uint32_t index, ImageViewId view_id);
    void PrepareRuntimeImages(RuntimeTableState& state, bool targets_dirty);
    void LogCpuModifiedImage(ImageId image_id);
    /// Has to be called each time an image gets newer aliases, for the tables that hold it
    void LogDirtyAlias(ImageId image_id);
    /// Same, when the image is not known: the tables will look at all of their images
    void ForgetDirtyAliases();
    void TrackRuntimeDescriptorTables(GPUVAddr tic_addr, size_t tic_count, GPUVAddr tsc_addr,
                                      size_t tsc_count, uint64_t mapping_generation);
    void UntrackRuntimeDescriptorTables();
    [[nodiscard]] bool OverlapsRuntimeDescriptorTables(DAddr addr, size_t size) const noexcept;
    [[nodiscard]] bool OverlapsRuntimeDescriptorTablesGPU(GPUVAddr gpu_addr,
                                                          size_t size) const noexcept;

    // The descriptor table pages are counted as cached so that writes to them reach WriteMemory
    Bindings::Signal view_binding_signal;
    Bindings::Signal view_content_signal;
    uint64_t runtime_table_epoch = 1;
    uint64_t cpu_modified_epoch = 1;
    uint64_t image_structure_epoch = 1;
    uint64_t alias_dirty_epoch = 1;
    uint64_t image_view_epoch = 1;
    /// Chooses how often the images of the runtime tables are marked used
    void UpdateRuntimeTableTouchFrames() noexcept;

    // Frames in which every image of a runtime table is marked used once
    uint64_t runtime_touch_frames = RUNTIME_TABLE_IDLE_TOUCH_FRAMES;
    // The garbage collector needs this pace until that frame
    uint64_t runtime_touch_until = 0;
    RuntimeTableState graphics_runtime_table;
    RuntimeTableState compute_runtime_table;
    // Images the CPU modified, one per value of cpu_modified_epoch from cpu_modified_first on
    std::vector<ImageId> cpu_modified_images;
    uint64_t cpu_modified_first = 1;
    // Images with newer aliases, in the order they got them, without the first ones when the log was
    // emptied
    std::vector<ImageId> dirty_aliases_log;
    uint64_t dirty_aliases_first{};
    std::vector<ImageId> dirty_aliases_scratch;
    // Changes when an image starts to overlap others with another sample count
    uint64_t msaa_overlap_epoch = 1;
    // Views removed since the start, without the first ones when the log was emptied
    std::vector<ImageViewId> removed_views_log;
    size_t removed_views_first{};
    std::vector<uint64_t> removed_views_scratch;
    const void* tracked_channel{};
    GPUVAddr tracked_tic_addr{};
    GPUVAddr tracked_tsc_addr{};
    uint32_t tracked_tic_limit{};
    uint32_t tracked_tsc_limit{};
    uint64_t clean_mapping_generation{};
    bool tables_tracked{};
    bool tables_checked{};
    const void* runtime_tracked_channel{};
    GPUVAddr runtime_tracked_tic_addr{};
    GPUVAddr runtime_tracked_tsc_addr{};
    size_t runtime_tracked_tic_count{};
    size_t runtime_tracked_tsc_count{};
    uint64_t runtime_tracked_mapping_generation{};
    bool runtime_tables_tracked{};
    bool defer_bound_rt_aliases{};
    /// Set while the images of a guest texture table are prepared
    bool preparing_runtime_table{};
    void DeferRuntimeAliases() noexcept {
        graphics_runtime_table.has_deferred_rt_aliases = true;
        compute_runtime_table.has_deferred_rt_aliases = true;
    }
    std::vector<std::pair<DAddr, size_t>> table_ranges;
    std::vector<std::pair<DAddr, size_t>> runtime_table_ranges;
    std::vector<ImageViewId> gc_removed_views;
    bool gc_descriptor_tables_dirty = false;
    struct GCReadback {
        ImageId id;
        uint64_t modification_tick;
        uint64_t last_use_tick;
        uint64_t tick;
        size_t address_space;
        size_t storage_index;
        AsyncBuffer map;
    };
    static constexpr size_t GC_READBACK_LIMIT = 64_MiB;
    /// A larger image is written back alone
    static constexpr size_t GC_WRITE_BACK_PER_FRAME = 8_MiB;
    std::deque<GCReadback> gc_readbacks;
    std::unordered_set<ImageId> gc_readback_ids;
    size_t gc_readback_bytes{};

    Common::ThreadWorker texture_decode_worker{1, "TextureDecoder"};
    std::vector<std::shared_ptr<AsyncDecodeContext>> async_decodes;

    // Join caching
    boost::container::small_vector<ImageId, 4> join_overlap_ids;
    std::unordered_set<ImageId> join_overlaps_found;
    /// Addresses of the images read in a way that those with tiles do not allow
    std::unordered_set<GPUVAddr> images_without_tiles;
    boost::container::small_vector<ImageId, 4> join_left_aliased_ids;
    boost::container::small_vector<ImageId, 4> join_right_aliased_ids;
    std::unordered_set<ImageId> join_ignore_textures;
    boost::container::small_vector<ImageId, 4> join_bad_overlap_ids;
    struct JoinCopy {
        bool is_alias;
        ImageId id;
    };
    boost::container::small_vector<JoinCopy, 4> join_copies_to_do;
    std::unordered_map<ImageId, size_t> join_alias_indices;

    // Render target marking for draws that keep their bindings. Kept last: members read on every
    // draw stay where they were.
    /// Raised each time the render targets are looked up again from the guest registers
    uint64_t render_targets_generation = 1;

    /// Raised when an image stops being GPU-modified
    uint64_t gpu_modified_clears = 0;

    const std::atomic<uint64_t>* readback_tick_source = nullptr;

    /// The state MarkRenderTargetsModified last marked the render targets under. Only a lookup
    /// changes which images they are, and one deleted only leaves its slot empty.
    struct RenderTargetMark {
        uint64_t targets_generation{};
        uint64_t modification_tick = ~uint64_t{0};
        uint64_t frame_tick{};
        uint64_t readback_tick{};
        uint64_t gpu_modified_clears{};
    };
    RenderTargetMark rt_mark{};

    MemoryUsageAccount* memory_usage = nullptr;
    uint64_t tracked_texture_bytes = 0;
    EvictionReuploadCounter eviction_reuploads{};
};

} // namespace VideoCommon
