// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <limits>

#include "common/alignment.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/engines/algorithm.h"
#include "yuzu_video_core/engines/engine_upload.h"
#include "yuzu_video_core/guest_memory.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/textures/decoders.h"

namespace Tegra::Engines::Upload {

State::State(MemoryManager& memory_manager_, Registers& regs_)
    : regs{regs_}, memory_manager{memory_manager_} {}

State::~State() = default;

void State::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
}

void State::ProcessExec(const bool is_linear_) {
    write_offset = 0;
    // Each row in the inline method stream starts on a new word.
    const uint64_t pitch = Common::AlignUp<uint64_t>(regs.line_length_in, sizeof(uint32_t));
    const uint64_t size = pitch * regs.line_count;
    copy_size = size <= std::numeric_limits<uint32_t>::max() ? static_cast<uint32_t>(size) : 0;
    is_linear = is_linear_;
}

void State::ProcessData(const uint32_t data) {
    // An inline transfer can span more than one method packet.
    ProcessData(&data, 1);
}

void State::ProcessData(const uint32_t* data, size_t num_data) {
    const size_t size = std::min<size_t>(num_data * sizeof(uint32_t), copy_size - write_offset);
    if (size == 0) {
        return;
    }
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(data);
    if (write_offset == 0 && size == copy_size) {
        write_offset = copy_size;
        ProcessData(std::span{bytes, size});
        return;
    }
    if (write_offset == 0) {
        inner_buffer.resize_destructive(copy_size);
    }
    std::memcpy(inner_buffer.data() + write_offset, bytes, size);
    write_offset += static_cast<uint32_t>(size);
    if (write_offset == copy_size) {
        ProcessData(inner_buffer);
    }
}

void State::WriteLinear(GPUVAddr address, std::span<const uint8_t> bytes) {
    // The rasterizer translates only the start of a write and hands one device range to its
    // caches. Give it each device-contiguous run on its own, so a write that crosses into a GPU
    // page mapped elsewhere uploads and invalidates the device pages it really writes.
    size_t offset = 0;
    while (offset < bytes.size()) {
        const GPUVAddr piece_address = address + offset;
        if (!memory_manager.IsWithinGPUAddressRange(piece_address)) [[unlikely]] {
            // Nothing exists past the GPU address space: drop the rest of the row.
            return;
        }
        const size_t remaining = bytes.size() - offset;
        size_t piece = memory_manager.MaxContinuousRange(piece_address, remaining);
        if (piece == 0) {
            // Unmapped: the rasterizer writes it through WriteBlock, one device page at a time.
            piece = std::min<size_t>(
                remaining, Core::DEVICE_PAGESIZE - (piece_address & Core::DEVICE_PAGEMASK));
        }
        rasterizer->AccelerateInlineToMemory(piece_address, piece, bytes.subspan(offset, piece));
        offset += piece;
    }
}

void State::ProcessData(std::span<const uint8_t> read_buffer) {
    const GPUVAddr address{regs.dest.Address()};
    const uint32_t source_pitch = Common::AlignUp(regs.line_length_in, sizeof(uint32_t));
    if (is_linear) {
        for (size_t line = 0; line < regs.line_count; ++line) {
            const GPUVAddr dest_line = address + line * regs.dest.pitch;
            std::span<const uint8_t> buffer(read_buffer.data() + line * source_pitch,
                                       regs.line_length_in);
            WriteLinear(dest_line, buffer);
        }
    } else {
        uint32_t width = regs.dest.width;
        uint32_t x_elements = regs.line_length_in;
        uint32_t x_offset = regs.dest.x;
        const uint32_t bpp_shift = Common::FoldRight(
            4U, [](uint32_t x, uint32_t y) { return std::min(x, static_cast<uint32_t>(std::countr_zero(y))); },
            width, x_elements, x_offset, static_cast<uint32_t>(address));
        width >>= bpp_shift;
        x_elements >>= bpp_shift;
        x_offset >>= bpp_shift;
        const uint32_t bytes_per_pixel = 1U << bpp_shift;
        const std::size_t dst_size = Tegra::Texture::CalculateSize(
            true, bytes_per_pixel, width, regs.dest.height, regs.dest.depth,
            regs.dest.BlockHeight(), regs.dest.BlockDepth());

        Tegra::Memory::GpuGuestMemoryScoped<uint8_t, GuestMemoryFlags::SafeReadCachedWrite>
            tmp(memory_manager, address, dst_size, &tmp_buffer);

        // The slice of a volume the lines start in, one the surface doesn't have is ignored
        const uint32_t origin_z = regs.dest.layer < regs.dest.depth ? regs.dest.layer : 0;
        Tegra::Texture::SwizzleSubrect(tmp, read_buffer, bytes_per_pixel, width, regs.dest.height,
                                       regs.dest.depth, x_offset, regs.dest.y, x_elements,
                                       regs.line_count, regs.dest.BlockHeight(),
                                       regs.dest.BlockDepth(), source_pitch, origin_z);
    }
}

} // namespace Tegra::Engines::Upload
