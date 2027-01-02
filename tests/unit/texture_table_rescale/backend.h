// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// A backend without a GPU for the production texture cache. Images keep the two storages the
// Vulkan and Metal ones switch between when they are rescaled, and views remember theirs.

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "common/asserts.h"

// Release builds index slots unchecked. Report the first bad index instead of reading through it.
[[noreturn]] inline void FailDebugAssert(const char* condition, const char* file, int line) {
    std::fprintf(stderr, "FAIL: %s (%s:%d)\n", condition, file, line);
    std::fflush(stderr);
    std::_Exit(1);
}
#undef DEBUG_ASSERT
#define DEBUG_ASSERT(condition)                                                                    \
    ((condition) ? static_cast<void>(0) : FailDebugAssert(#condition, __FILE__, __LINE__))

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/texture_cache/texture_cache.h"
#include "yuzu_video_core/texture_cache/tile_changes.h"

namespace TestBackend {

using VideoCommon::ImageFlagBits;

struct AsyncBuffer {
    std::span<uint8_t> mapped_span;
    size_t offset{};
};

struct Image;

/// A GPU that only runs the commands on images with tiles once they are submitted, and changes the
/// memory of the tiles between two submissions
struct TileGpu {
    /// What a page holds before it is written, and once it is free
    static constexpr uint8_t GARBAGE = 0xEE;
    static constexpr uint64_t SUBMISSIONS_IN_FLIGHT = 3;

    struct Storage {
        /// Page of each tile, or NO_PAGE. As the GPU sees it.
        std::vector<uint32_t> pages;
    };
    static constexpr uint32_t NO_PAGE = ~0U;

    std::deque<std::vector<uint8_t>> pages;
    std::vector<uint32_t> free_pages;
    size_t pages_in_use{};
    VideoCommon::TileChanges<Storage*, uint32_t> changes;
    /// Run before the others
    std::vector<std::function<void()>> uploads;
    std::vector<std::function<void()>> commands;
    /// The host has no memory for so many of the next tiles
    uint32_t missing_pages{};

    /// NO_PAGE when there is no memory
    uint32_t Allocate(uint32_t size) {
        if (missing_pages != 0) {
            --missing_pages;
            return NO_PAGE;
        }
        ++pages_in_use;
        if (free_pages.empty()) {
            pages.emplace_back(size, GARBAGE);
            return static_cast<uint32_t>(pages.size() - 1);
        }
        const uint32_t page = free_pages.back();
        free_pages.pop_back();
        return page;
    }

    void Submit(uint64_t tick) {
        for (const VideoCommon::TileChanges<Storage*, uint32_t>::Change& change :
             changes.Take(tick)) {
            uint32_t& page = change.image->pages[change.index];
            if ((page == NO_PAGE) != change.is_mapped) {
                std::fprintf(stderr, "FAIL: a tile is mapped or unmapped twice\n");
                std::_Exit(1);
            }
            page = change.is_mapped ? change.memory : NO_PAGE;
        }
        for (const std::function<void()>& command : std::exchange(uploads, {})) {
            command();
        }
        for (const std::function<void()>& command : std::exchange(commands, {})) {
            command();
        }
        changes.Reclaim([tick](uint64_t used) { return used + SUBMISSIONS_IN_FLIGHT <= tick; },
                        [this](uint32_t page) {
                            std::ranges::fill(pages[page], GARBAGE);
                            free_pages.push_back(page);
                            --pages_in_use;
                        });
    }
};

struct Runtime {
    TileGpu tile_gpu;
    std::vector<uint8_t> staging;
    /// Kept until the end: the cache reads them back several frames later
    std::deque<std::vector<uint8_t>> deferred_staging;
    /// The staging pools can hand out a free buffer of the next size
    size_t deferred_scale{1};
    /// Handed out and not given back
    size_t deferred_bytes{};
    uint64_t submission{1};
    uint32_t max_image_dimension{16384};
    uint64_t device_local_memory{0};
    uint64_t device_memory_usage{0};
    bool reports_memory_usage{false};
    uint64_t system_memory_shortage{0};

    uint64_t GetDeviceLocalMemory() const {
        return device_local_memory;
    }
    uint64_t GetDeviceMemoryUsage() const {
        return device_memory_usage;
    }
    uint64_t SystemMemoryShortage() const {
        return system_memory_shortage;
    }
    bool CanReportMemoryUsage() const {
        return reports_memory_usage;
    }
    void TickFrame() {}
    void Finish() {
        tile_gpu.Submit(submission);
        ++submission;
        ++finishes;
    }
    void FinishMidDraw() {
        Finish();
    }
    uint32_t finishes{};
    uint64_t CurrentTick() const {
        return submission;
    }
    bool IsFree(uint64_t tick) const {
        return tick < submission;
    }
    void Wait(uint64_t tick) {
        submission = std::max(submission, tick + 1);
    }
    void Flush() {
        tile_gpu.Submit(submission);
        ++submission;
    }
    /// The staging pools submit what is recorded when they run out of memory
    bool out_of_staging{};
    void TakeStaging() {
        if (out_of_staging) {
            Finish();
        }
    }
    AsyncBuffer UploadStagingBuffer(size_t size) {
        TakeStaging();
        staging.resize(size);
        return {staging};
    }
    AsyncBuffer ZeroStagingBuffer(size_t size) {
        staging.assign(size, 0);
        return {staging};
    }
    AsyncBuffer DownloadStagingBuffer(size_t size, bool deferred = false) {
        if (deferred) {
            deferred_bytes += std::bit_ceil(size) * deferred_scale;
            return {deferred_staging.emplace_back(std::bit_ceil(size) * deferred_scale)};
        }
        staging.resize(size);
        return {staging};
    }
    void FreeDeferredStagingBuffer(AsyncBuffer& buffer) {
        deferred_bytes -= buffer.mapped_span.size();
    }
    void InsertUploadMemoryBarrier() {}
    void TransitionImageLayout(Image&) {}
    bool CanAccelerateImageUpload(const Image&) {
        return true;
    }
    void AccelerateImageUpload(Image&, const AsyncBuffer&,
                               std::span<const VideoCommon::SwizzleParameters>) {}
    uint32_t MaxImageDimension() const {
        return max_image_dimension;
    }
    bool HasBrokenTextureViewFormats() const {
        return false;
    }
    bool HasNativeBgr() const {
        return true;
    }
    bool limits_view_formats{};
    bool LimitsViewFormats() const {
        return limits_view_formats;
    }
    bool CanView(const VideoCommon::ImageInfo& info,
                 VideoCore::Surface::PixelFormat view_format) const {
        DEBUG_ASSERT(info.format != VideoCore::Surface::PixelFormat::Invalid);
        return !limits_view_formats || info.all_view_formats || info.format == view_format;
    }
    bool CanUploadMSAA(const Image&) const {
        return true;
    }
    bool converts_depth_by_drawing{};
    bool ShouldReinterpret(Image&, Image&) const {
        return !converts_depth_by_drawing;
    }
    void ReinterpretImage(Image&, Image&, std::span<const VideoCommon::ImageCopy>) {}
    // Metal copies some images through a staging buffer
    uint32_t copies{};
    void CopyImage(Image&, Image&, std::span<const VideoCommon::ImageCopy>) {
        TakeStaging();
        ++copies;
    }
    void CopyImageMSAA(Image&, Image&, std::span<const VideoCommon::ImageCopy>) {}
    uint32_t depth_alias_copies{};
    bool CopyDepthToMSAAAlias(Image&, Image&) {
        ++depth_alias_copies;
        return true;
    }
    template <typename Framebuffer, typename ImageView>
    void ConvertImage(Framebuffer*, ImageView&, ImageView&) {}
    /// Render passes ended so far
    uint64_t passes{};
    std::optional<uint64_t> read_barrier;
    void BarrierFeedbackLoop() {
        ++passes;
    }
    template <typename Framebuffer, typename ImageView>
    void BlitImage(Framebuffer*, ImageView& dst, ImageView& src, const VideoCommon::Region2D&,
                   const VideoCommon::Region2D&, VideoCommon::IR::BlitFilter,
                   VideoCommon::IR::BlitOperation) {
        blit_source = src.image_id;
        blit_views_current = src.IsCurrent() && dst.IsCurrent();
    }
    bool blit_views_current{};
    VideoCommon::ImageId blit_source{};
    uint64_t AttachmentBarrierTick() const {
        return passes;
    }
    void DeferReadBarrier() {
        read_barrier = passes;
    }
    bool IsReadBarrierPending() const {
        return read_barrier == passes;
    }
};

struct Image : VideoCommon::ImageBase {
    Image(Runtime& runtime_, const VideoCommon::ImageInfo& info_, GPUVAddr gpu_addr_,
          DAddr cpu_addr_, bool with_tiles)
        : ImageBase(info_, gpu_addr_, cpu_addr_), runtime{&runtime_} {
        if (with_tiles && tile_layout) {
            tiles.emplace(info, *tile_layout);
            storage = std::make_unique<TileGpu::Storage>();
            storage->pages.resize(tiles->Count(), TileGpu::NO_PAGE);
            pages.resize(tiles->Count(), TileGpu::NO_PAGE);
            texels.clear();
        }
    }
    Image(Image&&) = default;
    Image& operator=(Image&&) = default;
    ~Image() {
        if (storage) {
            std::erase(pages, TileGpu::NO_PAGE);
            runtime->tile_gpu.changes.Forget(storage.get(), pages, runtime->submission);
            // The GPU can still use it
            runtime->tile_gpu.commands.push_back([kept = std::shared_ptr(std::move(storage))] {});
        }
    }
    explicit Image(const VideoCommon::NullImageParams& params) : ImageBase(params) {}

    /// Rows of the last upload, and the end of the lowest one
    static inline uint32_t uploaded_rows{};
    static inline uint32_t last_uploaded_row{};
    /// Texels between the rows of the last upload
    static inline uint32_t uploaded_row_length{};

    bool IsRescaled() const {
        return True(flags & ImageFlagBits::Rescaled);
    }
    bool ScaleUp() {
        if (!videoSettings.resolution_info.active || IsRescaled()) {
            return false;
        }
        flags |= ImageFlagBits::Rescaled;
        has_scaled = true;
        return true;
    }
    bool ScaleDown() {
        if (!videoSettings.resolution_info.active || !IsRescaled()) {
            return false;
        }
        flags &= ~ImageFlagBits::Rescaled;
        return true;
    }
    /// Changes each time the image gets new storage
    uint32_t storage_version{};
    static inline uint32_t replaced_storages{};
    Image AllowAllViewFormats() {
        ++storage_version;
        ++replaced_storages;
        info.all_view_formats = true;
        return Image{VideoCommon::NullImageParams{}};
    }

    /// Bytes of the first level, only kept when `keeps_texels` is set before the image is created
    static inline bool keeps_texels{};
    /// What the tiles of the host look like, if it has any
    static inline std::optional<VideoCommon::TileLayout> tile_layout{};

    VideoCommon::Extent3D BlockSize() const {
        return {VideoCore::Surface::DefaultBlockWidth(info.format),
                VideoCore::Surface::DefaultBlockHeight(info.format), 1};
    }
    size_t RowBytes() const {
        return size_t{info.size.width} / BlockSize().width *
               VideoCore::Surface::BytesPerBlock(info.format);
    }
    size_t LevelBytes() const {
        return RowBytes() * (info.size.height / BlockSize().height) * info.size.depth;
    }

    Runtime* runtime{};
    std::vector<uint8_t> texels = std::vector<uint8_t>(keeps_texels ? LevelBytes() : 0, 0xFF);
    std::unique_ptr<TileGpu::Storage> storage;
    /// Pages of the tiles, as the cache sees them
    std::vector<uint32_t> pages;

    /// Memory of a block of the first level in a tile, or null
    static uint8_t* FindBlock(TileGpu& gpu, const TileGpu::Storage& storage,
                              const VideoCommon::ImageInfo& info,
                              const VideoCommon::TileLayout& layout, uint32_t x, uint32_t y,
                              uint32_t z) {
        const uint32_t block_width = VideoCore::Surface::DefaultBlockWidth(info.format);
        const uint32_t block_height = VideoCore::Surface::DefaultBlockHeight(info.format);
        const uint32_t width = layout.tile.width / block_width;
        const uint32_t height = layout.tile.height / block_height;
        const uint32_t depth = layout.tile.depth;
        const uint32_t tiles_x = (info.size.width + layout.tile.width - 1) / layout.tile.width;
        const uint32_t tiles_y = (info.size.height + layout.tile.height - 1) / layout.tile.height;
        const uint32_t page =
            storage.pages[(z / depth * tiles_y + y / height) * tiles_x + x / width];
        if (page == TileGpu::NO_PAGE) {
            return nullptr;
        }
        const uint32_t block = (z % depth * height + y % height) * width + x % width;
        return gpu.pages[page].data() + block * VideoCore::Surface::BytesPerBlock(info.format);
    }

    template <typename Func>
    static void ForEachBlock(const VideoCommon::ImageInfo& info,
                             const VideoCommon::BufferImageCopy& copy, Func&& func) {
        const uint32_t block_width = VideoCore::Surface::DefaultBlockWidth(info.format);
        const uint32_t block_height = VideoCore::Surface::DefaultBlockHeight(info.format);
        const uint32_t bytes = VideoCore::Surface::BytesPerBlock(info.format);
        const uint32_t row_length = copy.buffer_row_length / block_width;
        const uint32_t rows = copy.buffer_image_height / block_height;
        for (uint32_t z = 0; z < copy.image_extent.depth; ++z) {
            for (uint32_t y = 0; y * block_height < copy.image_extent.height; ++y) {
                for (uint32_t x = 0; x * block_width < copy.image_extent.width; ++x) {
                    func(static_cast<uint32_t>(copy.image_offset.x) / block_width + x,
                         static_cast<uint32_t>(copy.image_offset.y) / block_height + y,
                         static_cast<uint32_t>(copy.image_offset.z) + z,
                         copy.buffer_offset + size_t{(z * rows + y) * row_length + x} * bytes);
                }
            }
        }
    }

    std::function<void()> CopyCommand(const AsyncBuffer& map,
                                      std::span<const VideoCommon::BufferImageCopy> copies) const {
        return [copies = std::vector(copies.begin(), copies.end()), target = storage.get(),
                gpu = &runtime->tile_gpu, copied_info = info, layout = tiles->Layout(),
                bytes = std::vector<uint8_t>(map.mapped_span.begin(), map.mapped_span.end())] {
            for (const VideoCommon::BufferImageCopy& copy : copies) {
                ForEachBlock(copied_info, copy, [&](uint32_t x, uint32_t y, uint32_t z, size_t offset) {
                    if (uint8_t* const memory =
                            FindBlock(*gpu, *target, copied_info, layout, x, y, z)) {
                        std::memcpy(memory, bytes.data() + offset,
                                    VideoCore::Surface::BytesPerBlock(copied_info.format));
                    }
                });
            }
        };
    }

    void BindTiles(std::span<const uint32_t> indices) {
        std::vector<uint32_t> added;
        for (const uint32_t index : indices) {
            const std::optional<uint32_t> kept =
                runtime->tile_gpu.changes.TakeBack(storage.get(), index);
            if (kept) {
                pages[index] = *kept;
                continue;
            }
            pages[index] = runtime->tile_gpu.Allocate(tiles->Layout().tile_bytes);
            if (pages[index] == TileGpu::NO_PAGE) {
                tiles->Remove(index);
            } else {
                added.push_back(index);
            }
        }
        // It can submit what is recorded: the tiles get their memory with their zeros
        const AsyncBuffer zeros = runtime->UploadStagingBuffer(tiles->Layout().tile_bytes);
        std::ranges::fill(zeros.mapped_span, uint8_t{0});
        for (const uint32_t index : added) {
            runtime->tile_gpu.changes.Map(storage.get(), index, tiles->At(index), pages[index]);
        }
        runtime->tile_gpu.uploads.push_back(CopyCommand(zeros, tiles->ClearCopies(added)));
    }

    void KeepTiles() {
        runtime->tile_gpu.changes.TakeBackAll(
            storage.get(), [this](uint32_t index, uint32_t page) { pages[index] = page; });
    }

    void UnbindTiles(std::span<const uint32_t> indices) {
        for (const uint32_t index : indices) {
            runtime->tile_gpu.changes.Unmap(storage.get(), index, tiles->At(index), pages[index],
                                            runtime->submission);
            pages[index] = TileGpu::NO_PAGE;
        }
    }

    /// Records a read of the first level by the GPU
    void Read(std::vector<uint8_t>& output) const {
        output.assign(LevelBytes(), 0);
        if (!storage) {
            output = texels;
            return;
        }
        const VideoCommon::BufferImageCopy whole{
            .buffer_offset = 0,
            .buffer_size = output.size(),
            .buffer_row_length = info.size.width,
            .buffer_image_height = info.size.height,
            .image_subresource{},
            .image_offset{},
            .image_extent = info.size,
        };
        runtime->tile_gpu.commands.push_back([whole, &output, target = storage.get(),
                                              gpu = &runtime->tile_gpu, read_info = info,
                                              layout = tiles->Layout()] {
            ForEachBlock(read_info, whole, [&](uint32_t x, uint32_t y, uint32_t z, size_t offset) {
                if (const uint8_t* const memory =
                        FindBlock(*gpu, *target, read_info, layout, x, y, z)) {
                    std::memcpy(output.data() + offset, memory,
                                VideoCore::Surface::BytesPerBlock(read_info.format));
                }
            });
        });
    }

    void UploadMemory(const AsyncBuffer& map,
                      std::span<const VideoCommon::BufferImageCopy> copies) {
        if (storage) {
            runtime->tile_gpu.commands.push_back(CopyCommand(map, copies));
            return;
        }
        uploaded_rows = 0;
        last_uploaded_row = 0;
        for (const VideoCommon::BufferImageCopy& copy : copies) {
            const uint32_t end = static_cast<uint32_t>(copy.image_offset.y) + copy.image_extent.height;
            uploaded_rows += copy.image_extent.height;
            uploaded_row_length = copy.buffer_row_length;
            last_uploaded_row = std::max(last_uploaded_row, end);
            if (texels.empty()) {
                continue;
            }
            const uint32_t bytes = VideoCore::Surface::BytesPerBlock(info.format);
            const size_t slice_rows = info.size.height / BlockSize().height;
            ForEachBlock(info, copy, [&](uint32_t x, uint32_t y, uint32_t z, size_t offset) {
                std::memcpy(&texels[(z * slice_rows + y) * RowBytes() + size_t{x} * bytes],
                            map.mapped_span.data() + offset, bytes);
            });
        }
    }
    /// What every download reads
    static constexpr uint8_t HOST_CONTENTS = 0x5A;
    static inline uint32_t downloads{};
    void DownloadMemory(const AsyncBuffer& map, std::span<const VideoCommon::BufferImageCopy>) {
        ++downloads;
        std::ranges::fill(map.mapped_span, HOST_CONTENTS);
    }
};

struct ImageView : VideoCommon::ImageViewBase {
    ImageView(Runtime&, const VideoCommon::ImageViewInfo& info, VideoCommon::ImageId id,
              Image& image, const Common::SlotVector<Image>& images_)
        : ImageViewBase(info, image.info, id, image.gpu_addr), images{&images_},
          storage{image.storage_version}, scaled_storage{image.IsRescaled()} {}
    ImageView(Runtime&, const VideoCommon::ImageInfo& info,
              const VideoCommon::ImageViewInfo& view_info, GPUVAddr address)
        : ImageViewBase(info, view_info, address) {}
    ImageView(Runtime&, const VideoCommon::NullImageViewParams& params) : ImageViewBase(params) {}

    /// The view reads the storage its image uses now
    bool IsCurrent() const {
        return images != nullptr && (*images)[image_id].IsRescaled() == scaled_storage &&
               (*images)[image_id].storage_version == storage;
    }

    VideoCore::Surface::PixelFormat StorageFormat(Shader::ImageFormat image_format) const {
        DEBUG_ASSERT(images != nullptr);
        return image_format == Shader::ImageFormat::R32_UINT
                   ? VideoCore::Surface::PixelFormat::R32_UINT
                   : format;
    }

    const Common::SlotVector<Image>* images{};
    uint32_t storage{};
    bool scaled_storage{};
};

struct Sampler {
    Sampler(Runtime&, const VideoCommon::SamplerInfo&) {}
};

struct Framebuffer {
    Framebuffer(Runtime&, std::span<ImageView*, VideoCommon::NUM_RT>, ImageView*,
                const VideoCommon::RenderTargets&) {}
};

struct Params {
    static constexpr bool ENABLE_VALIDATION = true;
    static constexpr bool HAS_DEVICE_MEMORY_INFO = false;
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = true;

    using Runtime = TestBackend::Runtime;
    using Image = TestBackend::Image;
    using ImageAlloc = VideoCommon::ImageAllocBase;
    using ImageView = TestBackend::ImageView;
    using Sampler = TestBackend::Sampler;
    using Framebuffer = TestBackend::Framebuffer;
    using AsyncBuffer = TestBackend::AsyncBuffer;
    using BufferType = uint64_t;
};

using TextureCache = VideoCommon::TextureCache<Params>;

} // namespace TestBackend
