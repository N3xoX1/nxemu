// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "common/bit_field.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/scratch_buffer.h"

namespace Tegra {
class MemoryManager;
}

namespace VideoCore {
class RasterizerInterface;
}

namespace Tegra::Engines::Upload {

struct Registers {
    uint32_t line_length_in;
    uint32_t line_count;

    struct {
        uint32_t address_high;
        uint32_t address_low;
        uint32_t pitch;
        union {
            BitField<0, 4, uint32_t> block_width;
            BitField<4, 4, uint32_t> block_height;
            BitField<8, 4, uint32_t> block_depth;
        };
        uint32_t width;
        uint32_t height;
        uint32_t depth;
        uint32_t layer;
        uint32_t x;
        uint32_t y;

        GPUVAddr Address() const {
            return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
        }

        uint32_t BlockWidth() const {
            return block_width.Value();
        }

        uint32_t BlockHeight() const {
            return block_height.Value();
        }

        uint32_t BlockDepth() const {
            return block_depth.Value();
        }
    } dest;
};

/// Starts an inline transfer
struct Command {
    Registers regs;
    uint32_t is_linear;
};

class State {
public:
    explicit State(MemoryManager& memory_manager_, Registers& regs_);
    ~State();

    void ProcessExec(bool is_linear_);
    void ProcessData(uint32_t data);
    void ProcessData(const uint32_t* data, size_t num_data);

    /// Binds a rasterizer to this engine.
    void BindRasterizer(VideoCore::RasterizerInterface* rasterizer);

    GPUVAddr ExecTargetAddress() const {
        return regs.dest.Address();
    }

    uint32_t GetUploadSize() const {
        return copy_size;
    }

private:
    void ProcessData(std::span<const uint8_t> read_buffer);
    void WriteLinear(GPUVAddr address, std::span<const uint8_t> bytes);

    uint32_t write_offset = 0;
    uint32_t copy_size = 0;
    Common::ScratchBuffer<uint8_t> inner_buffer;
    Common::ScratchBuffer<uint8_t> tmp_buffer;
    bool is_linear = false;
    Registers& regs;
    MemoryManager& memory_manager;
    VideoCore::RasterizerInterface* rasterizer = nullptr;
};

} // namespace Tegra::Engines::Upload
