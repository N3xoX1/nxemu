// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-FileCopyrightText: Ryujinx Team and Contributors
// SPDX-License-Identifier: GPL-2.0-or-later AND MIT

// This files contains code from Ryujinx
// A copy of the code can be obtained from https://github.com/Ryujinx/Ryujinx
// The sections using code from Ryujinx are marked with a link to the original version

#include <algorithm>
#include <cstring>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <span>
#include <vector>

#include "module_common/assert_format.h"
#include "video_settings.h"
#include "common/alignment.h"
#include "common/bit_util.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/div_ceil.h"
#include "common/scratch_buffer.h"
#include "yuzu_video_core/compatible_formats.h"
#include "yuzu_video_core/guest_memory.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/decode_bc.h"
#include "yuzu_video_core/texture_cache/expand_format.h"
#include "yuzu_video_core/texture_cache/format_lookup_table.h"
#include "yuzu_video_core/texture_cache/formatter.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/texture_cache/util.h"
#include "yuzu_video_core/textures/astc.h"
#include "yuzu_video_core/textures/bcn.h"
#include "yuzu_video_core/textures/decoders.h"

namespace VideoCommon
{

namespace
{

using Tegra::Texture::GOB_SIZE;
using Tegra::Texture::GOB_SIZE_SHIFT;
using Tegra::Texture::GOB_SIZE_X;
using Tegra::Texture::GOB_SIZE_X_SHIFT;
using Tegra::Texture::GOB_SIZE_Y;
using Tegra::Texture::GOB_SIZE_Y_SHIFT;
using Tegra::Texture::GOB_SIZE_Z;
using Tegra::Texture::GOB_SIZE_Z_SHIFT;
using Tegra::Texture::MsaaMode;
using Tegra::Texture::SwizzleTexture;
using Tegra::Texture::TextureFormat;
using Tegra::Texture::TextureType;
using Tegra::Texture::TICEntry;
using Tegra::Texture::UnswizzleTexture;
using VideoCore::Surface::BytesPerBlock;
using VideoCore::Surface::DefaultBlockHeight;
using VideoCore::Surface::DefaultBlockWidth;
using VideoCore::Surface::IsCopyCompatible;
using VideoCore::Surface::IsPixelFormatASTC;
using VideoCore::Surface::IsViewCompatible;
using VideoCore::Surface::PixelFormatFromDepthFormat;
using VideoCore::Surface::PixelFormatFromRenderTargetFormat;
using VideoCore::Surface::SurfaceType;

struct LevelInfo
{
    Extent3D size;
    Extent3D block;
    Extent2D tile_size;
    uint32_t bpp_log2;
    uint32_t tile_width_spacing;
    uint32_t num_levels;
};

[[nodiscard]] constexpr uint32_t AdjustTileSize(uint32_t shift, uint32_t unit_factor, uint32_t dimension)
{
    if (shift == 0)
    {
        return 0;
    }
    uint32_t x = unit_factor << (shift - 1);
    if (x >= dimension)
    {
        while (--shift)
        {
            x >>= 1;
            if (x < dimension)
            {
                break;
            }
        }
    }
    return shift;
}

[[nodiscard]] constexpr uint32_t AdjustMipSize(uint32_t size, uint32_t level)
{
    return std::max<uint32_t>(size >> level, 1);
}

[[nodiscard]] constexpr Extent3D AdjustMipSize(Extent3D size, int32_t level)
{
    return Extent3D{
        .width = AdjustMipSize(size.width, level),
        .height = AdjustMipSize(size.height, level),
        .depth = AdjustMipSize(size.depth, level),
    };
}

[[nodiscard]] Extent3D AdjustSamplesSize(Extent3D size, int32_t num_samples)
{
    const auto [samples_x, samples_y] = SamplesLog2(num_samples);
    return Extent3D{
        .width = size.width >> samples_x,
        .height = size.height >> samples_y,
        .depth = size.depth,
    };
}

template <uint32_t GOB_EXTENT>
[[nodiscard]] constexpr uint32_t AdjustMipBlockSize(uint32_t num_tiles, uint32_t block_size, uint32_t level)
{
    do
    {
        while (block_size > 0 && num_tiles <= (1U << (block_size - 1)) * GOB_EXTENT)
        {
            --block_size;
        }
    } while (level--);
    return block_size;
}

[[nodiscard]] constexpr Extent3D AdjustMipBlockSize(Extent3D num_tiles, Extent3D block_size,
                                                    uint32_t level, uint32_t num_levels)
{
    return {
        .width = AdjustMipBlockSize<GOB_SIZE_X>(num_tiles.width, block_size.width, level),
        .height = AdjustMipBlockSize<GOB_SIZE_Y>(num_tiles.height, block_size.height, level),
        .depth = level == 0 && num_levels == 1
                     ? block_size.depth
                     : AdjustMipBlockSize<GOB_SIZE_Z>(num_tiles.depth, block_size.depth, level),
    };
}

[[nodiscard]] constexpr Extent3D AdjustTileSize(Extent3D size, Extent2D tile_size)
{
    return {
        .width = Common::DivCeil(size.width, tile_size.width),
        .height = Common::DivCeil(size.height, tile_size.height),
        .depth = size.depth,
    };
}

[[nodiscard]] constexpr uint32_t BytesPerBlockLog2(uint32_t bytes_per_block)
{
    return std::countl_zero(bytes_per_block) ^ 0x1F;
}

[[nodiscard]] constexpr uint32_t BytesPerBlockLog2(PixelFormat format)
{
    return BytesPerBlockLog2(BytesPerBlock(format));
}

[[nodiscard]] constexpr uint32_t NumBlocks(Extent3D size, Extent2D tile_size)
{
    const Extent3D num_blocks = AdjustTileSize(size, tile_size);
    return num_blocks.width * num_blocks.height * num_blocks.depth;
}

[[nodiscard]] constexpr uint32_t AdjustSize(uint32_t size, uint32_t level, uint32_t block_size)
{
    return Common::DivCeil(AdjustMipSize(size, level), block_size);
}

[[nodiscard]] constexpr Extent2D DefaultBlockSize(PixelFormat format)
{
    return {DefaultBlockWidth(format), DefaultBlockHeight(format)};
}

[[nodiscard]] constexpr Extent3D NumLevelBlocks(const LevelInfo & info, uint32_t level)
{
    return Extent3D{
        .width = AdjustSize(info.size.width, level, info.tile_size.width) << info.bpp_log2,
        .height = AdjustSize(info.size.height, level, info.tile_size.height),
        .depth = AdjustMipSize(info.size.depth, level),
    };
}

[[nodiscard]] constexpr Extent3D TileShift(const LevelInfo & info, uint32_t level)
{
    if (level == 0 && info.num_levels == 1)
    {
        return Extent3D{
            .width = info.block.width,
            .height = info.block.height,
            .depth = info.block.depth,
        };
    }
    const Extent3D blocks = NumLevelBlocks(info, level);
    return Extent3D{
        .width = AdjustTileSize(info.block.width, GOB_SIZE_X, blocks.width),
        .height = AdjustTileSize(info.block.height, GOB_SIZE_Y, blocks.height),
        .depth = AdjustTileSize(info.block.depth, GOB_SIZE_Z, blocks.depth),
    };
}

[[nodiscard]] constexpr Extent2D GobSize(uint32_t bpp_log2, uint32_t block_height, uint32_t tile_width_spacing)
{
    return Extent2D{
        .width = GOB_SIZE_X_SHIFT - bpp_log2 + tile_width_spacing,
        .height = GOB_SIZE_Y_SHIFT + block_height,
    };
}

[[nodiscard]] constexpr bool IsSmallerThanGobSize(Extent3D num_tiles, Extent2D gob,
                                                  uint32_t block_depth)
{
    return num_tiles.width <= (1U << gob.width) || num_tiles.height <= (1U << gob.height) ||
           num_tiles.depth < (1U << block_depth);
}

[[nodiscard]] constexpr uint32_t StrideAlignment(Extent3D num_tiles, Extent3D block, Extent2D gob,
                                            uint32_t bpp_log2)
{
    if (IsSmallerThanGobSize(num_tiles, gob, block.depth))
    {
        return GOB_SIZE_X_SHIFT - bpp_log2;
    }
    else
    {
        return gob.width;
    }
}

[[nodiscard]] constexpr uint32_t StrideAlignment(Extent3D num_tiles, Extent3D block, uint32_t bpp_log2,
                                            uint32_t tile_width_spacing)
{
    const Extent2D gob = GobSize(bpp_log2, block.height, tile_width_spacing);
    return StrideAlignment(num_tiles, block, gob, bpp_log2);
}

[[nodiscard]] constexpr Extent2D NumGobs(const LevelInfo & info, uint32_t level)
{
    const Extent3D blocks = NumLevelBlocks(info, level);
    const Extent2D gobs{
        .width = Common::DivCeilLog2(blocks.width, GOB_SIZE_X_SHIFT),
        .height = Common::DivCeilLog2(blocks.height, GOB_SIZE_Y_SHIFT),
    };
    const Extent2D gob = GobSize(info.bpp_log2, info.block.height, info.tile_width_spacing);
    const bool is_small = IsSmallerThanGobSize(blocks, gob, info.block.depth);
    const uint32_t alignment = is_small ? 0 : info.tile_width_spacing;
    return Extent2D{
        .width = Common::AlignUpLog2(gobs.width, alignment),
        .height = gobs.height,
    };
}

[[nodiscard]] constexpr Extent3D LevelTiles(const LevelInfo & info, uint32_t level)
{
    const Extent3D blocks = NumLevelBlocks(info, level);
    const Extent3D tile_shift = TileShift(info, level);
    const Extent2D gobs = NumGobs(info, level);
    return Extent3D{
        .width = Common::DivCeilLog2(gobs.width, tile_shift.width),
        .height = Common::DivCeilLog2(gobs.height, tile_shift.height),
        .depth = Common::DivCeilLog2(blocks.depth, tile_shift.depth),
    };
}

[[nodiscard]] constexpr uint32_t CalculateLevelSize(const LevelInfo & info, uint32_t level)
{
    const Extent3D tile_shift = TileShift(info, level);
    const Extent3D tiles = LevelTiles(info, level);
    const uint32_t num_tiles = tiles.width * tiles.height * tiles.depth;
    const uint32_t shift = GOB_SIZE_SHIFT + tile_shift.width + tile_shift.height + tile_shift.depth;
    return num_tiles << shift;
}

[[nodiscard]] constexpr LevelArray CalculateLevelSizes(const LevelInfo & info, uint32_t num_levels)
{
    ASSERT(num_levels <= MAX_MIP_LEVELS);
    LevelArray sizes{};
    for (uint32_t level = 0; level < num_levels; ++level)
    {
        sizes[level] = CalculateLevelSize(info, level);
    }
    return sizes;
}

[[nodiscard]] uint32_t CalculateLevelBytes(const LevelArray & sizes, uint32_t num_levels)
{
    return std::reduce(sizes.begin(), sizes.begin() + num_levels, 0U);
}

[[nodiscard]] constexpr LevelInfo MakeLevelInfo(PixelFormat format, Extent3D size, Extent3D block,
                                                uint32_t tile_width_spacing, uint32_t num_levels)
{
    const uint32_t bytes_per_block = BytesPerBlock(format);
    return {
        .size =
            {
                .width = size.width,
                .height = size.height,
                .depth = size.depth,
            },
        .block = block,
        .tile_size = DefaultBlockSize(format),
        .bpp_log2 = BytesPerBlockLog2(bytes_per_block),
        .tile_width_spacing = tile_width_spacing,
        .num_levels = num_levels,
    };
}

[[nodiscard]] constexpr LevelInfo MakeLevelInfo(const ImageInfo & info)
{
    return MakeLevelInfo(info.format, info.size, info.block, info.tile_width_spacing,
                         info.resources.levels);
}

[[nodiscard]] constexpr uint32_t CalculateLevelOffset(PixelFormat format, Extent3D size, Extent3D block,
                                                 uint32_t tile_width_spacing, uint32_t level)
{
    const LevelInfo info = MakeLevelInfo(format, size, block, tile_width_spacing, level);
    uint32_t offset = 0;
    for (uint32_t current_level = 0; current_level < level; ++current_level)
    {
        offset += CalculateLevelSize(info, current_level);
    }
    return offset;
}

[[nodiscard]] constexpr uint32_t AlignLayerSize(uint32_t size_bytes, Extent3D size, Extent3D block,
                                           uint32_t tile_size_y, uint32_t tile_width_spacing)
{
    // https://github.com/Ryujinx/Ryujinx/blob/1c9aba6de1520aea5480c032e0ff5664ac1bb36f/Ryujinx.Graphics.Texture/SizeCalculator.cs#L134
    if (tile_width_spacing > 0)
    {
        const uint32_t alignment_log2 = GOB_SIZE_SHIFT + tile_width_spacing + block.height + block.depth;
        return Common::AlignUpLog2(size_bytes, alignment_log2);
    }
    const uint32_t aligned_height = Common::AlignUp(size.height, tile_size_y);
    while (block.height != 0 && aligned_height <= (1U << (block.height - 1)) * GOB_SIZE_Y)
    {
        --block.height;
    }
    while (block.depth != 0 && size.depth <= (1U << (block.depth - 1)))
    {
        --block.depth;
    }
    const uint32_t block_shift = GOB_SIZE_SHIFT + block.height + block.depth;
    const uint32_t num_blocks = size_bytes >> block_shift;
    if (size_bytes != num_blocks << block_shift)
    {
        return (num_blocks + 1) << block_shift;
    }
    return size_bytes;
}

// Bytes between the layers in guest memory. One mip level of an array is spaced like the whole array,
// which its own size does not tell.
[[nodiscard]] uint32_t GuestLayerStride(const ImageInfo & info, uint32_t layer_size)
{
    if (info.resources.layers > 1 && info.layer_stride >= layer_size)
    {
        return info.layer_stride;
    }
    return AlignLayerSize(layer_size, info.size, info.block, DefaultBlockHeight(info.format),
                          info.tile_width_spacing);
}

[[nodiscard]] std::optional<SubresourceExtent> ResolveOverlapEqualAddress(const ImageInfo & new_info,
                                                                          const ImageBase & overlap,
                                                                          bool strict_size)
{
    const ImageInfo & info = overlap.info;
    if (!IsBlockLinearSizeCompatible(new_info, info, 0, 0, strict_size))
    {
        return std::nullopt;
    }
    if (new_info.block != info.block)
    {
        return std::nullopt;
    }
    const SubresourceExtent resources = new_info.resources;
    return SubresourceExtent{
        .levels = std::max(resources.levels, info.resources.levels),
        .layers = std::max(resources.layers, info.resources.layers),
    };
}

[[nodiscard]] std::optional<SubresourceExtent> ResolveOverlapRightAddress3D(
    const ImageInfo & new_info, GPUVAddr gpu_addr, const ImageBase & overlap, bool strict_size)
{
    const boost::container::small_vector<uint32_t, 16> slice_offsets = CalculateSliceOffsets(new_info);
    const uint32_t diff = static_cast<uint32_t>(overlap.gpu_addr - gpu_addr);
    const boost::container::small_vector<uint32_t, 16>::const_iterator it = std::ranges::find(slice_offsets, diff);
    if (it == slice_offsets.end())
    {
        return std::nullopt;
    }
    const boost::container::small_vector<SubresourceBase, 16> subresources = CalculateSliceSubresources(new_info);
    const SubresourceBase base = subresources[std::distance(slice_offsets.begin(), it)];
    const ImageInfo & info = overlap.info;
    if (!IsBlockLinearSizeCompatible(new_info, info, base.level, 0, strict_size))
    {
        return std::nullopt;
    }
    const uint32_t mip_depth = AdjustMipSize(new_info.size.depth, base.level);
    if (mip_depth < info.size.depth + base.layer)
    {
        return std::nullopt;
    }
    if (MipBlockSize(new_info, base.level) != info.block)
    {
        return std::nullopt;
    }
    return SubresourceExtent{
        .levels = std::max(new_info.resources.levels, info.resources.levels + base.level),
        .layers = 1,
    };
}

[[nodiscard]] std::optional<SubresourceExtent> ResolveOverlapRightAddress2D(
    const ImageInfo & new_info, GPUVAddr gpu_addr, const ImageBase & overlap, bool strict_size)
{
    const uint64_t layer_stride = new_info.layer_stride;
    const uint64_t new_size = layer_stride * new_info.resources.layers;
    const uint64_t diff = overlap.gpu_addr - gpu_addr;
    if (diff > new_size)
    {
        return std::nullopt;
    }
    const int32_t base_layer = static_cast<int32_t>(diff / layer_stride);
    const int32_t mip_offset = static_cast<int32_t>(diff % layer_stride);
    const std::array offsets = CalculateMipLevelOffsets(new_info);
    const LevelArray::const_iterator end = offsets.begin() + new_info.resources.levels;
    const LevelArray::const_iterator it = std::find(offsets.begin(), end, static_cast<uint32_t>(mip_offset));
    if (it == end)
    {
        // Mipmap is not aligned to any valid size
        return std::nullopt;
    }
    const SubresourceBase base{
        .level = static_cast<int32_t>(std::distance(offsets.begin(), it)),
        .layer = base_layer,
    };
    const ImageInfo & info = overlap.info;
    if (!IsBlockLinearSizeCompatible(new_info, info, base.level, 0, strict_size))
    {
        return std::nullopt;
    }
    if (MipBlockSize(new_info, base.level) != info.block)
    {
        return std::nullopt;
    }
    return SubresourceExtent{
        .levels = std::max(new_info.resources.levels, info.resources.levels + base.level),
        .layers = std::max(new_info.resources.layers, info.resources.layers + base.layer),
    };
}

[[nodiscard]] std::optional<OverlapResult> ResolveOverlapRightAddress(const ImageInfo & new_info,
                                                                      GPUVAddr gpu_addr,
                                                                      DAddr cpu_addr,
                                                                      const ImageBase & overlap,
                                                                      bool strict_size)
{
    std::optional<SubresourceExtent> resources;
    if (new_info.type != ImageType::e3D)
    {
        resources = ResolveOverlapRightAddress2D(new_info, gpu_addr, overlap, strict_size);
    }
    else
    {
        resources = ResolveOverlapRightAddress3D(new_info, gpu_addr, overlap, strict_size);
    }
    if (!resources)
    {
        return std::nullopt;
    }
    return OverlapResult{
        .gpu_addr = gpu_addr,
        .cpu_addr = cpu_addr,
        .resources = *resources,
    };
}

[[nodiscard]] std::optional<OverlapResult> ResolveOverlapLeftAddress(const ImageInfo & new_info,
                                                                     GPUVAddr gpu_addr,
                                                                     DAddr cpu_addr,
                                                                     const ImageBase & overlap,
                                                                     bool strict_size)
{
    const std::optional<SubresourceBase> base = overlap.TryFindBase(gpu_addr);
    if (!base)
    {
        return std::nullopt;
    }
    const ImageInfo & info = overlap.info;
    if (!IsBlockLinearSizeCompatible(info, new_info, base->level, 0, strict_size))
    {
        return std::nullopt;
    }
    if (new_info.block != MipBlockSize(info, base->level))
    {
        return std::nullopt;
    }
    const SubresourceExtent resources = new_info.resources;
    int32_t layers;
    if (info.type == ImageType::e3D)
    {
        const uint32_t mip_depth = AdjustMipSize(info.size.depth, base->level);
        if (mip_depth < new_info.size.depth + base->layer)
        {
            return std::nullopt;
        }
        layers = 1;
    }
    else
    {
        // The new image starts at base->layer of the existing one: the joined image needs both.
        layers = std::max(info.resources.layers, base->layer + resources.layers);
        if (base->level != 0 && new_info.layer_stride == 0 && layers > 1)
        {
            // No layer stride to place the other layers of a mip-level match
            return std::nullopt;
        }
    }
    return OverlapResult{
        .gpu_addr = overlap.gpu_addr,
        .cpu_addr = overlap.cpu_addr,
        .resources =
            {
                .levels = std::max(resources.levels + base->level, info.resources.levels),
                .layers = layers,
            },
    };
}

[[nodiscard]] Extent2D PitchLinearAlignedSize(const ImageInfo & info)
{
    // https://github.com/Ryujinx/Ryujinx/blob/1c9aba6de1520aea5480c032e0ff5664ac1bb36f/Ryujinx.Graphics.Texture/SizeCalculator.cs#L212
    static constexpr uint32_t STRIDE_ALIGNMENT = 32;
    ASSERT(info.type == ImageType::Linear);
    const Extent2D num_tiles{
        .width = Common::DivCeil(info.size.width, DefaultBlockWidth(info.format)),
        .height = Common::DivCeil(info.size.height, DefaultBlockHeight(info.format)),
    };
    const uint32_t width_alignment = STRIDE_ALIGNMENT / BytesPerBlock(info.format);
    return Extent2D{
        .width = Common::AlignUp(num_tiles.width, width_alignment),
        .height = num_tiles.height,
    };
}

[[nodiscard]] Extent3D BlockLinearAlignedSize(const ImageInfo & info, uint32_t level)
{
    // https://github.com/Ryujinx/Ryujinx/blob/1c9aba6de1520aea5480c032e0ff5664ac1bb36f/Ryujinx.Graphics.Texture/SizeCalculator.cs#L176
    ASSERT(info.type != ImageType::Linear);
    const Extent3D size = AdjustMipSize(info.size, level);
    const Extent3D num_tiles{
        .width = Common::DivCeil(size.width, DefaultBlockWidth(info.format)),
        .height = Common::DivCeil(size.height, DefaultBlockHeight(info.format)),
        .depth = size.depth,
    };
    const uint32_t bpp_log2 = BytesPerBlockLog2(info.format);
    const uint32_t alignment = StrideAlignment(num_tiles, info.block, bpp_log2, info.tile_width_spacing);
    const Extent3D mip_block = AdjustMipBlockSize(num_tiles, info.block, 0, info.resources.levels);
    return Extent3D{
        .width = Common::AlignUpLog2(num_tiles.width, alignment),
        .height = Common::AlignUpLog2(num_tiles.height, GOB_SIZE_Y_SHIFT + mip_block.height),
        .depth = Common::AlignUpLog2(num_tiles.depth, GOB_SIZE_Z_SHIFT + mip_block.depth),
    };
}

[[nodiscard]] constexpr uint32_t NumBlocksPerLayer(const ImageInfo & info, Extent2D tile_size) noexcept
{
    uint32_t num_blocks = 0;
    for (int32_t level = 0; level < info.resources.levels; ++level)
    {
        const Extent3D mip_size = AdjustMipSize(info.size, level);
        num_blocks += NumBlocks(mip_size, tile_size);
    }
    return num_blocks;
}

[[nodiscard]] uint32_t NumSlices(const ImageInfo & info) noexcept
{
    ASSERT(info.type == ImageType::e3D);
    uint32_t num_slices = 0;
    for (int32_t level = 0; level < info.resources.levels; ++level)
    {
        num_slices += AdjustMipSize(info.size.depth, level);
    }
    return num_slices;
}

void SwizzlePitchLinearImage(Tegra::MemoryManager & gpu_memory, GPUVAddr gpu_addr,
                             const ImageInfo & info, const BufferImageCopy & copy,
                             std::span<const uint8_t> memory)
{
    ASSERT(copy.image_offset.z == 0);
    ASSERT(copy.image_extent.depth == 1);
    ASSERT(copy.image_subresource.base_level == 0);
    ASSERT(copy.image_subresource.base_layer == 0);
    ASSERT(copy.image_subresource.num_layers == 1);

    if (copy.image_extent.height == 0 || copy.image_extent.width == 0)
    {
        return;
    }

    const uint32_t bytes_per_block = BytesPerBlock(info.format);
    const uint32_t row_length = copy.image_extent.width * bytes_per_block;
    const uint32_t guest_offset_x = copy.image_offset.x * bytes_per_block;
    const uint64_t guest_offset_0 =
        uint64_t{guest_offset_x} + static_cast<uint64_t>(copy.image_offset.y) * info.pitch;
    const uint8_t * const src_base = memory.data() + copy.buffer_offset;

    if (row_length == info.pitch && guest_offset_x == 0)
    {
        const size_t total_bytes = size_t{copy.image_extent.height} * info.pitch;
        gpu_memory.WriteBlockForGpuReadback(gpu_addr + guest_offset_0, src_base, total_bytes);
        return;
    }

    if (copy.image_extent.height > 1 && row_length <= info.pitch)
    {
        const size_t span_bytes = size_t{copy.image_extent.height - 1} * info.pitch + row_length;
        struct RowCopyCtx
        {
            const uint8_t * src;
            uint32_t pitch;
            uint32_t row_length;
            uint32_t height;
        };
        RowCopyCtx ctx{src_base, info.pitch, row_length, copy.image_extent.height};
        const bool ran_in_place = gpu_memory.TryRunInPlaceGpuReadback(
            gpu_addr + guest_offset_0, span_bytes,
            [](uint8_t * dst, uint64_t, void * user) {
                const RowCopyCtx * const c = static_cast<const RowCopyCtx *>(user);
                for (uint32_t line = 0; line < c->height; ++line)
                {
                    const size_t off = size_t{line} * c->pitch;
                    std::memcpy(dst + off, c->src + off, c->row_length);
                }
            },
            &ctx);
        if (ran_in_place)
        {
            return;
        }
    }

    for (uint32_t line = 0; line < copy.image_extent.height; ++line)
    {
        const uint64_t host_offset_y = uint64_t{line} * info.pitch;
        const uint64_t guest_offset_y =
            static_cast<uint64_t>(copy.image_offset.y + static_cast<int32_t>(line)) * info.pitch;
        const uint64_t guest_offset = guest_offset_x + guest_offset_y;
        gpu_memory.WriteBlockForGpuReadback(gpu_addr + guest_offset, src_base + host_offset_y,
                                            row_length);
    }
}

void SwizzleBlockLinearImage(Tegra::MemoryManager & gpu_memory, GPUVAddr gpu_addr,
                             const ImageInfo & info, const BufferImageCopy & copy,
                             std::span<const uint8_t> input, Common::ScratchBuffer<uint8_t> & tmp_buffer)
{
    const Extent3D size = info.size;
    const LevelInfo level_info = MakeLevelInfo(info);
    const Extent2D tile_size = DefaultBlockSize(info.format);
    const uint32_t bytes_per_block = BytesPerBlock(info.format);

    const int32_t level = copy.image_subresource.base_level;
    const Extent3D level_size = AdjustMipSize(size, level);
    const uint32_t num_blocks_per_layer = NumBlocks(level_size, tile_size);
    const uint32_t host_bytes_per_layer = num_blocks_per_layer * bytes_per_block;

    UNIMPLEMENTED_IF(copy.image_offset.x != 0);
    UNIMPLEMENTED_IF(copy.image_offset.y != 0);
    UNIMPLEMENTED_IF(copy.image_offset.z != 0);
    UNIMPLEMENTED_IF(copy.image_extent != level_size);

    const Extent3D num_tiles = AdjustTileSize(level_size, tile_size);
    const Extent3D block =
        AdjustMipBlockSize(num_tiles, level_info.block, level, level_info.num_levels);

    size_t host_offset = copy.buffer_offset;

    const uint32_t num_levels = info.resources.levels;
    const std::array sizes = CalculateLevelSizes(level_info, num_levels);
    size_t guest_offset = CalculateLevelBytes(sizes, level);
    const size_t layer_stride = GuestLayerStride(info, CalculateLevelBytes(sizes, num_levels));
    const size_t subresource_size = sizes[level];

    for (int32_t layer = 0; layer < info.resources.layers; ++layer)
    {
        const std::span<const uint8_t> src = input.subspan(host_offset);
        struct SwizzleCtx
        {
            std::span<const uint8_t> src;
            uint32_t bytes_per_block;
            Extent3D num_tiles;
            Extent3D block;
        };
        SwizzleCtx ctx{src, bytes_per_block, num_tiles, block};
        const auto swizzle_cb = [](uint8_t* dst, uint64_t dst_size, void* user) {
            const SwizzleCtx& c = *static_cast<const SwizzleCtx*>(user);
            SwizzleTexture(std::span<uint8_t>(dst, static_cast<size_t>(dst_size)), c.src,
                           c.bytes_per_block, c.num_tiles.width, c.num_tiles.height,
                           c.num_tiles.depth, c.block.height, c.block.depth);
        };
        // Zero-copy fast path: swizzle directly into guest RAM under the NCE write lock
        // when no page in this subresource has pending native CPU writes.
        if (!gpu_memory.TryRunInPlaceGpuReadback(gpu_addr + guest_offset, subresource_size,
                                                 swizzle_cb, &ctx))
        {
            tmp_buffer.resize_destructive(subresource_size);
            // Preserve untouched block-linear padding bytes before swizzling tiles into
            // tmp_buffer, then commit through WriteBlockForGpuReadback to merge CPU writes.
            gpu_memory.ReadBlockUnsafe(gpu_addr + guest_offset, tmp_buffer.data(), subresource_size);
            SwizzleTexture(std::span<uint8_t>(tmp_buffer.data(), subresource_size), src, bytes_per_block,
                           num_tiles.width, num_tiles.height, num_tiles.depth, block.height,
                           block.depth);
            gpu_memory.WriteBlockForGpuReadback(gpu_addr + guest_offset, tmp_buffer.data(),
                                                subresource_size);
        }

        host_offset += host_bytes_per_layer;
        guest_offset += layer_stride;
    }
    ASSERT(host_offset - copy.buffer_offset == copy.buffer_size);
}

[[nodiscard]] Extent3D ScaleExtent(Extent3D size, ImageType type,
                                   const Settings::ResolutionScalingInfo& resolution) {
    size.width = resolution.ScaleUp(size.width);
    if (type == ImageType::e2D) {
        size.height = resolution.ScaleUp(size.height);
    }
    return size;
}

} // Anonymous namespace

uint32_t CalculateGuestSizeInBytes(const ImageInfo & info) noexcept
{
    if (info.type == ImageType::Buffer)
    {
        return info.size.width * BytesPerBlock(info.format);
    }
    if (info.type == ImageType::Linear)
    {
        return info.pitch * Common::DivCeil(info.size.height, DefaultBlockHeight(info.format));
    }
    if (info.resources.layers > 1)
    {
        ASSERT(info.layer_stride != 0);
        // The last layer ends with its own data. A render target on one mip level of an array spaces
        // its layers like the whole array: a full stride from there goes past the end of the array,
        // over memory the game uses for something else.
        const uint32_t layer_size = CalculateLayerSize(info);
        return GuestLayerStride(info, layer_size) * (info.resources.layers - 1) + layer_size;
    }
    else
    {
        return CalculateLayerSize(info);
    }
}

uint32_t CalculateUnswizzledSizeBytes(const ImageInfo & info) noexcept
{
    if (info.type == ImageType::Buffer)
    {
        return info.size.width * BytesPerBlock(info.format);
    }
    if (info.type == ImageType::Linear)
    {
        return info.pitch * Common::DivCeil(info.size.height, DefaultBlockHeight(info.format));
    }
    const Extent2D tile_size = DefaultBlockSize(info.format);
    return NumBlocksPerLayer(info, tile_size) * info.resources.layers * BytesPerBlock(info.format);
}

uint32_t CalculateConvertedSizeBytes(const ImageInfo & info) noexcept
{
    if (info.type == ImageType::Buffer)
    {
        return info.size.width * BytesPerBlock(info.format);
    }
    static constexpr Extent2D TILE_SIZE{1, 1};
    if (IsPixelFormatASTC(info.format) && videoSettings.astc_recompression !=
                                              AstcRecompression::Uncompressed)
    {
        const uint32_t bpp_div =
            videoSettings.astc_recompression == AstcRecompression::Bc1 ? 2
                                                                       : 1;
        // NumBlocksPerLayer doesn't account for this correctly, so we have to do it manually.
        uint32_t output_size = 0;
        for (int32_t i = 0; i < info.resources.levels; i++)
        {
            const Extent3D mip_size = AdjustMipSize(info.size, i);
            const uint32_t plane_dim =
                Common::AlignUp(mip_size.width, 4U) * Common::AlignUp(mip_size.height, 4U);
            output_size += (plane_dim * info.size.depth * info.resources.layers) / bpp_div;
        }
        return output_size;
    }
    return NumBlocksPerLayer(info, TILE_SIZE) * info.resources.layers *
           ConvertedBytesPerBlock(info.format);
}

uint32_t CalculateLayerStride(const ImageInfo & info) noexcept
{
    ASSERT(info.type != ImageType::Linear);
    const uint32_t layer_size = CalculateLayerSize(info);
    const Extent3D size = info.size;
    const Extent3D block = info.block;
    const uint32_t tile_size_y = DefaultBlockHeight(info.format);
    return AlignLayerSize(layer_size, size, block, tile_size_y, info.tile_width_spacing);
}

uint32_t CalculateLayerSize(const ImageInfo & info) noexcept
{
    ASSERT(info.type != ImageType::Linear);
    return CalculateLevelOffset(info.format, info.size, info.block, info.tile_width_spacing,
                                info.resources.levels);
}

LevelArray CalculateMipLevelOffsets(const ImageInfo & info) noexcept
{
    if (info.type == ImageType::Linear)
    {
        return {};
    }
    ASSERT(info.resources.levels <= static_cast<int32_t>(MAX_MIP_LEVELS));
    const LevelInfo level_info = MakeLevelInfo(info);
    LevelArray offsets{};
    uint32_t offset = 0;
    for (int32_t level = 0; level < info.resources.levels; ++level)
    {
        offsets[level] = offset;
        offset += CalculateLevelSize(level_info, level);
    }
    return offsets;
}

LevelArray CalculateMipLevelSizes(const ImageInfo & info) noexcept
{
    const uint32_t num_levels = info.resources.levels;
    const LevelInfo level_info = MakeLevelInfo(info);
    LevelArray sizes{};
    for (uint32_t level = 0; level < num_levels; ++level)
    {
        sizes[level] = CalculateLevelSize(level_info, level);
    }
    return sizes;
}

boost::container::small_vector<uint32_t, 16> CalculateSliceOffsets(const ImageInfo & info)
{
    ASSERT(info.type == ImageType::e3D);
    boost::container::small_vector<uint32_t, 16> offsets;
    offsets.reserve(NumSlices(info));

    const LevelInfo level_info = MakeLevelInfo(info);
    uint32_t mip_offset = 0;
    for (int32_t level = 0; level < info.resources.levels; ++level)
    {
        const Extent3D tile_shift = TileShift(level_info, level);
        const Extent3D tiles = LevelTiles(level_info, level);
        const uint32_t gob_size_shift = tile_shift.height + GOB_SIZE_SHIFT;
        const uint32_t slice_size = (tiles.width * tiles.height) << gob_size_shift;
        const uint32_t z_mask = (1U << tile_shift.depth) - 1;
        const uint32_t depth = AdjustMipSize(info.size.depth, level);
        for (uint32_t slice = 0; slice < depth; ++slice)
        {
            const uint32_t z_low = slice & z_mask;
            const uint32_t z_high = slice & ~z_mask;
            offsets.push_back(mip_offset + (z_low << gob_size_shift) + (z_high * slice_size));
        }
        mip_offset += CalculateLevelSize(level_info, level);
    }
    return offsets;
}

boost::container::small_vector<SubresourceBase, 16> CalculateSliceSubresources(
    const ImageInfo & info)
{
    ASSERT(info.type == ImageType::e3D);
    boost::container::small_vector<SubresourceBase, 16> subresources;
    subresources.reserve(NumSlices(info));
    for (int32_t level = 0; level < info.resources.levels; ++level)
    {
        const int32_t depth = AdjustMipSize(info.size.depth, level);
        for (int32_t slice = 0; slice < depth; ++slice)
        {
            subresources.emplace_back(SubresourceBase{
                .level = level,
                .layer = slice,
            });
        }
    }
    return subresources;
}

uint32_t CalculateLevelStrideAlignment(const ImageInfo & info, uint32_t level)
{
    const Extent2D tile_size = DefaultBlockSize(info.format);
    const Extent3D level_size = AdjustMipSize(info.size, level);
    const Extent3D num_tiles = AdjustTileSize(level_size, tile_size);
    const Extent3D block = AdjustMipBlockSize(num_tiles, info.block, level, info.resources.levels);
    const uint32_t bpp_log2 = BytesPerBlockLog2(info.format);
    return StrideAlignment(num_tiles, block, bpp_log2, info.tile_width_spacing);
}

PixelFormat PixelFormatFromTIC(const TICEntry & config) noexcept
{
    return PixelFormatFromTextureInfo(config.format, config.r_type, config.g_type, config.b_type,
                                      config.a_type, config.srgb_conversion);
}

ImageViewType RenderTargetImageViewType(const ImageInfo & info) noexcept
{
    switch (info.type)
    {
    case ImageType::e2D:
        return info.resources.layers > 1 ? ImageViewType::e2DArray : ImageViewType::e2D;
    case ImageType::e3D:
        return ImageViewType::e2DArray;
    case ImageType::Linear:
        return ImageViewType::e2D;
    default:
        UNIMPLEMENTED_MSG("Unimplemented image type={}", static_cast<int>(info.type));
        return ImageViewType{};
    }
}

boost::container::small_vector<ImageCopy, 16> MakeShrinkImageCopies(const ImageInfo & dst,
                                                                    const ImageInfo & src,
                                                                    SubresourceBase base,
                                                                    uint32_t up_scale, uint32_t down_shift)
{
    ASSERT(dst.resources.levels >= src.resources.levels);

    const bool is_dst_3d = dst.type == ImageType::e3D;
    if (is_dst_3d)
    {
        // A single 2D plane can populate one slice of a volume. The destination
        // slice is carried by base.layer and becomes dst_offset.z below.
        const bool is_single_2d_slice = src.type == ImageType::e2D &&
                                        src.size.depth == 1 && src.resources.layers == 1;
        ASSERT(src.type == ImageType::e3D || is_single_2d_slice);
        ASSERT(src.resources.levels == 1);
    }
    const bool both_2d{src.type == ImageType::e2D && dst.type == ImageType::e2D};
    boost::container::small_vector<ImageCopy, 16> copies;
    copies.reserve(src.resources.levels);
    for (int32_t level = 0; level < src.resources.levels; ++level)
    {
        ImageCopy & copy = copies.emplace_back();
        copy.src_subresource = SubresourceLayers{
            .base_level = level,
            .base_layer = 0,
            .num_layers = src.resources.layers,
        };
        copy.dst_subresource = SubresourceLayers{
            .base_level = base.level + level,
            .base_layer = is_dst_3d ? 0 : base.layer,
            .num_layers = is_dst_3d ? 1 : src.resources.layers,
        };
        copy.src_offset = Offset3D{
            .x = 0,
            .y = 0,
            .z = 0,
        };
        copy.dst_offset = Offset3D{
            .x = 0,
            .y = 0,
            .z = is_dst_3d ? base.layer : 0,
        };
        const Extent3D mip_size = AdjustMipSize(dst.size, base.level + level);
        copy.extent = AdjustSamplesSize(mip_size, dst.num_samples);
        if (is_dst_3d)
        {
            copy.extent.depth = src.size.depth;
        }
        copy.extent.width = std::max<uint32_t>((copy.extent.width * up_scale) >> down_shift, 1);
        if (both_2d)
        {
            copy.extent.height = std::max<uint32_t>((copy.extent.height * up_scale) >> down_shift, 1);
        }
    }
    return copies;
}

boost::container::small_vector<ImageCopy, 16> MakeReinterpretImageCopies(const ImageInfo & src,
                                                                         uint32_t up_scale,
                                                                         uint32_t down_shift)
{
    boost::container::small_vector<ImageCopy, 16> copies;
    copies.reserve(src.resources.levels);
    const bool is_3d = src.type == ImageType::e3D;
    for (int32_t level = 0; level < src.resources.levels; ++level)
    {
        ImageCopy & copy = copies.emplace_back();
        copy.src_subresource = SubresourceLayers{
            .base_level = level,
            .base_layer = 0,
            .num_layers = src.resources.layers,
        };
        copy.dst_subresource = SubresourceLayers{
            .base_level = level,
            .base_layer = 0,
            .num_layers = src.resources.layers,
        };
        copy.src_offset = Offset3D{
            .x = 0,
            .y = 0,
            .z = 0,
        };
        copy.dst_offset = Offset3D{
            .x = 0,
            .y = 0,
            .z = 0,
        };
        const Extent3D mip_size = AdjustMipSize(src.size, level);
        copy.extent = AdjustSamplesSize(mip_size, src.num_samples);
        if (is_3d)
        {
            copy.extent.depth = src.size.depth;
        }
        copy.extent.width = std::max<uint32_t>((copy.extent.width * up_scale) >> down_shift, 1);
        copy.extent.height = std::max<uint32_t>((copy.extent.height * up_scale) >> down_shift, 1);
    }
    return copies;
}

bool IsValidEntry(const Tegra::MemoryManager & gpu_memory, const TICEntry & config)
{
    const GPUVAddr address = config.Address();
    if (address == 0)
    {
        return false;
    }
    if (address >= (1ULL << 40))
    {
        return false;
    }
    if (gpu_memory.GpuToCpuAddress(address).has_value())
    {
        return true;
    }
    const ImageInfo info{config};
    const size_t guest_size_bytes = CalculateGuestSizeInBytes(info);
    return gpu_memory.GpuToCpuAddress(address, guest_size_bytes).has_value();
}

uint32_t HostRowScale(const ImageInfo & info, uint32_t max_dimension) noexcept
{
    if (info.type != ImageType::Linear || info.size.height <= max_dimension ||
        info.resources.levels != 1 || info.resources.layers != 1 || info.num_samples != 1 ||
        DefaultBlockHeight(info.format) != 1 ||
        info.pitch < uint64_t{info.size.width} * BytesPerBlock(info.format))
    {
        return 1;
    }
    return Common::DivCeil(info.size.height, max_dimension);
}

bool FitsHostImage(const ImageInfo & info, uint32_t max_dimension) noexcept
{
    if (info.type == ImageType::Buffer)
    {
        return true;
    }
    if (info.type == ImageType::Linear)
    {
        // The sizes in bytes are 32 bit values: one that wraps around passes for a small image
        const uint64_t guest_bytes =
            uint64_t{info.pitch} * Common::DivCeil(info.size.height, DefaultBlockHeight(info.format));
        const uint64_t expanded_bytes =
            IsPixelFormatExpanded(info.format)
                ? uint64_t{info.size.width} * info.size.height * ExpandedBytesPerTexel(info.format)
                : 0;
        if (std::max(guest_bytes, expanded_bytes) > std::numeric_limits<uint32_t>::max())
        {
            return false;
        }
    }
    const auto [samples_x, samples_y] = SamplesLog2(info.num_samples);
    return (info.size.width >> samples_x) <= max_dimension &&
           Common::DivCeil(info.size.height >> samples_y, HostRowScale(info, max_dimension)) <=
               max_dimension;
}

bool KeepsGuestRows(const ImageInfo & info, uint32_t max_dimension) noexcept
{
    return FitsHostImage(info, max_dimension) && HostRowScale(info, max_dimension) == 1;
}

void ReduceImageRows(std::span<const uint8_t> input, const ImageInfo & info, uint32_t scale,
                     std::span<uint8_t> output, std::span<BufferImageCopy> copies)
{
    ASSERT(copies.size() == 1);
    BufferImageCopy & copy = copies.front();
    const size_t bytes_per_texel = BytesPerBlock(info.format);
    const size_t stride = copy.buffer_row_length * bytes_per_texel;
    const size_t row_bytes = info.size.width * bytes_per_texel;
    const uint32_t host_rows = Common::DivCeil(info.size.height, scale);
    // Only formats made of normalized bytes can be averaged byte by byte
    const bool average = info.format == PixelFormat::R8_UNORM ||
                         info.format == PixelFormat::R8G8_UNORM ||
                         info.format == PixelFormat::A8B8G8R8_UNORM ||
                         info.format == PixelFormat::B8G8R8A8_UNORM;
    ASSERT(row_bytes <= stride && stride * info.size.height <= input.size() &&
           row_bytes * host_rows <= output.size());
    for (uint32_t row = 0; row < host_rows; ++row)
    {
        const uint32_t first = row * scale;
        const uint32_t count = average ? std::min(scale, info.size.height - first) : 1;
        const uint8_t * const src = input.data() + first * stride;
        uint8_t * const dst = output.data() + row * row_bytes;
        if (count == 1)
        {
            std::memmove(dst, src, row_bytes);
            continue;
        }
        for (size_t byte = 0; byte < row_bytes; ++byte)
        {
            uint32_t sum = count / 2;
            for (uint32_t index = 0; index < count; ++index)
            {
                sum += src[index * stride + byte];
            }
            dst[byte] = static_cast<uint8_t>(sum / count);
        }
    }
    copy.buffer_size = row_bytes * host_rows;
    copy.buffer_row_length = info.size.width;
    copy.buffer_image_height = host_rows;
    copy.image_extent.height = host_rows;
}

boost::container::small_vector<BufferImageCopy, 16> UnswizzleImage(Tegra::MemoryManager & gpu_memory,
                                                                   GPUVAddr gpu_addr,
                                                                   const ImageInfo & info,
                                                                   std::span<const uint8_t> input,
                                                                   std::span<uint8_t> output)
{
    const size_t guest_size_bytes = input.size_bytes();
    const uint32_t bpp_log2 = BytesPerBlockLog2(info.format);
    const Extent2D tile_size = DefaultBlockSize(info.format);
    const Extent3D size = info.size;

    if (info.type == ImageType::Linear)
    {
        ASSERT(output.size_bytes() >= guest_size_bytes);
        gpu_memory.ReadBlockUnsafe(gpu_addr, output.data(), guest_size_bytes);

        const uint32_t bytes_per_block = BytesPerBlock(info.format);
        uint32_t row_blocks = info.pitch / bytes_per_block;
        if (info.pitch % bytes_per_block != 0) [[unlikely]]
        {
            // A copy counts its row length in texels: 12 byte ones rarely fill the pitch exactly
            const uint32_t rows = Common::DivCeil(size.height, tile_size.height);
            row_blocks = std::min(row_blocks, Common::DivCeil(size.width, tile_size.width));
            const size_t row_bytes = size_t{row_blocks} * bytes_per_block;
            ASSERT(size_t{info.pitch} * rows <= output.size_bytes());
            for (uint32_t row = 1; row < rows; ++row)
            {
                std::memmove(output.data() + row * row_bytes,
                             output.data() + size_t{row} * info.pitch, row_bytes);
            }
        }
        return {{
            .buffer_offset = 0,
            .buffer_size = guest_size_bytes,
            .buffer_row_length = row_blocks * tile_size.width,
            .buffer_image_height = size.height,
            .image_subresource =
                {
                    .base_level = 0,
                    .base_layer = 0,
                    .num_layers = 1,
                },
            .image_offset = {0, 0, 0},
            .image_extent = size,
        }};
    }
    const LevelInfo level_info = MakeLevelInfo(info);
    const int32_t num_layers = info.resources.layers;
    const int32_t num_levels = info.resources.levels;
    const std::array level_sizes = CalculateLevelSizes(level_info, num_levels);
    const Extent2D gob = GobSize(bpp_log2, info.block.height, info.tile_width_spacing);
    const uint32_t layer_size = CalculateLevelBytes(level_sizes, num_levels);
    const uint32_t layer_stride = GuestLayerStride(info, layer_size);
    size_t guest_offset = 0;
    uint32_t host_offset = 0;
    boost::container::small_vector<BufferImageCopy, 16> copies(num_levels);

    for (int32_t level = 0; level < num_levels; ++level)
    {
        const Extent3D level_size = AdjustMipSize(size, level);
        const uint32_t num_blocks_per_layer = NumBlocks(level_size, tile_size);
        const uint32_t host_bytes_per_layer = num_blocks_per_layer << bpp_log2;
        copies[level] = BufferImageCopy{
            .buffer_offset = host_offset,
            .buffer_size = static_cast<size_t>(host_bytes_per_layer) * num_layers,
            .buffer_row_length = Common::AlignUp(level_size.width, tile_size.width),
            .buffer_image_height = Common::AlignUp(level_size.height, tile_size.height),
            .image_subresource =
                {
                    .base_level = level,
                    .base_layer = 0,
                    .num_layers = info.resources.layers,
                },
            .image_offset = {0, 0, 0},
            .image_extent = level_size,
        };
        const Extent3D num_tiles = AdjustTileSize(level_size, tile_size);
        const Extent3D block =
            AdjustMipBlockSize(num_tiles, level_info.block, level, level_info.num_levels);
        const uint32_t stride_alignment = StrideAlignment(num_tiles, info.block, gob, bpp_log2);
        size_t guest_layer_offset = 0;

        for (int32_t layer = 0; layer < info.resources.layers; ++layer)
        {
            const std::span<uint8_t> dst = output.subspan(host_offset);
            const std::span<const uint8_t> src = input.subspan(guest_offset + guest_layer_offset);
            UnswizzleTexture(dst, src, 1U << bpp_log2, num_tiles.width, num_tiles.height,
                             num_tiles.depth, block.height, block.depth, stride_alignment);
            guest_layer_offset += layer_stride;
            host_offset += host_bytes_per_layer;
        }
        guest_offset += level_sizes[level];
    }
    return copies;
}

namespace {
void AppendUnswizzleRows(UnswizzlePlan& plan, GPUVAddr gpu_addr, const ImageInfo& info, uint64_t begin,
                         uint64_t end) {
    // Port of Lichii 073b877965 (chunked staging uploads of large 2D images).
    const bool is_2d =
        info.type == ImageType::e2D && info.size.depth == 1 && info.block.depth == 0;
    const bool is_3d = info.type == ImageType::e3D && info.resources.layers == 1;
    if ((!is_2d && !is_3d) || info.num_samples != 1 || begin >= end) {
        plan.layout_valid = false;
        return;
    }
    const uint32_t bpp_log2 = BytesPerBlockLog2(info.format);
    plan.bpp_log2 = bpp_log2;
    const Extent2D tile_size = DefaultBlockSize(info.format);
    const LevelInfo level_info = MakeLevelInfo(info);
    const int32_t num_levels = info.resources.levels;
    const std::array level_sizes = CalculateLevelSizes(level_info, num_levels);
    const uint32_t layer_size = CalculateLevelBytes(level_sizes, num_levels);
    const uint32_t layer_stride = GuestLayerStride(info, layer_size);
    // Tiles across one GOB (64 bytes). A run of blocks is unswizzled as an image that many GOBs
    // wide: tile width spacing only pads the end of each block row.
    const uint32_t gob_tiles = 1U << (GOB_SIZE_X_SHIFT - bpp_log2);
    const uint32_t run_alignment = GOB_SIZE_X_SHIFT - bpp_log2;
    uint32_t level_offset = 0;
    // Copies need offsets that are multiples of the texel size, and of 4 for depth and stencil
    constexpr size_t host_alignment = 16;
    size_t host_offset = Common::AlignUp(plan.total_host_bytes, host_alignment);
    for (int32_t level = 0; level < num_levels; ++level) {
        const Extent3D level_size = AdjustMipSize(info.size, level);
        const Extent3D num_tiles = AdjustTileSize(level_size, tile_size);
        const Extent3D block =
            AdjustMipBlockSize(num_tiles, level_info.block, level, level_info.num_levels);
        // Each block (one GOB wide, GOB height << block height tall, 1 << block depth deep) is
        // contiguous, and blocks are stored left to right, one block row (band) after the other,
        // then one group of slices after the other.
        const uint32_t rows_per_band = GOB_SIZE_Y << block.height;
        const uint32_t slices_per_group = 1U << block.depth;
        const uint32_t block_bytes = GOB_SIZE << (block.height + block.depth);
        const uint32_t bands_per_group = Common::DivCeil(num_tiles.height, rows_per_band);
        const uint32_t num_bands =
            bands_per_group * Common::DivCeil(num_tiles.depth, slices_per_group);
        if (num_bands == 0 || level_sizes[level] % num_bands != 0 ||
            (level_sizes[level] / num_bands) % block_bytes != 0) {
            plan.layout_valid = false;
            return;
        }
        const uint32_t band_bytes = level_sizes[level] / num_bands;
        const uint32_t blocks_per_band = band_bytes / block_bytes;
        // Whole bands without padding at their end follow each other in both layouts
        const bool can_join_bands =
            Common::DivCeil(num_tiles.width, gob_tiles) == blocks_per_band;
        if (is_3d && !can_join_bands) {
            // The size can count blocks larger than the ones the slices are stored in
            plan.layout_valid = false;
            return;
        }
        for (int32_t layer = 0; layer < info.resources.layers; ++layer) {
            const uint64_t segment_begin = static_cast<uint64_t>(layer) * layer_stride + level_offset;
            const uint64_t segment_end = segment_begin + level_sizes[level];
            if (end <= segment_begin || begin >= segment_end) {
                continue;
            }
            // Blocks [first_block, last_block) of this level and layer overlap the range.
            const uint64_t low = std::max(begin, segment_begin) - segment_begin;
            const uint64_t high = std::min(end, segment_end) - segment_begin;
            const uint64_t first_block = low / block_bytes;
            const uint64_t last_block = Common::DivCeil(high, uint64_t{block_bytes});
            uint32_t joined_bands = 1;
            for (uint32_t band = static_cast<uint32_t>(first_block / blocks_per_band);
                 band < num_bands && uint64_t{band} * blocks_per_band < last_block;
                 band += joined_bands) {
                const uint64_t band_first = uint64_t{band} * blocks_per_band;
                const uint32_t first =
                    static_cast<uint32_t>(std::max(first_block, band_first) - band_first);
                const uint32_t last = static_cast<uint32_t>(
                    std::min(last_block, band_first + blocks_per_band) - band_first);
                const uint32_t group = band / bands_per_group;
                const uint32_t group_band = band % bands_per_group;
                uint32_t joined_groups = 1;
                joined_bands = 1;
                if (can_join_bands && first == 0 && last == blocks_per_band) {
                    joined_bands = static_cast<uint32_t>(last_block / blocks_per_band) - band;
                    if (group_band == 0 && joined_bands > bands_per_group) {
                        joined_groups = joined_bands / bands_per_group;
                        joined_bands = joined_groups * bands_per_group;
                    } else {
                        joined_bands = std::min(joined_bands, bands_per_group - group_band);
                    }
                }
                const uint32_t first_tile = first * gob_tiles;
                if (first_tile >= num_tiles.width) {
                    continue; // only padding blocks past the width of the image
                }
                const uint32_t first_row = group_band * rows_per_band;
                const uint32_t tile_rows = std::min(joined_bands / joined_groups * rows_per_band,
                                                    num_tiles.height - first_row);
                const uint32_t first_slice = group * slices_per_group;
                const uint32_t slices =
                    std::min(joined_groups * slices_per_group, num_tiles.depth - first_slice);
                const uint32_t remaining_tiles = num_tiles.width - first_tile;
                const uint32_t num_blocks =
                    std::min(last - first, Common::DivCeil(remaining_tiles, gob_tiles));
                const uint32_t run_tiles = std::min(num_blocks * gob_tiles, remaining_tiles);
                const size_t guest_bytes = size_t{joined_bands} * num_blocks * block_bytes;
                const size_t host_bytes = (size_t{tile_rows} * run_tiles * slices) << bpp_log2;
                plan.runs.push_back(UnswizzleRowRun{
                    .src_addr = gpu_addr + segment_begin + uint64_t{band} * band_bytes +
                                uint64_t{first} * block_bytes,
                    .guest_bytes = guest_bytes,
                    .host_offset = host_offset,
                    .host_bytes = host_bytes,
                    .run_tiles = run_tiles,
                    .tile_rows = tile_rows,
                    .slices = slices,
                    .block = block,
                    .run_alignment = run_alignment,
                });
                const uint32_t x = first_tile * tile_size.width;
                const uint32_t y = first_row * tile_size.height;
                plan.copies.push_back(BufferImageCopy{
                    .buffer_offset = host_offset,
                    .buffer_size = host_bytes,
                    .buffer_row_length = run_tiles * tile_size.width,
                    .buffer_image_height = tile_rows * tile_size.height,
                    .image_subresource =
                        {
                            .base_level = level,
                            .base_layer = layer,
                            .num_layers = 1,
                        },
                    .image_offset = {static_cast<int32_t>(x), static_cast<int32_t>(y),
                                     static_cast<int32_t>(first_slice)},
                    .image_extent = {std::min(run_tiles * tile_size.width, level_size.width - x),
                                     std::min(tile_rows * tile_size.height, level_size.height - y),
                                     slices},
                });
                plan.total_host_bytes = host_offset + host_bytes;
                host_offset = Common::AlignUp(plan.total_host_bytes, host_alignment);
            }
        }
        level_offset += level_sizes[level];
    }
}

/// Joins the sorted ranges closer than a block: they can be in the same one, to copy once
template <typename Func>
void ForEachBlockSpan(const ImageInfo& info, std::span<const DirtyByteSpan> spans, Func&& func) {
    // The blocks of the smaller levels are never larger
    const uint32_t block_bytes = GOB_SIZE << (info.block.height + info.block.depth);
    for (size_t i = 0; i < spans.size();) {
        const uint32_t begin = spans[i].begin;
        uint32_t end = spans[i].end;
        while (++i < spans.size() && spans[i].begin - end < block_bytes) {
            end = spans[i].end;
        }
        func(begin, end);
    }
}
} // namespace

UnswizzlePlan PlanUnswizzleImageRows(GPUVAddr gpu_addr, const ImageInfo& info, uint64_t begin,
                                     uint64_t end) {
    UnswizzlePlan plan;
    AppendUnswizzleRows(plan, gpu_addr, info, begin, end);
    return plan;
}

UnswizzlePlan PlanUnswizzleImageSpans(GPUVAddr gpu_addr, const ImageInfo& info,
                                      std::span<const DirtyByteSpan> spans) {
    UnswizzlePlan plan;
    ForEachBlockSpan(info, spans, [&](uint32_t begin, uint32_t end) {
        AppendUnswizzleRows(plan, gpu_addr, info, begin, end);
    });
    return plan;
}

namespace {
/// What sorted ranges cover that other sorted ranges do not
std::vector<DirtyByteSpan> SubtractSpans(std::span<const DirtyByteSpan> spans,
                                         std::span<const DirtyByteSpan> removed) {
    std::vector<DirtyByteSpan> result;
    size_t first = 0;
    for (const DirtyByteSpan& span : spans) {
        while (first < removed.size() && removed[first].end <= span.begin) {
            ++first;
        }
        uint32_t begin = span.begin;
        // The last one can also overlap the next span
        for (size_t i = first; i < removed.size() && removed[i].begin < span.end; ++i) {
            if (removed[i].begin > begin) {
                result.push_back({begin, removed[i].begin});
            }
            begin = std::max(begin, removed[i].end);
        }
        if (begin < span.end) {
            result.push_back({begin, span.end});
        }
    }
    return result;
}

/// Copies always write whole blocks
DirtySpanTracker ExtendToBlocks(const ImageInfo& info, uint32_t guest_size_bytes,
                                const DirtySpanTracker& spans) {
    // A multiple of the blocks of the smaller levels
    const uint64_t block_bytes = uint64_t{GOB_SIZE} << (info.block.height + info.block.depth);
    DirtySpanTracker blocks;
    blocks.Clear();
    for (const DirtyByteSpan& span : spans.Spans()) {
        const uint64_t end = Common::AlignUp(uint64_t{span.end}, block_bytes);
        blocks.Add(static_cast<uint32_t>(Common::AlignDown(uint64_t{span.begin}, block_bytes)),
                   static_cast<uint32_t>(std::min<uint64_t>(end, guest_size_bytes)));
    }
    return blocks;
}
} // Anonymous namespace

SparseUploadPlan PlanSparseUpload(const ImageInfo& info, uint32_t guest_size_bytes,
                                  const DirtySpanTracker& changed,
                                  std::span<const DirtyByteSpan> mapped,
                                  const std::optional<std::vector<DirtyByteSpan>>& previous) {
    SparseUploadPlan plan;
    if (previous) {
        plan.cleared = SubtractSpans(*previous, mapped);
    } else if (mapped.empty() || mapped.front().begin != 0 ||
               mapped.front().end < guest_size_bytes) {
        // Fewer copies than one for each hole
        plan.cleared.push_back({0, guest_size_bytes});
    }
    if (!previous || changed.IsFull()) {
        plan.uploaded.assign(mapped.begin(), mapped.end());
        return plan;
    }
    // A clear also covers what shares a block with a hole
    DirtySpanTracker written = changed;
    for (const DirtyByteSpan& hole : plan.cleared) {
        written.Add(hole.begin, hole.end);
    }
    written = ExtendToBlocks(info, guest_size_bytes, written);
    for (const DirtyByteSpan& span : written.Spans()) {
        for (const DirtyByteSpan& part : mapped) {
            const uint32_t begin = std::max(span.begin, part.begin);
            const uint32_t end = std::min(span.end, part.end);
            if (begin < end) {
                plan.uploaded.push_back({begin, end});
            }
        }
    }
    return plan;
}

UnswizzlePlan PlanClearImageSpans(const ImageInfo& info, std::span<const DirtyByteSpan> spans) {
    // Limits the size of the buffer. A multiple of the size of every block.
    constexpr uint64_t max_step = 4ULL << 20;
    UnswizzlePlan plan;
    ForEachBlockSpan(info, spans, [&](uint64_t begin, uint64_t end) {
        while (begin < end) {
            const uint64_t step_end = std::min(Common::AlignDown(begin, max_step) + max_step, end);
            UnswizzlePlan step;
            AppendUnswizzleRows(step, 0, info, begin, step_end);
            plan.layout_valid &= step.layout_valid;
            for (BufferImageCopy& copy : step.copies) {
                copy.buffer_offset = 0;
                plan.total_host_bytes = std::max(plan.total_host_bytes, copy.buffer_size);
                plan.copies.push_back(copy);
            }
            begin = step_end;
        }
    });
    return plan;
}

boost::container::small_vector<BufferImageCopy, 16> PitchLinearRowCopies(
    const ImageInfo& info, std::span<const DirtyByteSpan> spans) {
    boost::container::small_vector<BufferImageCopy, 16> copies;
    const uint32_t bytes_per_block = BytesPerBlock(info.format);
    if (info.type != ImageType::Linear || info.pitch == 0 || info.pitch % bytes_per_block != 0 ||
        uint64_t{info.size.width} * bytes_per_block > info.pitch ||
        DefaultBlockWidth(info.format) != 1 || DefaultBlockHeight(info.format) != 1) {
        return copies;
    }
    const auto append = [&](uint32_t first_row, uint32_t last_row) {
        const size_t buffer_offset =
            copies.empty() ? 0 : copies.back().buffer_offset + copies.back().buffer_size;
        const uint32_t num_rows = last_row - first_row;
        copies.push_back(BufferImageCopy{
            .buffer_offset = buffer_offset,
            .buffer_size = size_t{num_rows} * info.pitch,
            .buffer_row_length = info.pitch / bytes_per_block,
            .buffer_image_height = num_rows,
            .image_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
            .image_offset = {0, static_cast<int32_t>(first_row), 0},
            .image_extent = {info.size.width, num_rows, 1},
        });
    };
    uint32_t first_row = 0;
    uint32_t last_row = 0;
    for (const DirtyByteSpan& span : spans) {
        const uint32_t span_first = span.begin / info.pitch;
        const uint32_t span_last =
            std::min(info.size.height, Common::DivCeil(span.end, info.pitch));
        if (span_first > last_row) {
            if (last_row > first_row) {
                append(first_row, last_row);
            }
            first_row = span_first;
        } else if (last_row == first_row) {
            first_row = span_first;
        }
        last_row = std::max(last_row, span_last);
    }
    if (last_row > first_row) {
        append(first_row, last_row);
    }
    return copies;
}

void ExecuteUnswizzlePlan(Tegra::MemoryManager& gpu_memory, const UnswizzlePlan& plan,
                          std::span<uint8_t> output, Common::ScratchBuffer<uint8_t>& scratch) {
    for (const UnswizzleRowRun& run : plan.runs) {
        const Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::UnsafeRead> guest(
            gpu_memory, run.src_addr, run.guest_bytes, &scratch);
        UnswizzleTexture(output.subspan(run.host_offset, run.host_bytes), guest,
                         1U << plan.bpp_log2, run.run_tiles, run.tile_rows, run.slices,
                         run.block.height, run.block.depth, run.run_alignment);
    }
}

void ConvertImage(std::span<const uint8_t> input, const ImageInfo & info, std::span<uint8_t> output,
                  std::span<BufferImageCopy> copies)
{
    uint32_t output_offset = 0;
    Common::ScratchBuffer<uint8_t> decode_scratch;

    const Extent2D tile_size = DefaultBlockSize(info.format);
    for (BufferImageCopy & copy : copies)
    {
        const uint32_t level = copy.image_subresource.base_level;
        const Extent3D mip_size = AdjustMipSize(info.size, level);
        ASSERT(copy.image_offset == Offset3D{});
        ASSERT(copy.image_subresource.base_layer == 0);
        ASSERT(copy.image_extent == mip_size);
        ASSERT(copy.buffer_row_length == Common::AlignUp(mip_size.width, tile_size.width));
        ASSERT(copy.buffer_image_height == Common::AlignUp(mip_size.height, tile_size.height));

        const std::span<const uint8_t> input_offset = input.subspan(copy.buffer_offset);
        copy.buffer_offset = output_offset;

        const AstcRecompression recompression_setting = videoSettings.astc_recompression;
        const bool astc = IsPixelFormatASTC(info.format);

        if (astc && recompression_setting == AstcRecompression::Uncompressed)
        {
            Tegra::Texture::ASTC::Decompress(
                input_offset, copy.image_extent.width, copy.image_extent.height,
                copy.image_subresource.num_layers * copy.image_extent.depth, tile_size.width,
                tile_size.height, output.subspan(output_offset), IsPixelFormatSRGB(info.format));

            output_offset += copy.image_extent.width * copy.image_extent.height *
                             copy.image_subresource.num_layers *
                             BytesPerBlock(PixelFormat::A8B8G8R8_UNORM);
        }
        else if (astc)
        {
            // BC1 uses 0.5 bytes per texel
            // BC3 and BC7 use 1 byte per texel
            void (*const compress)(std::span<const uint8_t>, uint32_t, uint32_t, uint32_t, std::span<uint8_t>) =
                recompression_setting == AstcRecompression::Bc1   ? Tegra::Texture::BCN::CompressBC1
                : recompression_setting == AstcRecompression::Bc3 ? Tegra::Texture::BCN::CompressBC3
                                                                  : Tegra::Texture::BCN::CompressBC7;
            const int bpp_div = recompression_setting == AstcRecompression::Bc1 ? 2 : 1;

            const uint32_t plane_dim = copy.image_extent.width * copy.image_extent.height;
            const uint32_t level_size = plane_dim * copy.image_extent.depth *
                                   copy.image_subresource.num_layers *
                                   BytesPerBlock(PixelFormat::A8B8G8R8_UNORM);
            decode_scratch.resize_destructive(level_size);

            Tegra::Texture::ASTC::Decompress(
                input_offset, copy.image_extent.width, copy.image_extent.height,
                copy.image_subresource.num_layers * copy.image_extent.depth, tile_size.width,
                tile_size.height, decode_scratch, IsPixelFormatSRGB(info.format));

            compress(decode_scratch, copy.image_extent.width, copy.image_extent.height,
                     copy.image_subresource.num_layers * copy.image_extent.depth,
                     output.subspan(output_offset));

            const uint32_t aligned_plane_dim = Common::AlignUp(copy.image_extent.width, 4) *
                                          Common::AlignUp(copy.image_extent.height, 4);

            copy.buffer_size =
                (aligned_plane_dim * copy.image_extent.depth * copy.image_subresource.num_layers) /
                bpp_div;
            output_offset += static_cast<uint32_t>(copy.buffer_size);
        }
        else if (IsPixelFormatExpanded(info.format))
        {
            ExpandPixelFormat(input_offset, output.subspan(output_offset), copy, info.format);
            copy.buffer_size = size_t{copy.image_extent.width} * copy.image_extent.height *
                               copy.image_extent.depth * copy.image_subresource.num_layers *
                               ConvertedBytesPerBlock(info.format);
            output_offset += static_cast<uint32_t>(copy.buffer_size);
        }
        else
        {
            DecompressBCn(input_offset, output.subspan(output_offset), copy, info.format);
            output_offset += copy.image_extent.width * copy.image_extent.height *
                             copy.image_subresource.num_layers *
                             ConvertedBytesPerBlock(info.format);
        }

        // The decoders above need those of the input. A copy of blocks takes whole ones.
        const uint32_t output_alignment =
            astc && recompression_setting != AstcRecompression::Uncompressed ? 4 : 1;
        copy.buffer_row_length = Common::AlignUp(mip_size.width, output_alignment);
        copy.buffer_image_height = Common::AlignUp(mip_size.height, output_alignment);
    }
}

boost::container::small_vector<BufferImageCopy, 16> FullDownloadCopies(const ImageInfo & info)
{
    const Extent3D size = info.size;
    const uint32_t bytes_per_block = BytesPerBlock(info.format);
    if (info.type == ImageType::Linear)
    {
        ASSERT(info.pitch % bytes_per_block == 0);
        return {{
            .buffer_offset = 0,
            .buffer_size = static_cast<size_t>(info.pitch) * size.height,
            .buffer_row_length = info.pitch / bytes_per_block,
            .buffer_image_height = size.height,
            .image_subresource =
                {
                    .base_level = 0,
                    .base_layer = 0,
                    .num_layers = 1,
                },
            .image_offset = {0, 0, 0},
            .image_extent = size,
        }};
    }
    UNIMPLEMENTED_IF(info.tile_width_spacing > 0);

    const int32_t num_layers = info.resources.layers;
    const int32_t num_levels = info.resources.levels;
    const Extent2D tile_size = DefaultBlockSize(info.format);

    uint32_t host_offset = 0;

    boost::container::small_vector<BufferImageCopy, 16> copies(num_levels);
    for (int32_t level = 0; level < num_levels; ++level)
    {
        const Extent3D level_size = AdjustMipSize(size, level);
        const uint32_t num_blocks_per_layer = NumBlocks(level_size, tile_size);
        const uint32_t host_bytes_per_level = num_blocks_per_layer * bytes_per_block * num_layers;
        copies[level] = BufferImageCopy{
            .buffer_offset = host_offset,
            .buffer_size = host_bytes_per_level,
            .buffer_row_length = level_size.width,
            .buffer_image_height = level_size.height,
            .image_subresource =
                {
                    .base_level = level,
                    .base_layer = 0,
                    .num_layers = info.resources.layers,
                },
            .image_offset = {0, 0, 0},
            .image_extent = level_size,
        };
        host_offset += host_bytes_per_level;
    }
    return copies;
}

Extent3D MipSize(Extent3D size, uint32_t level)
{
    return AdjustMipSize(size, level);
}

Extent3D MipBlockSize(const ImageInfo & info, uint32_t level)
{
    const LevelInfo level_info = MakeLevelInfo(info);
    const Extent2D tile_size = DefaultBlockSize(info.format);
    const Extent3D level_size = AdjustMipSize(info.size, level);
    const Extent3D num_tiles = AdjustTileSize(level_size, tile_size);
    return AdjustMipBlockSize(num_tiles, level_info.block, level, level_info.num_levels);
}

boost::container::small_vector<SwizzleParameters, 16> FullUploadSwizzles(const ImageInfo & info)
{
    const Extent2D tile_size = DefaultBlockSize(info.format);
    if (info.type == ImageType::Linear)
    {
        return {SwizzleParameters{
            .num_tiles = AdjustTileSize(info.size, tile_size),
            .block = {},
            .buffer_offset = 0,
            .level = 0,
        }};
    }
    const LevelInfo level_info = MakeLevelInfo(info);
    const Extent3D size = info.size;
    const int32_t num_levels = info.resources.levels;

    uint32_t guest_offset = 0;
    boost::container::small_vector<SwizzleParameters, 16> params(num_levels);
    for (int32_t level = 0; level < num_levels; ++level)
    {
        const Extent3D level_size = AdjustMipSize(size, level);
        const Extent3D num_tiles = AdjustTileSize(level_size, tile_size);
        const Extent3D block =
            AdjustMipBlockSize(num_tiles, level_info.block, level, level_info.num_levels);
        params[level] = SwizzleParameters{
            .num_tiles = num_tiles,
            .block = block,
            .buffer_offset = guest_offset,
            .level = level,
        };
        guest_offset += CalculateLevelSize(level_info, level);
    }
    return params;
}

void SwizzleImage(Tegra::MemoryManager & gpu_memory, GPUVAddr gpu_addr, const ImageInfo & info,
                  std::span<const BufferImageCopy> copies, std::span<const uint8_t> memory,
                  Common::ScratchBuffer<uint8_t> & tmp_buffer)
{
    // Temporary opt-in profiling; remove after the NCE readback investigation.
    static const bool profile = std::getenv("NXEMU_NCE_READBACK_PROFILE") != nullptr;
    using Clock = std::chrono::steady_clock;
    const Clock::time_point started = profile ? Clock::now() : Clock::time_point{};
    const bool is_pitch_linear = info.type == ImageType::Linear;
    for (const BufferImageCopy & copy : copies)
    {
        if (is_pitch_linear)
        {
            SwizzlePitchLinearImage(gpu_memory, gpu_addr, info, copy, memory);
        }
        else
        {
            SwizzleBlockLinearImage(gpu_memory, gpu_addr, info, copy, memory, tmp_buffer);
        }
    }
    if (profile)
    {
        struct Stats
        {
            uint64_t calls{};
            uint64_t bytes{};
            double ms{};
        };
        using Key = std::array<uint64_t, 8>;
        static thread_local std::map<Key, Stats> stats;
        static thread_local Clock::time_point reported = Clock::now();
        const Clock::time_point now = Clock::now();
        const Key key{gpu_addr, info.size.width, info.size.height, info.size.depth,
                      BytesPerBlock(info.format), static_cast<uint64_t>(info.resources.layers),
                      static_cast<uint64_t>(info.resources.levels), static_cast<uint64_t>(info.format)};
        Stats & item = stats[key];
        ++item.calls;
        for (const BufferImageCopy & copy : copies)
            item.bytes += copy.buffer_size;
        item.ms += std::chrono::duration<double, std::milli>(now - started).count();
        if (now - reported >= std::chrono::seconds(5))
        {
            const double seconds = std::chrono::duration<double>(now - reported).count();
            for (const auto & [k, v] : stats)
            {
                std::fprintf(stderr, "[NCE-READBACK] interval=%.3f addr=%llx size=%llux%llux%llu bpb=%llu layers=%llu levels=%llu format=%llu calls=%llu MiB=%.3f ms=%.3f\n",
                             seconds, (unsigned long long)k[0], (unsigned long long)k[1],
                             (unsigned long long)k[2], (unsigned long long)k[3],
                             (unsigned long long)k[4], (unsigned long long)k[5],
                             (unsigned long long)k[6], (unsigned long long)k[7],
                             (unsigned long long)v.calls, static_cast<double>(v.bytes) / 1048576.0, v.ms);
            }
            stats.clear();
            reported = now;
        }
    }
}

bool IsBlockLinearSizeCompatible(const ImageInfo & lhs, const ImageInfo & rhs, uint32_t lhs_level,
                                 uint32_t rhs_level, bool strict_size) noexcept
{
    ASSERT(lhs.type != ImageType::Linear);
    ASSERT(rhs.type != ImageType::Linear);
    if (strict_size)
    {
        const Extent3D lhs_size = AdjustMipSize(lhs.size, lhs_level);
        const Extent3D rhs_size = AdjustMipSize(rhs.size, rhs_level);
        return lhs_size.width == rhs_size.width && lhs_size.height == rhs_size.height;
    }
    else
    {
        const Extent3D lhs_size = BlockLinearAlignedSize(lhs, lhs_level);
        const Extent3D rhs_size = BlockLinearAlignedSize(rhs, rhs_level);
        return lhs_size.width == rhs_size.width && lhs_size.height == rhs_size.height;
    }
}

bool IsBlockLinearSizeCompatibleBPPRelaxed(const ImageInfo & lhs, const ImageInfo & rhs,
                                           uint32_t lhs_level, uint32_t rhs_level) noexcept
{
    ASSERT(lhs.type != ImageType::Linear);
    ASSERT(rhs.type != ImageType::Linear);
    const uint32_t lhs_bpp = BytesPerBlock(lhs.format);
    const uint32_t rhs_bpp = BytesPerBlock(rhs.format);
    const Extent3D lhs_size = AdjustMipSize(lhs.size, lhs_level);
    const Extent3D rhs_size = AdjustMipSize(rhs.size, rhs_level);
    return Common::AlignUpLog2(lhs_size.width * lhs_bpp, GOB_SIZE_X_SHIFT) ==
               Common::AlignUpLog2(rhs_size.width * rhs_bpp, GOB_SIZE_X_SHIFT) &&
           Common::AlignUpLog2(lhs_size.height, GOB_SIZE_Y_SHIFT) ==
               Common::AlignUpLog2(rhs_size.height, GOB_SIZE_Y_SHIFT);
}

bool IsPitchLinearSameSize(const ImageInfo & lhs, const ImageInfo & rhs, bool strict_size) noexcept
{
    ASSERT(lhs.type == ImageType::Linear);
    ASSERT(rhs.type == ImageType::Linear);
    if (strict_size)
    {
        return lhs.size.width == rhs.size.width && lhs.size.height == rhs.size.height;
    }
    else
    {
        const Extent2D lhs_size = PitchLinearAlignedSize(lhs);
        const Extent2D rhs_size = PitchLinearAlignedSize(rhs);
        return lhs_size == rhs_size;
    }
}

std::optional<OverlapResult> ResolveOverlap(const ImageInfo & new_info, GPUVAddr gpu_addr,
                                            DAddr cpu_addr, const ImageBase & overlap,
                                            bool strict_size, bool broken_views, bool native_bgr)
{
    ASSERT(new_info.type != ImageType::Linear);
    ASSERT(overlap.info.type != ImageType::Linear);
    if (!IsLayerStrideCompatible(new_info, overlap.info))
    {
        return std::nullopt;
    }
    if (!IsViewCompatible(overlap.info.format, new_info.format, broken_views, native_bgr))
    {
        return std::nullopt;
    }
    if (gpu_addr == overlap.gpu_addr)
    {
        const std::optional solution = ResolveOverlapEqualAddress(new_info, overlap, strict_size);
        if (!solution)
        {
            return std::nullopt;
        }
        return OverlapResult{
            .gpu_addr = gpu_addr,
            .cpu_addr = cpu_addr,
            .resources = *solution,
        };
    }
    if (overlap.gpu_addr > gpu_addr)
    {
        return ResolveOverlapRightAddress(new_info, gpu_addr, cpu_addr, overlap, strict_size);
    }
    // if overlap.gpu_addr < gpu_addr
    return ResolveOverlapLeftAddress(new_info, gpu_addr, cpu_addr, overlap, strict_size);
}

bool IsLayerStrideCompatible(const ImageInfo & lhs, const ImageInfo & rhs)
{
    // If either of the layer strides is zero, we can assume they are compatible
    // These images generally come from rendertargets
    if (lhs.layer_stride == 0)
    {
        return true;
    }
    if (rhs.layer_stride == 0)
    {
        return true;
    }
    // It's definitely compatible if the layer stride matches
    if (lhs.layer_stride == rhs.layer_stride)
    {
        return true;
    }
    // Although we also have to compare for cases where it can be unaligned
    // This can happen if the image doesn't have layers, so the stride is not aligned
    if (lhs.maybe_unaligned_layer_stride == rhs.maybe_unaligned_layer_stride)
    {
        return true;
    }
    return false;
}

std::optional<SubresourceBase> FindSubresource(const ImageInfo & candidate, const ImageBase & image,
                                               GPUVAddr candidate_addr, RelaxedOptions options,
                                               bool broken_views, bool native_bgr)
{
    const std::optional<SubresourceBase> base = image.TryFindBase(candidate_addr);
    if (!base)
    {
        return std::nullopt;
    }
    const ImageInfo & existing = image.info;
    if (True(options & RelaxedOptions::Format))
    {
        // Format checking is relaxed, but we still have to check for matching bytes per block.
        // This avoids creating a view for blits on UE4 titles where formats with different bytes
        // per block are aliased.
        if (BytesPerBlock(existing.format) != BytesPerBlock(candidate.format))
        {
            return std::nullopt;
        }
    }
    else
    {
        // Format compatibility is not relaxed, ensure we are creating a view on a compatible format
        if (!IsViewCompatible(existing.format, candidate.format, broken_views, native_bgr))
        {
            return std::nullopt;
        }
    }
    if (!IsLayerStrideCompatible(existing, candidate))
    {
        return std::nullopt;
    }
    if (existing.type != candidate.type)
    {
        return std::nullopt;
    }
    if (False(options & RelaxedOptions::Samples) && existing.num_samples != candidate.num_samples)
    {
        return std::nullopt;
    }
    if (existing.resources.levels < candidate.resources.levels + base->level)
    {
        return std::nullopt;
    }
    if (existing.type == ImageType::e3D)
    {
        const uint32_t mip_depth = AdjustMipSize(existing.size.depth, base->level);
        if (mip_depth < candidate.size.depth + base->layer)
        {
            return std::nullopt;
        }
    }
    else if (existing.resources.layers < candidate.resources.layers + base->layer)
    {
        return std::nullopt;
    }
    const bool strict_size = False(options & RelaxedOptions::Size);
    if (!IsBlockLinearSizeCompatible(existing, candidate, base->level, 0, strict_size))
    {
        return std::nullopt;
    }
    // TODO: compare block sizes
    return base;
}

bool IsSubresource(const ImageInfo & candidate, const ImageBase & image, GPUVAddr candidate_addr,
                   RelaxedOptions options, bool broken_views, bool native_bgr)
{
    return FindSubresource(candidate, image, candidate_addr, options, broken_views, native_bgr)
        .has_value();
}

bool IsSubCopy(const ImageInfo & candidate, const ImageBase & image, GPUVAddr candidate_addr)
{
    const std::optional<SubresourceBase> base = image.TryFindBase(candidate_addr);
    if (!base)
    {
        return false;
    }
    const ImageInfo & existing = image.info;
    if (existing.resources.levels < candidate.resources.levels + base->level)
    {
        return false;
    }
    if (existing.type == ImageType::e3D)
    {
        const uint32_t mip_depth = AdjustMipSize(existing.size.depth, base->level);
        if (mip_depth < candidate.size.depth + base->layer)
        {
            return false;
        }
    }
    else
    {
        if (existing.resources.layers < candidate.resources.layers + base->layer)
        {
            return false;
        }
    }
    if (!IsBlockLinearSizeCompatibleBPPRelaxed(existing, candidate, base->level, 0))
    {
        return false;
    }
    return true;
}

void DeduceBlitImages(ImageInfo & dst_info, ImageInfo & src_info, const ImageBase * dst,
                      const ImageBase * src)
{
    const PixelFormat original_dst_format = dst_info.format;
    if (src && GetFormatType(src->info.format) != SurfaceType::ColorTexture)
    {
        src_info.format = src->info.format;
    }
    if (dst && GetFormatType(dst->info.format) != SurfaceType::ColorTexture)
    {
        dst_info.format = dst->info.format;
    }
    if (src && GetFormatType(src->info.format) != SurfaceType::ColorTexture)
    {
        dst_info.format = src->info.format;
    }
    if (dst && GetFormatType(dst->info.format) != SurfaceType::ColorTexture)
    {
        if (src)
        {
            if (GetFormatType(src->info.format) == SurfaceType::ColorTexture)
            {
                dst_info.format = original_dst_format;
            }
        }
        else
        {
            src_info.format = dst->info.format;
        }
    }
}

uint32_t MapSizeBytes(const ImageBase & image)
{
    if (True(image.flags & ImageFlagBits::AcceleratedUpload))
    {
        return image.guest_size_bytes;
    }
    else if (True(image.flags & ImageFlagBits::Converted))
    {
        return image.converted_size_bytes;
    }
    else
    {
        return image.unswizzled_size_bytes;
    }
}

ImageInfo ScaledImageInfo(const ImageInfo& info,
                          const Settings::ResolutionScalingInfo& resolution) {
    ImageInfo scaled = info;
    scaled.size = ScaleExtent(info.size, info.type, resolution);
    // A halved full chain has no room for its 1x1 level
    const uint32_t max_dimension =
        std::max({scaled.size.width, scaled.size.height, scaled.size.depth});
    scaled.resources.levels =
        std::min(info.resources.levels, static_cast<int32_t>(std::bit_width(max_dimension)));
    return scaled;
}

bool ScaledLevelsMatch(const ImageInfo& info, const Settings::ResolutionScalingInfo& resolution) {
    const ImageInfo scaled = ScaledImageInfo(info, resolution);
    for (int32_t level = 1; level < scaled.resources.levels; ++level) {
        const Extent3D scaled_guest_level =
            ScaleExtent(MipSize(info.size, level), info.type, resolution);
        if (MipSize(scaled.size, level) != scaled_guest_level) {
            return false;
        }
    }
    return true;
}

SubresourceRange ClampLevels(SubresourceRange range, int32_t num_levels) {
    range.extent.levels = std::min(range.extent.levels, num_levels - range.base.level);
    return range;
}

static_assert(CalculateLevelSize(LevelInfo{{1920, 1080, 1}, {0, 2, 0}, {1, 1}, 2, 0, 1}, 0) ==
              0x7f8000);
static_assert(CalculateLevelSize(LevelInfo{{32, 32, 1}, {0, 0, 4}, {1, 1}, 4, 0, 1}, 0) == 0x40000);

static_assert(CalculateLevelSize(LevelInfo{{128, 8, 1}, {0, 4, 0}, {1, 1}, 4, 0, 1}, 0) == 0x40000);

static_assert(CalculateLevelOffset(PixelFormat::R8_SINT, {1920, 1080, 1}, {0, 2, 0}, 0, 7) ==
              0x2afc00);
static_assert(CalculateLevelOffset(PixelFormat::ASTC_2D_12X12_UNORM, {8192, 4096, 1}, {0, 2, 0}, 0,
                                   12) == 0x50d200);

static_assert(CalculateLevelOffset(PixelFormat::A8B8G8R8_UNORM, {1024, 1024, 1}, {0, 4, 0}, 0, 0) ==
              0);
static_assert(CalculateLevelOffset(PixelFormat::A8B8G8R8_UNORM, {1024, 1024, 1}, {0, 4, 0}, 0, 1) ==
              0x400000);
static_assert(CalculateLevelOffset(PixelFormat::A8B8G8R8_UNORM, {1024, 1024, 1}, {0, 4, 0}, 0, 2) ==
              0x500000);
static_assert(CalculateLevelOffset(PixelFormat::A8B8G8R8_UNORM, {1024, 1024, 1}, {0, 4, 0}, 0, 3) ==
              0x540000);
static_assert(CalculateLevelOffset(PixelFormat::A8B8G8R8_UNORM, {1024, 1024, 1}, {0, 4, 0}, 0, 4) ==
              0x550000);
static_assert(CalculateLevelOffset(PixelFormat::A8B8G8R8_UNORM, {1024, 1024, 1}, {0, 4, 0}, 0, 5) ==
              0x554000);
static_assert(CalculateLevelOffset(PixelFormat::A8B8G8R8_UNORM, {1024, 1024, 1}, {0, 4, 0}, 0, 6) ==
              0x555000);
static_assert(CalculateLevelOffset(PixelFormat::A8B8G8R8_UNORM, {1024, 1024, 1}, {0, 4, 0}, 0, 7) ==
              0x555400);
static_assert(CalculateLevelOffset(PixelFormat::A8B8G8R8_UNORM, {1024, 1024, 1}, {0, 4, 0}, 0, 8) ==
              0x555600);
static_assert(CalculateLevelOffset(PixelFormat::A8B8G8R8_UNORM, {1024, 1024, 1}, {0, 4, 0}, 0, 9) ==
              0x555800);

constexpr uint32_t ValidateLayerSize(PixelFormat format, uint32_t width, uint32_t height, uint32_t block_height,
                                uint32_t tile_width_spacing, uint32_t level)
{
    const Extent3D size{width, height, 1};
    const Extent3D block{0, block_height, 0};
    const uint32_t offset = CalculateLevelOffset(format, size, block, tile_width_spacing, level);
    return AlignLayerSize(offset, size, block, DefaultBlockHeight(format), tile_width_spacing);
}

static_assert(ValidateLayerSize(PixelFormat::ASTC_2D_12X12_UNORM, 8192, 4096, 2, 0, 12) ==
              0x50d800);
static_assert(ValidateLayerSize(PixelFormat::A8B8G8R8_UNORM, 1024, 1024, 2, 0, 10) == 0x556000);
static_assert(ValidateLayerSize(PixelFormat::BC3_UNORM, 128, 128, 2, 0, 8) == 0x6000);

static_assert(ValidateLayerSize(PixelFormat::A8B8G8R8_UNORM, 518, 572, 4, 3, 1) == 0x190000,
              "Tile width spacing is not working");
static_assert(ValidateLayerSize(PixelFormat::BC5_UNORM, 1024, 1024, 3, 4, 11) == 0x160000,
              "Compressed tile width spacing is not working");

} // namespace VideoCommon
