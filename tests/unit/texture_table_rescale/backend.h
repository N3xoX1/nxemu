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

namespace TestBackend {

using VideoCommon::ImageFlagBits;

struct AsyncBuffer {
    std::span<uint8_t> mapped_span;
    size_t offset{};
};

struct Image;

struct Runtime {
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

    uint64_t GetDeviceLocalMemory() const {
        return device_local_memory;
    }
    uint64_t GetDeviceMemoryUsage() const {
        return device_memory_usage;
    }
    bool CanReportMemoryUsage() const {
        return reports_memory_usage;
    }
    void TickFrame() {}
    void Finish() {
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
    Image(Runtime&, const VideoCommon::ImageInfo& info_, GPUVAddr gpu_addr_, DAddr cpu_addr_)
        : ImageBase(info_, gpu_addr_, cpu_addr_) {}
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
    uint32_t storage{};
    static inline uint32_t replaced_storages{};
    Image AllowAllViewFormats() {
        ++storage;
        ++replaced_storages;
        info.all_view_formats = true;
        return Image{VideoCommon::NullImageParams{}};
    }

    /// Texels of 4 bytes of a 2D image, only kept when `keeps_texels` is set before it is created
    static inline bool keeps_texels{};
    std::vector<uint32_t> texels =
        std::vector<uint32_t>(keeps_texels ? size_t{info.size.width} * info.size.height : 0, ~0U);

    void UploadMemory(const AsyncBuffer& map,
                      std::span<const VideoCommon::BufferImageCopy> copies) {
        uploaded_rows = 0;
        last_uploaded_row = 0;
        for (const VideoCommon::BufferImageCopy& copy : copies) {
            const uint32_t end = static_cast<uint32_t>(copy.image_offset.y) + copy.image_extent.height;
            uploaded_rows += copy.image_extent.height;
            uploaded_row_length = copy.buffer_row_length;
            last_uploaded_row = std::max(last_uploaded_row, end);
            for (uint32_t row = 0; !texels.empty() && row < copy.image_extent.height; ++row) {
                std::memcpy(&texels[size_t{copy.image_offset.y + row} * info.size.width +
                                    static_cast<uint32_t>(copy.image_offset.x)],
                            map.mapped_span.data() + copy.buffer_offset +
                                size_t{row} * copy.buffer_row_length * sizeof(uint32_t),
                            copy.image_extent.width * sizeof(uint32_t));
            }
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
          storage{image.storage}, scaled_storage{image.IsRescaled()} {}
    ImageView(Runtime&, const VideoCommon::ImageInfo& info,
              const VideoCommon::ImageViewInfo& view_info, GPUVAddr address)
        : ImageViewBase(info, view_info, address) {}
    ImageView(Runtime&, const VideoCommon::NullImageViewParams& params) : ImageViewBase(params) {}

    /// The view reads the storage its image uses now
    bool IsCurrent() const {
        return images != nullptr && (*images)[image_id].IsRescaled() == scaled_storage &&
               (*images)[image_id].storage == storage;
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
