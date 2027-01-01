// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <span>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "yuzu_video_core/address_types.h"
#include <array>
#include <cstdint>
#include "common/scratch_buffer.h"

#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/image_base.h"
#include "yuzu_video_core/texture_cache/types.h"
#include "yuzu_video_core/textures/texture.h"

namespace Settings {
struct ResolutionScalingInfo;
}

namespace VideoCommon {

using Tegra::Texture::TICEntry;

using LevelArray = std::array<uint32_t, MAX_MIP_LEVELS>;

struct OverlapResult {
    GPUVAddr gpu_addr;
    DAddr cpu_addr;
    SubresourceExtent resources;
};

[[nodiscard]] uint32_t CalculateGuestSizeInBytes(const ImageInfo& info) noexcept;

[[nodiscard]] uint32_t CalculateUnswizzledSizeBytes(const ImageInfo& info) noexcept;

[[nodiscard]] uint32_t CalculateConvertedSizeBytes(const ImageInfo& info) noexcept;

[[nodiscard]] uint32_t CalculateLayerStride(const ImageInfo& info) noexcept;

[[nodiscard]] uint32_t CalculateLayerSize(const ImageInfo& info) noexcept;

[[nodiscard]] LevelArray CalculateMipLevelOffsets(const ImageInfo& info) noexcept;

[[nodiscard]] LevelArray CalculateMipLevelSizes(const ImageInfo& info) noexcept;

[[nodiscard]] boost::container::small_vector<uint32_t, 16> CalculateSliceOffsets(const ImageInfo& info);

[[nodiscard]] boost::container::small_vector<SubresourceBase, 16> CalculateSliceSubresources(
    const ImageInfo& info);

[[nodiscard]] uint32_t CalculateLevelStrideAlignment(const ImageInfo& info, uint32_t level);

[[nodiscard]] VideoCore::Surface::PixelFormat PixelFormatFromTIC(
    const Tegra::Texture::TICEntry& config) noexcept;

[[nodiscard]] ImageViewType RenderTargetImageViewType(const ImageInfo& info) noexcept;

[[nodiscard]] boost::container::small_vector<ImageCopy, 16> MakeShrinkImageCopies(
    const ImageInfo& dst, const ImageInfo& src, SubresourceBase base, uint32_t up_scale = 1,
    uint32_t down_shift = 0);

[[nodiscard]] boost::container::small_vector<ImageCopy, 16> MakeReinterpretImageCopies(
    const ImageInfo& src, uint32_t up_scale = 1, uint32_t down_shift = 0);

[[nodiscard]] bool IsValidEntry(const Tegra::MemoryManager& gpu_memory, const TICEntry& config);

[[nodiscard]] boost::container::small_vector<BufferImageCopy, 16> UnswizzleImage(
    Tegra::MemoryManager& gpu_memory, GPUVAddr gpu_addr, const ImageInfo& info,
    std::span<const uint8_t> input, std::span<uint8_t> output);

struct UnswizzleRowRun {
    GPUVAddr src_addr;
    size_t guest_bytes;
    size_t host_offset;
    size_t host_bytes;
    uint32_t run_tiles;
    uint32_t tile_rows;
    uint32_t slices;
    Extent3D block;
    uint32_t run_alignment;
};

struct UnswizzlePlan {
    boost::container::small_vector<BufferImageCopy, 16> copies;
    boost::container::small_vector<UnswizzleRowRun, 16> runs;
    size_t total_host_bytes{0};
    uint32_t bpp_log2{0};
    bool layout_valid{true};
};

/// Plans the unswizzle of the blocks of a block-linear image that overlap the guest byte range
/// [begin, end). Reads no guest memory. layout_valid is false for layouts it does not handle.
[[nodiscard]] UnswizzlePlan PlanUnswizzleImageRows(GPUVAddr gpu_addr, const ImageInfo& info,
                                                   uint64_t begin, uint64_t end);

/// PlanUnswizzleImageRows for several sorted ranges. No block is copied twice.
[[nodiscard]] UnswizzlePlan PlanUnswizzleImageSpans(GPUVAddr gpu_addr, const ImageInfo& info,
                                                    std::span<const DirtyByteSpan> spans);

/// What to copy to a partly mapped image, as sorted guest ranges. The zeros go first.
struct SparseUploadPlan {
    std::vector<DirtyByteSpan> cleared;
    std::vector<DirtyByteSpan> uploaded;
};

/// Pages without memory read as zero. Previous holds the parts mapped at the last upload, or
/// nothing when what the image holds elsewhere is not known.
[[nodiscard]] SparseUploadPlan PlanSparseUpload(
    const ImageInfo& info, uint32_t guest_size_bytes, const DirtySpanTracker& changed,
    std::span<const DirtyByteSpan> mapped,
    const std::optional<std::vector<DirtyByteSpan>>& previous);

/// Plans copies of zeros over the blocks that sorted guest ranges overlap. All of them read the same
/// total_host_bytes bytes of the buffer. No block is written twice.
[[nodiscard]] UnswizzlePlan PlanClearImageSpans(const ImageInfo& info,
                                                std::span<const DirtyByteSpan> spans);

/// Copies of the rows of a pitch-linear image touched by sorted byte ranges, packed one after the
/// other in the buffer. No row is copied twice. Empty for layouts it does not handle.
[[nodiscard]] boost::container::small_vector<BufferImageCopy, 16> PitchLinearRowCopies(
    const ImageInfo& info, std::span<const DirtyByteSpan> spans);

/// Runs a plan into `output` (at least plan.total_host_bytes bytes).
void ExecuteUnswizzlePlan(Tegra::MemoryManager& gpu_memory, const UnswizzlePlan& plan,
                          std::span<uint8_t> output, Common::ScratchBuffer<uint8_t>& scratch);

void ConvertImage(std::span<const uint8_t> input, const ImageInfo& info, std::span<uint8_t> output,
                  std::span<BufferImageCopy> copies);

/// Guest rows held by each row of the host image: more than one when a pitch linear image is taller
/// than the host allows. Normalized coordinates still reach the same place.
[[nodiscard]] uint32_t HostRowScale(const ImageInfo& info, uint32_t max_dimension) noexcept;

/// True when the host can hold the image, with the rows merged by HostRowScale, and its size in
/// bytes can be counted
[[nodiscard]] bool FitsHostImage(const ImageInfo& info, uint32_t max_dimension) noexcept;

/// True when the host can hold the image row for row, as drawing and blitting need
[[nodiscard]] bool KeepsGuestRows(const ImageInfo& info, uint32_t max_dimension) noexcept;

/// Merges `scale` guest rows into each host row and updates the copy accordingly
void ReduceImageRows(std::span<const uint8_t> input, const ImageInfo& info, uint32_t scale,
                     std::span<uint8_t> output, std::span<BufferImageCopy> copies);

[[nodiscard]] boost::container::small_vector<BufferImageCopy, 16> FullDownloadCopies(
    const ImageInfo& info);

[[nodiscard]] Extent3D MipSize(Extent3D size, uint32_t level);

[[nodiscard]] Extent3D MipBlockSize(const ImageInfo& info, uint32_t level);

[[nodiscard]] boost::container::small_vector<SwizzleParameters, 16> FullUploadSwizzles(
    const ImageInfo& info);

void SwizzleImage(Tegra::MemoryManager& gpu_memory, GPUVAddr gpu_addr, const ImageInfo& info,
                  std::span<const BufferImageCopy> copies, std::span<const uint8_t> memory,
                  Common::ScratchBuffer<uint8_t>& tmp_buffer);

[[nodiscard]] bool IsBlockLinearSizeCompatible(const ImageInfo& new_info,
                                               const ImageInfo& overlap_info, uint32_t new_level,
                                               uint32_t overlap_level, bool strict_size) noexcept;

[[nodiscard]] bool IsPitchLinearSameSize(const ImageInfo& lhs, const ImageInfo& rhs,
                                         bool strict_size) noexcept;

[[nodiscard]] bool IsBlockLinearSizeCompatibleBPPRelaxed(const ImageInfo& lhs, const ImageInfo& rhs,
                                                         uint32_t lhs_level, uint32_t rhs_level) noexcept;

[[nodiscard]] std::optional<OverlapResult> ResolveOverlap(const ImageInfo& new_info,
                                                          GPUVAddr gpu_addr, DAddr cpu_addr,
                                                          const ImageBase& overlap,
                                                          bool strict_size, bool broken_views,
                                                          bool native_bgr);

[[nodiscard]] bool IsLayerStrideCompatible(const ImageInfo& lhs, const ImageInfo& rhs);

[[nodiscard]] std::optional<SubresourceBase> FindSubresource(const ImageInfo& candidate,
                                                             const ImageBase& image,
                                                             GPUVAddr candidate_addr,
                                                             RelaxedOptions options,
                                                             bool broken_views, bool native_bgr);

[[nodiscard]] bool IsSubresource(const ImageInfo& candidate, const ImageBase& image,
                                 GPUVAddr candidate_addr, RelaxedOptions options, bool broken_views,
                                 bool native_bgr);

[[nodiscard]] bool IsSubCopy(const ImageInfo& candidate, const ImageBase& image,
                             GPUVAddr candidate_addr);

void DeduceBlitImages(ImageInfo& dst_info, ImageInfo& src_info, const ImageBase* dst,
                      const ImageBase* src);

[[nodiscard]] uint32_t MapSizeBytes(const ImageBase& image);

[[nodiscard]] ImageInfo ScaledImageInfo(const ImageInfo& info,
                                        const Settings::ResolutionScalingInfo& resolution);

[[nodiscard]] bool ScaledLevelsMatch(const ImageInfo& info,
                                     const Settings::ResolutionScalingInfo& resolution);

[[nodiscard]] SubresourceRange ClampLevels(SubresourceRange range, int32_t num_levels);

} // namespace VideoCommon
