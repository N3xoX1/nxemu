// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/asserts.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/engines/fast_copy.h"
#include "yuzu_video_core/engines/fermi_2d.h"
#include "yuzu_video_core/engines/sw_blitter/blitter.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/textures/decoders.h"

using VideoCore::Surface::BytesPerBlock;
using VideoCore::Surface::PixelFormatFromRenderTargetFormat;

namespace Tegra::Engines {

using namespace Texture;

Fermi2D::Fermi2D(MemoryManager& memory_manager_) : memory_manager{memory_manager_} {
    sw_blitter = std::make_unique<Blitter::SoftwareBlitEngine>(memory_manager);
    // Nvidia's OpenGL driver seems to assume these values
    regs.src.depth = 1;
    regs.dst.depth = 1;

    execution_mask.reset();
    execution_mask[FERMI2D_REG_INDEX(pixels_from_memory.src_y0) + 1] = true;
}

Fermi2D::~Fermi2D() = default;

void Fermi2D::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
}

void Fermi2D::CallMethod(uint32_t method, uint32_t method_argument, bool is_last_call) {
    if (method >= Regs::NUM_REGS) {
        LOG_ERROR(HW_GPU, "Invalid Fermi2D register 0x{:x}", method);
        return;
    }
    regs.reg_array[method] = method_argument;

    if (method == FERMI2D_REG_INDEX(pixels_from_memory.src_y0) + 1) {
        Blit();
    }
}

void Fermi2D::CallMultiMethod(uint32_t method, const uint32_t* base_start, uint32_t amount, uint32_t methods_pending) {
    for (uint32_t i = 0; i < amount; ++i) {
        CallMethod(method, base_start[i], methods_pending - i <= 1);
    }
}

void Fermi2D::ConsumeSinkImpl() {
    for (auto [method, value] : method_sink) {
        if (method < Regs::NUM_REGS) {
            regs.reg_array[method] = value;
        }
    }
    method_sink.clear();
}

VideoCommon::IR::BlitSurface Fermi2D::DecodeSurface(const Surface& surface) {
    return {surface.Address(), PixelFormatFromRenderTargetFormat(surface.format),
            surface.width, surface.height, surface.depth, surface.layer, surface.pitch,
            surface.block_width, surface.block_height, surface.block_depth,
            surface.linear == MemoryLayout::Pitch};
}

void Fermi2D::Blit() {
    LOG_DEBUG(HW_GPU, "called. source address=0x{:x}, destination address=0x{:x}", regs.src.Address(), regs.dst.Address());

    UNIMPLEMENTED_IF_MSG(regs.operation != Operation::SrcCopy, "Operation is not copy");
    UNIMPLEMENTED_IF_MSG(regs.dst.layer != 0, "Destination layer is not zero");
    UNIMPLEMENTED_IF_MSG(regs.clip_enable != 0, "Clipped blit enabled");

    const auto& args = regs.pixels_from_memory;
    constexpr int64_t null_derivative = 1ULL << 32;
    // The source has no layer register: a 3D source is read from its first slice,
    // which is what the texture cache and the software blitter do.
    Surface src = regs.src;
    // This slot of the source block is TWOD_INVALIDATE_TEXTURE_DATA_CACHE, not a layer.
    src.layer = 0;
    const uint32_t bytes_per_pixel = BytesPerBlock(PixelFormatFromRenderTargetFormat(src.format));
    // An empty surface has nothing to copy, and the texture cache cannot make an image of it
    // (Vulkan refuses a 0x0 image). A pitch surface takes its width from the pitch.
    const Surface& dst_surface = regs.dst;
    const uint32_t dst_bytes_per_pixel =
        BytesPerBlock(PixelFormatFromRenderTargetFormat(dst_surface.format));
    if (src.height == 0 || dst_surface.height == 0 ||
        (src.linear == MemoryLayout::Pitch ? src.pitch < bytes_per_pixel : src.width == 0) ||
        (dst_surface.linear == MemoryLayout::Pitch ? dst_surface.pitch < dst_bytes_per_pixel
                                                   : dst_surface.width == 0)) {
        LOG_DEBUG(HW_GPU, "Skipping a blit with an empty source or destination surface");
        return;
    }
    const bool delegate_to_gpu = src.width > 512 && src.height > 512 && bytes_per_pixel <= 8 &&
                                 src.format != regs.dst.format;

    int64_t srcX = args.src_x0;
    int64_t srcY = args.src_y0;
    if (args.sample_mode.origin == Origin::Corner) {
        srcX -= (args.du_dx >> 33) << 32;
        srcY -= (args.dv_dy >> 33) << 32;
    }

    Config config{
        .operation = regs.operation,
        .filter = args.sample_mode.filter,
        .must_accelerate =
            args.du_dx != null_derivative || args.dv_dy != null_derivative || delegate_to_gpu,
        .dst_x0 = args.dst_x0,
        .dst_y0 = args.dst_y0,
        .dst_x1 = args.dst_x0 + args.dst_width,
        .dst_y1 = args.dst_y0 + args.dst_height,
        .src_x0 = static_cast<int32_t>(srcX >> 32),
        .src_y0 = static_cast<int32_t>(srcY >> 32),
        .src_x1 = static_cast<int32_t>((srcX + args.du_dx * args.dst_width) >> 32),
        .src_y1 = static_cast<int32_t>((srcY + args.dv_dy * args.dst_height) >> 32),
    };

    const bool need_align_to_pitch =
        src.linear == Tegra::Engines::Fermi2D::MemoryLayout::Pitch &&
        static_cast<int32_t>(src.width) == config.src_x1 &&
        config.src_x1 > static_cast<int32_t>(src.pitch / bytes_per_pixel) && config.src_x0 > 0;
    if (need_align_to_pitch) {
        GPUVAddr address = src.Address() + config.src_x0 * bytes_per_pixel;
        src.addr_upper = static_cast<uint32_t>(address >> 32);
        src.addr_lower = static_cast<uint32_t>(address);
        src.width -= config.src_x0;
        config.src_x1 -= config.src_x0;
        config.src_x0 = 0;
    }

    memory_manager.FlushCaching();
    // A full, unscaled copy of identically laid-out guest surfaces without padding
    // is a byte copy.
    // Avoid deswizzling/reswizzling and allocating host textures when their data
    // is already authoritative in guest memory. GPU-modified surfaces still use
    // the texture-cache path below.
    const auto try_fast_copy = [&]() -> bool {
        const Surface& dst = regs.dst;
        if (regs.clip_enable != 0 || regs.color_key_enable != 0) {
            return false;
        }
        return TryFastGuestCopy(memory_manager, dst.Address(), src.Address(),
                                Fast2DCopySize(src, dst, config));
    };
    // Let the texture cache handle GPU-modified images first, irrespective of
    // GPU accuracy settings. Only optimize the software fallback.
    if (rasterizer->AccelerateSurfaceCopy(DecodeSurface(src), DecodeSurface(regs.dst), config) ||
        try_fast_copy()) {
        return;
    }
    sw_blitter->Blit(src, regs.dst, config);
}

} // namespace Tegra::Engines
