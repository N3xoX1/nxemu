// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <vector>

#include "common/scratch_buffer.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/engines/sw_blitter/blitter.h"
#include "yuzu_video_core/engines/sw_blitter/converter.h"
#include "yuzu_video_core/guest_memory.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/textures/decoders.h"

namespace Tegra {
class MemoryManager;
}

using VideoCore::Surface::BytesPerBlock;
using VideoCore::Surface::PixelFormatFromRenderTargetFormat;

namespace Tegra::Engines::Blitter {

using namespace Texture;

namespace {

constexpr size_t ir_components = 4;

void NearestNeighbor(std::span<const uint8_t> input, std::span<uint8_t> output, uint32_t src_width, uint32_t src_height,
                     uint32_t dst_width, uint32_t dst_height, size_t bpp) {
    const size_t dx_du = std::llround((static_cast<double>(src_width) / dst_width) * (1ULL << 32));
    const size_t dy_dv = std::llround((static_cast<double>(src_height) / dst_height) * (1ULL << 32));
    size_t src_y = 0;
    for (uint32_t y = 0; y < dst_height; y++) {
        size_t src_x = 0;
        for (uint32_t x = 0; x < dst_width; x++) {
            const size_t read_from = ((src_y * src_width + src_x) >> 32) * bpp;
            const size_t write_to = (size_t{y} * dst_width + x) * bpp;

            std::memcpy(&output[write_to], &input[read_from], bpp);
            src_x += dx_du;
        }
        src_y += dy_dv;
    }
}

void NearestNeighborFast(std::span<const float> input, std::span<float> output, uint32_t src_width,
                         uint32_t src_height, uint32_t dst_width, uint32_t dst_height) {
    const size_t dx_du = std::llround((static_cast<double>(src_width) / dst_width) * (1ULL << 32));
    const size_t dy_dv = std::llround((static_cast<double>(src_height) / dst_height) * (1ULL << 32));
    size_t src_y = 0;
    for (uint32_t y = 0; y < dst_height; y++) {
        size_t src_x = 0;
        for (uint32_t x = 0; x < dst_width; x++) {
            const size_t read_from = ((src_y * src_width + src_x) >> 32) * ir_components;
            const size_t write_to = (size_t{y} * dst_width + x) * ir_components;

            std::memcpy(&output[write_to], &input[read_from], sizeof(float) * ir_components);
            src_x += dx_du;
        }
        src_y += dy_dv;
    }
}

std::array<float, ir_components> BilinearSample(std::span<const float> x0_y0, std::span<const float> x1_y0,
                                              std::span<const float> x0_y1, std::span<const float> x1_y1,
                                              float weight_x, float weight_y) {
    std::array<float, ir_components> result{};
    for (size_t i = 0; i < ir_components; i++) {
        const float a = std::lerp(x0_y0[i], x1_y0[i], weight_x);
        const float b = std::lerp(x0_y1[i], x1_y1[i], weight_x);
        result[i] = std::lerp(a, b, weight_y);
    }
    return result;
}

void Bilinear(std::span<const float> input, std::span<float> output, size_t src_width,
              size_t src_height, size_t dst_width, size_t dst_height) {
    const float dx_du =
        dst_width > 1 ? static_cast<float>(src_width - 1) / static_cast<float>(dst_width - 1) : 0.f;
    const float dy_dv =
        dst_height > 1 ? static_cast<float>(src_height - 1) / static_cast<float>(dst_height - 1) : 0.f;
    for (uint32_t y = 0; y < dst_height; y++) {
        for (uint32_t x = 0; x < dst_width; x++) {
            const float x_low = std::floor(static_cast<float>(x) * dx_du);
            const float y_low = std::floor(static_cast<float>(y) * dy_dv);
            const float x_high = std::ceil(static_cast<float>(x) * dx_du);
            const float y_high = std::ceil(static_cast<float>(y) * dy_dv);
            const float weight_x = (static_cast<float>(x) * dx_du) - x_low;
            const float weight_y = (static_cast<float>(y) * dy_dv) - y_low;

            const auto read_src = [&](float in_x, float in_y) {
                const size_t read_from =
                    ((static_cast<size_t>(in_x) * src_width + static_cast<size_t>(in_y)) >> 32) *
                    ir_components;
                return std::span<const float>(&input[read_from], ir_components);
            };

            std::span<const float> x0_y0 = read_src(x_low, y_low);
            std::span<const float> x1_y0 = read_src(x_high, y_low);
            std::span<const float> x0_y1 = read_src(x_low, y_high);
            std::span<const float> x1_y1 = read_src(x_high, y_high);

            const std::array<float, ir_components> result = BilinearSample(x0_y0, x1_y0, x0_y1, x1_y1, weight_x, weight_y);

            const size_t write_to = (size_t{y} * dst_width + x) * ir_components;

            std::memcpy(&output[write_to], &result, sizeof(float) * ir_components);
        }
    }
}

template <bool unpack>
void ProcessPitchLinear(std::span<const uint8_t> input, std::span<uint8_t> output, size_t extent_x,
                        size_t extent_y, uint32_t pitch, uint32_t x0, uint32_t y0, size_t bpp) {
    const size_t base_offset = x0 * bpp;
    const size_t copy_size = extent_x * bpp;
    for (size_t y = 0; y < extent_y; y++) {
        const size_t first_offset = (y + y0) * pitch + base_offset;
        const size_t second_offset = y * extent_x * bpp;
        uint8_t* write_to = unpack ? &output[first_offset] : &output[second_offset];
        const uint8_t* read_from = unpack ? &input[second_offset] : &input[first_offset];
        std::memcpy(write_to, read_from, copy_size);
    }
}

// A staging image larger than this comes from broken registers
constexpr size_t MAX_BLIT_SIZE = size_t{4} << 30;

size_t SurfaceSize(const Fermi2D::Surface& surface, uint32_t bytes_per_pixel, int32_t x1, int32_t y1) {
    if (surface.linear == Fermi2D::MemoryLayout::BlockLinear) {
        return CalculateSize(true, bytes_per_pixel, surface.width, surface.height, surface.depth,
                             surface.block_height, surface.block_depth);
    }
    // The rectangle can end past the lines of the surface
    const size_t rectangle_end =
        size_t{surface.pitch} * static_cast<uint32_t>(y1 - 1) + size_t{static_cast<uint32_t>(x1)} * bytes_per_pixel;
    return std::max(size_t{surface.pitch} * surface.height, rectangle_end);
}

} // namespace

struct SoftwareBlitEngine::BlitEngineImpl {
    Common::ScratchBuffer<uint8_t> tmp_buffer;
    Common::ScratchBuffer<uint8_t> src_buffer;
    Common::ScratchBuffer<uint8_t> dst_buffer;
    Common::ScratchBuffer<float> intermediate_src;
    Common::ScratchBuffer<float> intermediate_dst;
    ConverterFactory converter_factory;
};

SoftwareBlitEngine::SoftwareBlitEngine(MemoryManager& memory_manager_)
    : memory_manager{memory_manager_} {
    impl = std::make_unique<BlitEngineImpl>();
}

SoftwareBlitEngine::~SoftwareBlitEngine() = default;

bool SoftwareBlitEngine::Blit(Fermi2D::Surface& src, Fermi2D::Surface& dst,
                              Fermi2D::Config& config) {
    const auto extent = [](int32_t begin, int32_t end) {
        return static_cast<uint32_t>(end) - static_cast<uint32_t>(begin);
    };
    // A corner origin moves the start of a reduced blit before the surface
    config.src_x0 = std::max(config.src_x0, 0);
    config.src_y0 = std::max(config.src_y0, 0);
    if (config.src_x1 < config.src_x0 || config.src_y1 < config.src_y0 ||
        config.dst_x1 < config.dst_x0 || config.dst_y1 < config.dst_y0 || config.dst_x0 < 0 ||
        config.dst_y0 < 0) {
        // Only the accelerated path draws mirrored blits, their extents wrap to 4 billion pixels here
        LOG_ERROR(HW_GPU, "Skipping blit from ({}, {})-({}, {}) to ({}, {})-({}, {})",
                  config.src_x0, config.src_y0, config.src_x1, config.src_y1, config.dst_x0,
                  config.dst_y0, config.dst_x1, config.dst_y1);
        return false;
    }
    const uint32_t src_extent_x = extent(config.src_x0, config.src_x1);
    const uint32_t src_extent_y = extent(config.src_y0, config.src_y1);

    const uint32_t dst_extent_x = extent(config.dst_x0, config.dst_x1);
    const uint32_t dst_extent_y = extent(config.dst_y0, config.dst_y1);
    if (src_extent_x == 0 || src_extent_y == 0 || dst_extent_x == 0 || dst_extent_y == 0) {
        // Nothing to copy, and the resampling would divide by zero
        return true;
    }
    const uint32_t src_bytes_per_pixel = BytesPerBlock(PixelFormatFromRenderTargetFormat(src.format));
    const uint32_t dst_bytes_per_pixel = BytesPerBlock(PixelFormatFromRenderTargetFormat(dst.format));
    const size_t src_size = SurfaceSize(src, src_bytes_per_pixel, config.src_x1, config.src_y1);
    const size_t dst_size = SurfaceSize(dst, dst_bytes_per_pixel, config.dst_x1, config.dst_y1);
    // Checked apart first, as the products below can wrap even in 64 bits
    if (uint64_t{src_extent_x} * src_extent_y > MAX_BLIT_SIZE ||
        uint64_t{dst_extent_x} * dst_extent_y > MAX_BLIT_SIZE ||
        size_t{src_extent_x} * src_extent_y * src_bytes_per_pixel > MAX_BLIT_SIZE ||
        size_t{dst_extent_x} * dst_extent_y * dst_bytes_per_pixel > MAX_BLIT_SIZE ||
        src_size > MAX_BLIT_SIZE || dst_size > MAX_BLIT_SIZE) {
        LOG_ERROR(HW_GPU, "Skipping a blit of {}x{} to {}x{} pixels", src_extent_x, src_extent_y,
                  dst_extent_x, dst_extent_y);
        return false;
    }

    Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::SafeRead> tmp_buffer(
        memory_manager, src.Address(), src_size, &impl->tmp_buffer);

    const size_t src_copy_size = size_t{src_extent_x} * src_extent_y * src_bytes_per_pixel;
    const size_t dst_copy_size = size_t{dst_extent_x} * dst_extent_y * dst_bytes_per_pixel;

    impl->src_buffer.resize_destructive(src_copy_size);

    const bool no_passthrough =
        src.format != dst.format || src_extent_x != dst_extent_x || src_extent_y != dst_extent_y;

    const auto conversion_phase_same_format = [&]() {
        NearestNeighbor(impl->src_buffer, impl->dst_buffer, src_extent_x, src_extent_y,
                        dst_extent_x, dst_extent_y, dst_bytes_per_pixel);
    };

    const auto conversion_phase_ir = [&]() {
        Converter* input_converter = impl->converter_factory.GetFormatConverter(src.format);
        impl->intermediate_src.resize_destructive((src_copy_size / src_bytes_per_pixel) *
                                                  ir_components);
        impl->intermediate_dst.resize_destructive((dst_copy_size / dst_bytes_per_pixel) *
                                                  ir_components);
        input_converter->ConvertTo(impl->src_buffer, impl->intermediate_src);

        if (config.filter != Fermi2D::Filter::Bilinear) {
            NearestNeighborFast(impl->intermediate_src, impl->intermediate_dst, src_extent_x,
                                src_extent_y, dst_extent_x, dst_extent_y);
        } else {
            Bilinear(impl->intermediate_src, impl->intermediate_dst, src_extent_x, src_extent_y,
                     dst_extent_x, dst_extent_y);
        }

        Converter* output_converter = impl->converter_factory.GetFormatConverter(dst.format);
        output_converter->ConvertFrom(impl->intermediate_dst, impl->dst_buffer);
    };

    // Do actual Blit

    impl->dst_buffer.resize_destructive(dst_copy_size);
    if (src.linear == Fermi2D::MemoryLayout::BlockLinear) {
        UnswizzleSubrect(impl->src_buffer, tmp_buffer, src_bytes_per_pixel, src.width, src.height,
                         src.depth, config.src_x0, config.src_y0, src_extent_x, src_extent_y,
                         src.block_height, src.block_depth, src_extent_x * src_bytes_per_pixel);
    } else {
        ProcessPitchLinear<false>(tmp_buffer, impl->src_buffer, src_extent_x, src_extent_y,
                                  src.pitch, config.src_x0, config.src_y0, src_bytes_per_pixel);
    }

    // Conversion Phase
    if (no_passthrough) {
        if (src.format != dst.format || config.filter == Fermi2D::Filter::Bilinear) {
            conversion_phase_ir();
        } else {
            conversion_phase_same_format();
        }
    } else {
        impl->dst_buffer.swap(impl->src_buffer);
    }

    Tegra::Memory::GpuGuestMemoryScoped<uint8_t, 
        GuestMemoryFlags::SafeReadWrite>
        tmp_buffer2(memory_manager, dst.Address(), dst_size, &impl->tmp_buffer);

    if (dst.linear == Fermi2D::MemoryLayout::BlockLinear) {
        SwizzleSubrect(tmp_buffer2, impl->dst_buffer, dst_bytes_per_pixel, dst.width, dst.height,
                       dst.depth, config.dst_x0, config.dst_y0, dst_extent_x, dst_extent_y,
                       dst.block_height, dst.block_depth, dst_extent_x * dst_bytes_per_pixel);
    } else {
        ProcessPitchLinear<true>(impl->dst_buffer, tmp_buffer2, dst_extent_x, dst_extent_y,
                                 dst.pitch, config.dst_x0, config.dst_y0,
                                 static_cast<size_t>(dst_bytes_per_pixel));
    }
    return true;
}

} // namespace Tegra::Engines::Blitter
