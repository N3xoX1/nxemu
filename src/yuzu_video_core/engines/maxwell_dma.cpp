// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <limits>
#include <optional>
#include <span>

#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/engines/algorithm.h"
#include "yuzu_common/assert_format.h"
#include "yuzu_common/logging/log.h"
#include "common/polyfill_ranges.h"
#include "yuzu_video_core/engines/dma_remap.h"
#include "yuzu_video_core/engines/fast_copy.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/maxwell_dma.h"
#include "yuzu_video_core/guest_memory.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/renderer_base.h"
#include "yuzu_video_core/textures/decoders.h"

namespace Tegra::Engines {

using namespace Texture;

// Expresses an identity remap in bytes, the unit of non-remapped transfers, for
// the lifetime of the object. Active() is false when the scaled values do not fit.
class IdentityRemapAsBytes {
public:
    explicit IdentityRemapAsBytes(MaxwellDMA::Regs& regs_)
        : regs{regs_}, line_length_in{regs.line_length_in}, src_params{regs.src_params},
          dst_params{regs.dst_params} {
        const uint32_t bpp = IdentityRemapBytesPerPixel(regs.remap_const);
        if (bpp == 0) {
            return;
        }
        uint32_t length = 0;
        DMA::Parameters src = src_params;
        DMA::Parameters dst = dst_params;
        if (!Scale(line_length_in, bpp, length) || !Scale(src, bpp) || !Scale(dst, bpp)) {
            return;
        }
        regs.line_length_in = length;
        regs.src_params = src;
        regs.dst_params = dst;
        regs.launch_dma.remap_enable.Assign(0);
        active = true;
    }

    ~IdentityRemapAsBytes() {
        if (active) {
            regs.line_length_in = line_length_in;
            regs.src_params = src_params;
            regs.dst_params = dst_params;
            regs.launch_dma.remap_enable.Assign(1);
        }
    }

    IdentityRemapAsBytes(const IdentityRemapAsBytes&) = delete;
    IdentityRemapAsBytes& operator=(const IdentityRemapAsBytes&) = delete;

    bool Active() const {
        return active;
    }

private:
    static bool Scale(uint32_t value, uint32_t bpp, uint32_t& out) {
        const uint64_t scaled = uint64_t{value} * bpp;
        out = static_cast<uint32_t>(scaled);
        return scaled <= std::numeric_limits<uint32_t>::max();
    }

    static bool Scale(DMA::Parameters& params, uint32_t bpp) {
        uint32_t width = 0;
        const uint64_t origin_x = uint64_t{params.origin.x} * bpp;
        if (!Scale(params.width, bpp, width) || origin_x > 0xFFFF) {
            return false;
        }
        params.width = width;
        params.origin.x.Assign(static_cast<uint32_t>(origin_x));
        return true;
    }

    MaxwellDMA::Regs& regs;
    const uint32_t line_length_in;
    const DMA::Parameters src_params;
    const DMA::Parameters dst_params;
    bool active = false;
};

namespace {

/// The slice of a volume a copy starts in. A layer the surface doesn't have is ignored.
uint32_t OriginZ(const DMA::Parameters& params) {
    return params.layer < params.depth ? params.layer : 0;
}

/// How many of `lines` lines, the first one at the origin, the surface has. Those past the bottom of
/// a slice go on in the next one.
uint32_t LinesInSurface(const DMA::Parameters& params, uint32_t lines) {
    if (params.origin.y >= params.height || params.depth == 0) {
        return 0;
    }
    const uint64_t available = uint64_t{params.height - params.origin.y} * (params.depth - OriginZ(params));
    return static_cast<uint32_t>(std::min(uint64_t{lines}, available));
}

GPUVAddr LineAddress(GPUVAddr base, int32_t pitch, uint32_t line) {
    return base + static_cast<uint64_t>(static_cast<int64_t>(pitch) * line);
}

uint64_t LinearToBlockLinearAddress(uint64_t address) {
    return (address & ~0x1f0ULL) | ((address & 0x40) >> 2) | ((address & 0x10) << 1) |
           ((address & 0x180) >> 1) | ((address & 0x20) << 3);
}

} // Anonymous namespace

MaxwellDMA::MaxwellDMA(MemoryManager& memory_manager_)
    : memory_manager{memory_manager_} {
    execution_mask.reset();
    execution_mask[offsetof(Regs, launch_dma) / sizeof(uint32_t)] = true;
}

MaxwellDMA::~MaxwellDMA() = default;

void MaxwellDMA::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
}

void MaxwellDMA::ConsumeSinkImpl() {
    for (auto [method, value] : method_sink) {
        if (method < NUM_REGS) {
            regs.reg_array[method] = value;
        }
    }
    method_sink.clear();
}

void MaxwellDMA::CallMethod(uint32_t method, uint32_t method_argument, bool is_last_call) {
    if (method >= NUM_REGS) {
        LOG_ERROR(HW_GPU, "Invalid MaxwellDMA register 0x{:x}", method);
        return;
    }

    regs.reg_array[method] = method_argument;

    if (method == offsetof(Regs, launch_dma) / sizeof(uint32_t)) {
        Launch();
    }
}

void MaxwellDMA::CallMultiMethod(uint32_t method, const uint32_t* base_start, uint32_t amount,
                                 uint32_t methods_pending) {
    for (uint32_t i = 0; i < amount; ++i) {
        CallMethod(method, base_start[i], methods_pending - i <= 1);
    }
}

void MaxwellDMA::Launch() {
    LOG_TRACE(HW_GPU, "DMA copy 0x{:x} -> 0x{:x}", static_cast<GPUVAddr>(regs.offset_in),
              static_cast<GPUVAddr>(regs.offset_out));

    // TODO(Subv): Perform more research and implement all features of this engine.
    const LaunchDMA& launch = regs.launch_dma;
    ASSERT(launch.interrupt_type == LaunchDMA::InterruptType::NONE);
    // A launch without a data transfer only releases the semaphore. The copy
    // registers still hold the values of an older launch, so do not copy.
    if (launch.data_transfer_type == LaunchDMA::DataTransferType::NONE) {
        ReleaseSemaphore();
        return;
    }
    // Copies run in order and complete before the next method is processed, so a
    // pipelined transfer behaves the same as a non-pipelined one here.

    // Identity remaps run as the plain byte copies they are; any other remap
    // takes the component-wise path.
    std::optional<IdentityRemapAsBytes> identity_remap;
    if (launch.remap_enable != 0) {
        identity_remap.emplace(regs);
        if (!identity_remap->Active()) {
            if (launch.multi_line_enable) {
                memory_manager.FlushCaching();
                CopyRemapped();
            } else {
                CopyRemappedLinear();
            }
            ReleaseSemaphore();
            return;
        }
    }

    if (launch.multi_line_enable) {
        const bool is_src_pitch = launch.src_memory_layout == LaunchDMA::MemoryLayout::PITCH;
        const bool is_dst_pitch = launch.dst_memory_layout == LaunchDMA::MemoryLayout::PITCH;
        memory_manager.FlushCaching();
        if (!is_src_pitch && !is_dst_pitch) {
            // If both the source and the destination are in block layout, assert.
            CopyBlockLinearToBlockLinear();
            ReleaseSemaphore();
            return;
        }

        if (is_src_pitch && is_dst_pitch) {
            for (uint32_t line = 0; line < regs.line_count; ++line) {
                const GPUVAddr source_line =
                    regs.offset_in + static_cast<size_t>(line) * regs.pitch_in;
                const GPUVAddr dest_line =
                    regs.offset_out + static_cast<size_t>(line) * regs.pitch_out;
                memory_manager.CopyBlock(dest_line, source_line, regs.line_length_in);
            }
        } else {
            if (!is_src_pitch && is_dst_pitch) {
                CopyBlockLinearToPitch();
            } else {
                CopyPitchToBlockLinear();
            }
        }
    } else {
        AccelerateDMAInterface& accelerate = rasterizer->AccessAccelerateDMA();
        memory_manager.FlushCaching();
        const GPUVAddr src_address = regs.offset_in;
        const GPUVAddr dst_address = regs.offset_out;
        const PTEKind src_kind = memory_manager.GetPageKind(src_address);
        const PTEKind dst_kind = memory_manager.GetPageKind(dst_address);
        const bool is_src_pitch = IsPitchKind(src_kind);
        const bool is_dst_pitch = IsPitchKind(dst_kind);
        // GOB address conversion preserves bits [3:0], so each 16-byte segment is
        // contiguous. Peel the two partial segments and keep an uncomplicated 16-byte
        // loop for the interior, including the fully aligned common case.
        const auto copy_gob_chunks = [&](GPUVAddr gob_address, auto&& copy_chunk) {
            const uint32_t length = regs.line_length_in;
            if (length == 0) {
                return;
            }
            read_buffer.resize_destructive(16);
            uint32_t offset{};
            const uint32_t misalignment = static_cast<uint32_t>(gob_address & 15U);
            if (misalignment != 0) {
                const uint32_t head = std::min<uint32_t>(16 - misalignment, length);
                copy_chunk(offset, head);
                offset = head;
            }
            const uint32_t aligned_end = offset + ((length - offset) & ~15U);
            for (; offset < aligned_end; offset += 16) {
                copy_chunk(offset, 16);
            }
            if (offset < length) {
                copy_chunk(offset, length - offset);
            }
        };
        if (!is_src_pitch && is_dst_pitch) {
            copy_gob_chunks(src_address, [&](uint32_t offset, uint32_t size) {
                Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::SafeRead> chunk(
                    memory_manager, LinearToBlockLinearAddress(src_address + offset), size,
                    &read_buffer);
                memory_manager.WriteBlockCached(dst_address + offset, chunk.data(), size);
            });
        } else if (is_src_pitch && !is_dst_pitch) {
            copy_gob_chunks(dst_address, [&](uint32_t offset, uint32_t size) {
                Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::SafeRead> chunk(
                    memory_manager, src_address + offset, size, &read_buffer);
                memory_manager.WriteBlockCached(
                    LinearToBlockLinearAddress(dst_address + offset), chunk.data(), size);
            });
        } else {
            if (!accelerate.BufferCopy({regs.offset_in, regs.offset_out, regs.line_length_in})) {
                // Snapshot the source before writing. GPU virtual ranges can alias physical
                // memory, and a direct guest span would otherwise memcpy overlapping bytes.
                read_buffer.resize_destructive(regs.line_length_in);
                memory_manager.ReadBlock(regs.offset_in, read_buffer.data(), regs.line_length_in);
                memory_manager.WriteBlockCached(regs.offset_out, read_buffer.data(),
                                                regs.line_length_in);
            }
        }
    }

    ReleaseSemaphore();
}

void MaxwellDMA::CopyBlockLinearToPitch() {
    UNIMPLEMENTED_IF(regs.launch_dma.remap_enable != 0);

    uint32_t bytes_per_pixel = 1;
    DMA::ImageOperand src_operand;
    src_operand.bytes_per_pixel = bytes_per_pixel;
    src_operand.params = DMA::DecodeLayout(regs.src_params);
    src_operand.address = regs.offset_in;

    DMA::BufferOperand dst_operand;
    dst_operand.pitch = static_cast<uint32_t>(std::abs(int64_t{regs.pitch_out}));
    dst_operand.width = regs.line_length_in;
    dst_operand.height = regs.line_count;
    dst_operand.address = regs.offset_out;
    DMA::ImageCopy copy_info{};
    copy_info.length_x = regs.line_length_in;
    copy_info.length_y = regs.line_count;
    AccelerateDMAInterface& accelerate = rasterizer->AccessAccelerateDMA();
    // The texture cache copies from the first slice, to lines that go up
    const uint32_t origin_z = OriginZ(regs.src_params);
    if (origin_z == 0 && regs.pitch_out >= 0 &&
        accelerate.ImageToBuffer(copy_info, src_operand, dst_operand)) {
        return;
    }

    UNIMPLEMENTED_IF(regs.src_params.block_size.width != 0);

    // Deswizzle the input and copy it over.
    const DMA::Parameters& src_params = regs.src_params;

    const bool is_remapping = regs.launch_dma.remap_enable != 0;

    const uint32_t num_remap_components = regs.remap_const.num_dst_components_minus_one + 1;
    const uint32_t remap_components_size = regs.remap_const.component_size_minus_one + 1;

    const uint32_t base_bpp = !is_remapping ? 1U : num_remap_components * remap_components_size;

    uint32_t width = src_params.width;
    uint32_t x_elements = regs.line_length_in;
    uint32_t x_offset = src_params.origin.x;
    uint32_t bpp_shift = 0U;
    if (!is_remapping) {
        bpp_shift = Common::FoldRight(
            4U, [](uint32_t x, uint32_t y) { return std::min(x, static_cast<uint32_t>(std::countr_zero(y))); },
            width, x_elements, x_offset, static_cast<uint32_t>(regs.offset_in));
        width >>= bpp_shift;
        x_elements >>= bpp_shift;
        x_offset >>= bpp_shift;
    }

    bytes_per_pixel = base_bpp << bpp_shift;
    const uint32_t height = src_params.height;
    const uint32_t depth = src_params.depth;
    const uint32_t block_height = src_params.block_size.height;
    const uint32_t block_depth = src_params.block_size.depth;
    const size_t src_size =
        CalculateSize(true, bytes_per_pixel, width, height, depth, block_height, block_depth);

    // Only the lines the surface has are written
    const uint32_t lines = LinesInSurface(src_params, regs.line_count);
    if (lines == 0) {
        return;
    }
    // A row can be wider than the pitch: the last one then ends past pitch * lines
    const uint64_t row_size = uint64_t{x_elements} * bytes_per_pixel;
    const uint64_t dst_size =
        uint64_t{dst_operand.pitch} * (lines - 1) + std::max<uint64_t>(dst_operand.pitch, row_size);
    if (dst_size > (std::numeric_limits<uint32_t>::max)() ||
        row_size * lines > (std::numeric_limits<uint32_t>::max)()) [[unlikely]] {
        LOG_ERROR(HW_GPU, "DMA image to pitch copy of {} bytes is too large", dst_size);
        return;
    }

    Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::SafeRead> tmp_read_buffer(
        memory_manager, src_operand.address, src_size, &read_buffer);
    if (regs.pitch_out < 0) {
        // Each line is below the one before
        const uint32_t row_pitch = static_cast<uint32_t>(row_size);
        intermediate_buffer.resize_destructive(row_size * lines);
        UnswizzleSubrect(intermediate_buffer, tmp_read_buffer, bytes_per_pixel, width, height,
                         depth, x_offset, src_params.origin.y, x_elements, lines, block_height,
                         block_depth, row_pitch, origin_z);
        for (uint32_t line = 0; line < lines; ++line) {
            memory_manager.WriteBlockCached(LineAddress(regs.offset_out, regs.pitch_out, line),
                                            intermediate_buffer.data() + size_t{line} * row_pitch,
                                            row_pitch);
        }
        return;
    }
    Tegra::Memory::GpuGuestMemoryScoped<uint8_t, GuestMemoryFlags::UnsafeReadCachedWrite>
        tmp_write_buffer(memory_manager, dst_operand.address, dst_size, &write_buffer);

    UnswizzleSubrect(tmp_write_buffer, tmp_read_buffer, bytes_per_pixel, width, height, depth,
                     x_offset, src_params.origin.y, x_elements, lines, block_height, block_depth,
                     dst_operand.pitch, origin_z);
}

void MaxwellDMA::CopyPitchToBlockLinear() {
    UNIMPLEMENTED_IF_MSG(regs.dst_params.block_size.width != 0, "Block width is not one");

    const bool is_remapping = regs.launch_dma.remap_enable != 0;
    const uint32_t num_remap_components = regs.remap_const.num_dst_components_minus_one + 1;
    const uint32_t remap_components_size = regs.remap_const.component_size_minus_one + 1;

    uint32_t bytes_per_pixel = 1;
    DMA::ImageOperand dst_operand;
    dst_operand.bytes_per_pixel = bytes_per_pixel;
    dst_operand.params = DMA::DecodeLayout(regs.dst_params);
    dst_operand.address = regs.offset_out;
    DMA::BufferOperand src_operand;
    src_operand.pitch = regs.pitch_in;
    src_operand.width = regs.line_length_in;
    src_operand.height = regs.line_count;
    src_operand.address = regs.offset_in;
    DMA::ImageCopy copy_info{};
    copy_info.length_x = regs.line_length_in;
    copy_info.length_y = regs.line_count;
    AccelerateDMAInterface& accelerate = rasterizer->AccessAccelerateDMA();
    // The texture cache copies to the first slice, from lines that go up
    const uint32_t origin_z = OriginZ(regs.dst_params);
    if (origin_z == 0 && regs.pitch_in >= 0 &&
        accelerate.BufferToImage(copy_info, src_operand, dst_operand)) {
        return;
    }

    const DMA::Parameters& dst_params = regs.dst_params;

    const uint32_t base_bpp = !is_remapping ? 1U : num_remap_components * remap_components_size;

    uint32_t width = dst_params.width;
    uint32_t x_elements = regs.line_length_in;
    uint32_t x_offset = dst_params.origin.x;
    uint32_t bpp_shift = 0U;
    if (!is_remapping) {
        bpp_shift = Common::FoldRight(
            4U, [](uint32_t x, uint32_t y) { return std::min(x, static_cast<uint32_t>(std::countr_zero(y))); },
            width, x_elements, x_offset, static_cast<uint32_t>(regs.offset_out));
        width >>= bpp_shift;
        x_elements >>= bpp_shift;
        x_offset >>= bpp_shift;
    }

    bytes_per_pixel = base_bpp << bpp_shift;
    const uint32_t height = dst_params.height;
    const uint32_t depth = dst_params.depth;
    const uint32_t block_height = dst_params.block_size.height;
    const uint32_t block_depth = dst_params.block_size.depth;
    const size_t dst_size =
        CalculateSize(true, bytes_per_pixel, width, height, depth, block_height, block_depth);
    const uint32_t lines = LinesInSurface(dst_params, regs.line_count);
    if (lines == 0) {
        return;
    }
    // A row can be wider than the pitch: the last one then ends past pitch * lines
    const uint64_t row_size = uint64_t{x_elements} * bytes_per_pixel;
    const uint64_t pitch = static_cast<uint64_t>(std::abs(int64_t{regs.pitch_in}));
    const uint64_t src_size = pitch * (lines - 1) + std::max(pitch, row_size);
    if (src_size > (std::numeric_limits<uint32_t>::max)() ||
        row_size * lines > (std::numeric_limits<uint32_t>::max)()) [[unlikely]] {
        LOG_ERROR(HW_GPU, "DMA pitch to image copy of {} bytes is too large", src_size);
        return;
    }

    GPUVAddr src_addr = regs.offset_in;
    GPUVAddr dst_addr = regs.offset_out;
    if (regs.pitch_in < 0) {
        // Each line is below the one before
        const uint32_t row_pitch = static_cast<uint32_t>(row_size);
        intermediate_buffer.resize_destructive(row_size * lines);
        for (uint32_t line = 0; line < lines; ++line) {
            memory_manager.ReadBlock(LineAddress(regs.offset_in, regs.pitch_in, line),
                                     intermediate_buffer.data() + size_t{line} * row_pitch,
                                     row_pitch);
        }
        Tegra::Memory::GpuGuestMemoryScoped<uint8_t, GuestMemoryFlags::SafeReadCachedWrite>
            tmp_write_buffer(memory_manager, dst_addr, dst_size, &write_buffer);
        SwizzleSubrect(tmp_write_buffer, intermediate_buffer, bytes_per_pixel, width, height, depth,
                       x_offset, dst_params.origin.y, x_elements, lines, block_height, block_depth,
                       row_pitch, origin_z);
        return;
    }
    Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::SafeRead> tmp_read_buffer(
        memory_manager, src_addr, src_size, &read_buffer);
    Tegra::Memory::GpuGuestMemoryScoped<uint8_t, GuestMemoryFlags::UnsafeReadCachedWrite>
        tmp_write_buffer(memory_manager, dst_addr, dst_size, &write_buffer);

    //  If the input is linear and the output is tiled, swizzle the input and copy it over.
    SwizzleSubrect(tmp_write_buffer, tmp_read_buffer, bytes_per_pixel, width, height, depth,
                   x_offset, dst_params.origin.y, x_elements, lines, block_height, block_depth,
                   static_cast<uint32_t>(pitch), origin_z);
}

void MaxwellDMA::CopyBlockLinearToBlockLinear() {
    UNIMPLEMENTED_IF(regs.src_params.block_size.width != 0);

    const bool is_remapping = regs.launch_dma.remap_enable != 0;

    if (!is_remapping) {
        const DMA::ImageCopy copy{.length_x = regs.line_length_in, .length_y = regs.line_count};
        const DMA::ImageOperand src_operand{
            .bytes_per_pixel = 1, .params = DMA::DecodeLayout(regs.src_params), .address = regs.offset_in};
        const DMA::ImageOperand dst_operand{
            .bytes_per_pixel = 1, .params = DMA::DecodeLayout(regs.dst_params), .address = regs.offset_out};
        if (rasterizer->AccessAccelerateDMA().ImageToImage(memory_manager, copy, src_operand,
                                                           dst_operand)) {
            return;
        }
        // Identical full guest layouts need no intermediate linear image. Only
        // copy allocation bytes when there is no GOB padding to preserve.
        const size_t size = DmaImageCopySize(copy, src_operand, dst_operand);
        if (size != 0 && regs.src_params.width % 64 == 0 &&
            regs.src_params.height % (8U << static_cast<uint32_t>(regs.src_params.block_size.height)) ==
                0 &&
            TryFastGuestCopy(memory_manager, regs.offset_out, regs.offset_in, size)) {
            return;
        }
    }

    // Deswizzle the input and copy it over.
    const DMA::Parameters& src = regs.src_params;
    const DMA::Parameters& dst = regs.dst_params;

    const uint32_t num_remap_components = regs.remap_const.num_dst_components_minus_one + 1;
    const uint32_t remap_components_size = regs.remap_const.component_size_minus_one + 1;

    const uint32_t base_bpp = !is_remapping ? 1U : num_remap_components * remap_components_size;

    uint32_t src_width = src.width;
    uint32_t dst_width = dst.width;
    uint32_t x_elements = regs.line_length_in;
    uint32_t src_x_offset = src.origin.x;
    uint32_t dst_x_offset = dst.origin.x;
    uint32_t bpp_shift = 0U;
    if (!is_remapping) {
        bpp_shift = Common::FoldRight(
            4U, [](uint32_t x, uint32_t y) { return std::min(x, static_cast<uint32_t>(std::countr_zero(y))); },
            src_width, dst_width, x_elements, src_x_offset, dst_x_offset,
            static_cast<uint32_t>(regs.offset_in), static_cast<uint32_t>(regs.offset_out));
        src_width >>= bpp_shift;
        dst_width >>= bpp_shift;
        x_elements >>= bpp_shift;
        src_x_offset >>= bpp_shift;
        dst_x_offset >>= bpp_shift;
    }

    const uint32_t bytes_per_pixel = base_bpp << bpp_shift;
    const size_t src_size = CalculateSize(true, bytes_per_pixel, src_width, src.height, src.depth,
                                          src.block_size.height, src.block_size.depth);
    const size_t dst_size = CalculateSize(true, bytes_per_pixel, dst_width, dst.height, dst.depth,
                                          dst.block_size.height, dst.block_size.depth);

    // Only the lines both surfaces have: the rest of the buffer would be old bytes
    const uint32_t lines = std::min(LinesInSurface(src, regs.line_count),
                               LinesInSurface(dst, regs.line_count));
    if (lines == 0) {
        return;
    }

    const uint32_t pitch = x_elements * bytes_per_pixel;
    const size_t mid_buffer_size = size_t{pitch} * lines;

    intermediate_buffer.resize_destructive(mid_buffer_size);

    Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::SafeRead> tmp_read_buffer(
        memory_manager, regs.offset_in, src_size, &read_buffer);
    Tegra::Memory::GpuGuestMemoryScoped<uint8_t, GuestMemoryFlags::SafeReadCachedWrite>
        tmp_write_buffer(memory_manager, regs.offset_out, dst_size, &write_buffer);

    UnswizzleSubrect(intermediate_buffer, tmp_read_buffer, bytes_per_pixel, src_width, src.height,
                     src.depth, src_x_offset, src.origin.y, x_elements, lines,
                     src.block_size.height, src.block_size.depth, pitch, OriginZ(src));

    SwizzleSubrect(tmp_write_buffer, intermediate_buffer, bytes_per_pixel, dst_width, dst.height,
                   dst.depth, dst_x_offset, dst.origin.y, x_elements, lines,
                   dst.block_size.height, dst.block_size.depth, pitch, OriginZ(dst));
}

void MaxwellDMA::CopyRemappedLinear() {
    const RemapConst& remap = regs.remap_const;
    const uint32_t dst_components = remap.num_dst_components_minus_one + 1;
    const size_t elements = regs.line_length_in;
    const size_t src_bytes = elements * RemapSrcBytesPerPixel(remap);
    const size_t dst_bytes = elements * RemapDstBytesPerPixel(remap);
    const std::array<RemapConst::Swizzle, 4> swizzle = RemapSwizzle(remap);

    // Filling every component with the same 32-bit constant is a buffer clear.
    bool uniform = remap.component_size_minus_one == 3 &&
                   (swizzle[0] == RemapConst::Swizzle::CONST_A ||
                    swizzle[0] == RemapConst::Swizzle::CONST_B);
    for (uint32_t i = 1; i < dst_components; ++i) {
        uniform &= swizzle[i] == swizzle[0];
    }
    if (uniform) {
        const uint32_t value = swizzle[0] == RemapConst::Swizzle::CONST_A ? remap.remap_consta_value
                                                                     : remap.remap_constb_value;
        const size_t words = elements * dst_components;
        const bool accelerated =
            rasterizer->AccessAccelerateDMA().BufferClear({regs.offset_out, words, value});
        write_buffer.resize_destructive(dst_bytes);
        std::ranges::fill(std::span<uint32_t>(reinterpret_cast<uint32_t*>(write_buffer.data()), words),
                          value);
        if (accelerated) {
            memory_manager.WriteBlockUnsafe(regs.offset_out, write_buffer.data(), dst_bytes);
        } else {
            memory_manager.WriteBlock(regs.offset_out, write_buffer.data(), dst_bytes);
        }
        return;
    }

    read_buffer.resize_destructive(src_bytes);
    if (RemapReadsSource(remap)) {
        memory_manager.ReadBlock(regs.offset_in, read_buffer.data(), src_bytes);
    }
    write_buffer.resize_destructive(dst_bytes);
    if (RemapKeepsDestination(remap)) {
        memory_manager.ReadBlock(regs.offset_out, write_buffer.data(), dst_bytes);
    }
    ApplyRemap(remap, {read_buffer.data(), src_bytes}, {write_buffer.data(), dst_bytes}, elements);
    memory_manager.WriteBlock(regs.offset_out, write_buffer.data(), dst_bytes);
}

void MaxwellDMA::CopyRemapped() {
    const RemapConst& remap = regs.remap_const;
    const LaunchDMA& launch = regs.launch_dma;
    const bool is_src_pitch = launch.src_memory_layout == LaunchDMA::MemoryLayout::PITCH;
    const bool is_dst_pitch = launch.dst_memory_layout == LaunchDMA::MemoryLayout::PITCH;
    const uint32_t src_bpp = RemapSrcBytesPerPixel(remap);
    const uint32_t dst_bpp = RemapDstBytesPerPixel(remap);
    const uint32_t width = regs.line_length_in;
    const uint32_t height = regs.line_count;
    const size_t elements = size_t{width} * height;
    const uint32_t src_pitch = width * src_bpp;
    const uint32_t dst_pitch = width * dst_bpp;

    // Equal full block-linear layouts: swizzling only moves whole elements, so the
    // byte permutation can run on the guest allocations directly.
    if (TryRemapInPlace()) {
        return;
    }

    // Gather the source elements into a packed linear image.
    intermediate_buffer.resize_destructive(elements * src_bpp);
    if (RemapReadsSource(remap)) {
        if (is_src_pitch) {
            for (uint32_t line = 0; line < height; ++line) {
                memory_manager.ReadBlock(LineAddress(regs.offset_in, regs.pitch_in, line),
                                         intermediate_buffer.data() + size_t{line} * src_pitch,
                                         src_pitch);
            }
        } else {
            const DMA::Parameters& src = regs.src_params;
            const size_t src_size =
                CalculateSize(true, src_bpp, src.width, src.height, src.depth,
                              src.block_size.height, src.block_size.depth);
            Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::SafeRead> tmp_read_buffer(
                memory_manager, regs.offset_in, src_size, &read_buffer);
            UnswizzleSubrect(intermediate_buffer, tmp_read_buffer, src_bpp, src.width, src.height,
                             src.depth, src.origin.x, src.origin.y, width, height,
                             src.block_size.height, src.block_size.depth, src_pitch, OriginZ(src));
        }
    }
    const std::span<const uint8_t> src_elements{intermediate_buffer.data(), elements * src_bpp};
    const bool keeps_destination = RemapKeepsDestination(remap);

    if (is_dst_pitch) {
        write_buffer.resize_destructive(elements * dst_bpp);
        if (keeps_destination) {
            for (uint32_t line = 0; line < height; ++line) {
                memory_manager.ReadBlock(LineAddress(regs.offset_out, regs.pitch_out, line),
                                         write_buffer.data() + size_t{line} * dst_pitch,
                                         dst_pitch);
            }
        }
        ApplyRemap(remap, src_elements, {write_buffer.data(), elements * dst_bpp}, elements);
        for (uint32_t line = 0; line < height; ++line) {
            memory_manager.WriteBlock(LineAddress(regs.offset_out, regs.pitch_out, line),
                                      write_buffer.data() + size_t{line} * dst_pitch, dst_pitch);
        }
        return;
    }

    const DMA::Parameters& dst = regs.dst_params;
    const size_t dst_size = CalculateSize(true, dst_bpp, dst.width, dst.height, dst.depth,
                                          dst.block_size.height, dst.block_size.depth);
    remap_buffer.resize_destructive(elements * dst_bpp);
    Tegra::Memory::GpuGuestMemoryScoped<uint8_t, GuestMemoryFlags::SafeReadCachedWrite>
        tmp_write_buffer(memory_manager, regs.offset_out, dst_size, &write_buffer);
    if (keeps_destination) {
        UnswizzleSubrect(remap_buffer, tmp_write_buffer, dst_bpp, dst.width, dst.height, dst.depth,
                         dst.origin.x, dst.origin.y, width, height, dst.block_size.height,
                         dst.block_size.depth, dst_pitch, OriginZ(dst));
    }
    ApplyRemap(remap, src_elements, {remap_buffer.data(), elements * dst_bpp}, elements);
    SwizzleSubrect(tmp_write_buffer, remap_buffer, dst_bpp, dst.width, dst.height, dst.depth,
                   dst.origin.x, dst.origin.y, width, height, dst.block_size.height,
                   dst.block_size.depth, dst_pitch, OriginZ(dst));
}

bool MaxwellDMA::TryRemapInPlace() {
    const LaunchDMA& launch = regs.launch_dma;
    const DMA::Parameters& src = regs.src_params;
    const DMA::Parameters& dst = regs.dst_params;
    const std::optional<RemapShuffle> shuffle = MakeRemapShuffle(regs.remap_const);
    if (!shuffle || shuffle->src_bytes_per_pixel != shuffle->dst_bytes_per_pixel ||
        launch.src_memory_layout != LaunchDMA::MemoryLayout::BLOCKLINEAR ||
        launch.dst_memory_layout != LaunchDMA::MemoryLayout::BLOCKLINEAR) {
        return false;
    }
    // Same element size on both sides: the byte layout of the copy is that of a
    // non-remapped transfer of width * bpp bytes.
    const uint32_t bpp = shuffle->dst_bytes_per_pixel;
    DMA::ImageOperand src_operand{.bytes_per_pixel = 1, .params = DMA::DecodeLayout(src), .address = regs.offset_in};
    DMA::ImageOperand dst_operand{.bytes_per_pixel = 1, .params = DMA::DecodeLayout(dst), .address = regs.offset_out};
    const uint64_t width_bytes = uint64_t{src.width} * bpp;
    if (width_bytes > std::numeric_limits<uint32_t>::max() || src.width != dst.width ||
        regs.line_length_in != src.width) {
        return false;
    }
    src_operand.params.width = static_cast<uint32_t>(width_bytes);
    dst_operand.params.width = static_cast<uint32_t>(width_bytes);
    const DMA::ImageCopy copy{.length_x = static_cast<uint32_t>(width_bytes),
                              .length_y = regs.line_count};
    const size_t size = DmaImageCopySize(copy, src_operand, dst_operand);
    // GOB padding must stay untouched in the destination.
    if (size == 0 || width_bytes % 64 != 0 ||
        src.height % (8U << static_cast<uint32_t>(src.block_size.height)) != 0) {
        return false;
    }
    const uint64_t distance = regs.offset_in < regs.offset_out ? regs.offset_out - regs.offset_in
                                                          : regs.offset_in - regs.offset_out;
    if (distance != 0 && distance < size) {
        return false;
    }
    Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::SafeRead> tmp_read_buffer(
        memory_manager, regs.offset_in, size, &read_buffer);
    Tegra::Memory::GpuGuestMemoryScoped<uint8_t, GuestMemoryFlags::SafeReadCachedWrite>
        tmp_write_buffer(memory_manager, regs.offset_out, size, &write_buffer);
    // Different GPU addresses can still share host memory.
    const uintptr_t src_host = reinterpret_cast<uintptr_t>(tmp_read_buffer.data());
    const uintptr_t dst_host = reinterpret_cast<uintptr_t>(tmp_write_buffer.data());
    const uintptr_t host_distance = src_host < dst_host ? dst_host - src_host : src_host - dst_host;
    const uint8_t* source = tmp_read_buffer.data();
    if (host_distance != 0 && host_distance < size) {
        remap_buffer.resize_destructive(size);
        std::memcpy(remap_buffer.data(), source, size);
        source = remap_buffer.data();
    }
    ApplyRemapShuffle(*shuffle, source, tmp_write_buffer.data(), size / bpp);
    return true;
}

void MaxwellDMA::ReleaseSemaphore() {
    const LaunchDMA::SemaphoreType type = regs.launch_dma.semaphore_type;
    const GPUVAddr address = regs.semaphore.address;
    const uint32_t payload = regs.semaphore.payload;
    VideoCommon::QueryPropertiesFlags flags{VideoCommon::QueryPropertiesFlags::IsAFence};
    switch (type) {
    case LaunchDMA::SemaphoreType::NONE:
        break;
    case LaunchDMA::SemaphoreType::RELEASE_ONE_WORD_SEMAPHORE: {
        rasterizer->Query({address, VideoCommon::QueryType::Payload, flags, payload, 0});
        break;
    }
    case LaunchDMA::SemaphoreType::RELEASE_FOUR_WORD_SEMAPHORE: {
        rasterizer->Query({address, VideoCommon::QueryType::Payload,
                          flags | VideoCommon::QueryPropertiesFlags::HasTimeout, payload, 0});
        break;
    }
    default:
        ASSERT_MSG(false, "Unknown semaphore type: {}", static_cast<uint32_t>(type));
        break;
    }
}

} // namespace Tegra::Engines
