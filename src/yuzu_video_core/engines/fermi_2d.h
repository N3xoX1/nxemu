// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "yuzu_video_core/ir/transfer_command.h"

#include <array>
#include <cstddef>
#include <memory>
#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/engines/engine_interface.h"
#include "yuzu_video_core/gpu.h"

namespace Tegra {
class MemoryManager;
}

namespace VideoCore {
class RasterizerInterface;
}

namespace Tegra::Engines {

namespace Blitter {
class SoftwareBlitEngine;
}

/**
 * This Engine is known as G80_2D. Documentation can be found in:
 * https://github.com/envytools/envytools/blob/master/rnndb/graph/g80_2d.xml
 * https://cgit.freedesktop.org/mesa/mesa/tree/src/gallium/drivers/nouveau/nv50/nv50_2d.xml.h
 */

#define FERMI2D_REG_INDEX(field_name)                                                              \
    (offsetof(Tegra::Engines::Fermi2D::Regs, field_name) / sizeof(uint32_t))

class Fermi2D final : public EngineInterface {
public:
    explicit Fermi2D(MemoryManager& memory_manager_);
    ~Fermi2D() override;

    /// Binds a rasterizer to this engine.
    void BindRasterizer(VideoCore::RasterizerInterface* rasterizer);

    /// Write the value to the register identified by method.
    void CallMethod(uint32_t method, uint32_t method_argument, bool is_last_call) override;

    /// Write multiple values to the register identified by method.
    void CallMultiMethod(uint32_t method, const uint32_t* base_start, uint32_t amount,
                         uint32_t methods_pending) override;

    enum class Origin : uint32_t {
        Center = 0,
        Corner = 1,
    };

    using Filter = VideoCommon::IR::BlitFilter;
    using Operation = VideoCommon::IR::BlitOperation;

    enum class MemoryLayout : uint32_t {
        BlockLinear = 0,
        Pitch = 1,
    };

    enum class CpuIndexWrap : uint32_t {
        Wrap = 0,
        NoWrap = 1,
    };

    struct Surface {
        RenderTargetFormat format;
        MemoryLayout linear;
        union {
            BitField<0, 4, uint32_t> block_width;
            BitField<4, 4, uint32_t> block_height;
            BitField<8, 4, uint32_t> block_depth;
        };
        uint32_t depth;
        uint32_t layer;
        uint32_t pitch;
        uint32_t width;
        uint32_t height;
        uint32_t addr_upper;
        uint32_t addr_lower;

        [[nodiscard]] constexpr GPUVAddr Address() const noexcept {
            return (GPUVAddr{addr_upper} << 32) | GPUVAddr{addr_lower};
        }
    };
    [[nodiscard]] static VideoCommon::IR::BlitSurface DecodeSurface(const Surface& surface);
    static_assert(sizeof(Surface) == 0x28, "Surface has incorrect size");

    enum class SectorPromotion : uint32_t {
        NoPromotion = 0,
        PromoteTo2V = 1,
        PromoteTo2H = 2,
        PromoteTo4 = 3,
    };

    enum class NumTpcs : uint32_t {
        All = 0,
        One = 1,
    };

    enum class RenderEnableMode : uint32_t {
        False = 0,
        True = 1,
        Conditional = 2,
        RenderIfEqual = 3,
        RenderIfNotEqual = 4,
    };

    enum class ColorKeyFormat : uint32_t {
        A16R56G6B5 = 0,
        A1R5G55B5 = 1,
        A8R8G8B8 = 2,
        A2R10G10B10 = 3,
        Y8 = 4,
        Y16 = 5,
        Y32 = 6,
    };

    union Beta4 {
        BitField<0, 8, uint32_t> b;
        BitField<8, 8, uint32_t> g;
        BitField<16, 8, uint32_t> r;
        BitField<24, 8, uint32_t> a;
    };

    struct Point {
        uint32_t x;
        uint32_t y;
    };

    enum class PatternSelect : uint32_t {
        MonoChrome8x8 = 0,
        MonoChrome64x1 = 1,
        MonoChrome1x64 = 2,
        Color = 3,
    };

    enum class NotifyType : uint32_t {
        WriteOnly = 0,
        WriteThenAwaken = 1,
    };

    enum class MonochromePatternColorFormat : uint32_t {
        A8X8R8G6B5 = 0,
        A1R5G5B5 = 1,
        A8R8G8B8 = 2,
        A8Y8 = 3,
        A8X8Y16 = 4,
        Y32 = 5,
    };

    enum class MonochromePatternFormat : uint32_t {
        CGA6_M1 = 0,
        LE_M1 = 1,
    };

    union Regs {
        static constexpr std::size_t NUM_REGS = 0x258;
        struct {
            uint32_t object;
            INSERT_PADDING_WORDS_NOINIT(0x3F);
            uint32_t no_operation;
            NotifyType notify;
            INSERT_PADDING_WORDS_NOINIT(0x2);
            uint32_t wait_for_idle;
            INSERT_PADDING_WORDS_NOINIT(0xB);
            uint32_t pm_trigger;
            INSERT_PADDING_WORDS_NOINIT(0xF);
            uint32_t context_dma_notify;
            uint32_t dst_context_dma;
            uint32_t src_context_dma;
            uint32_t semaphore_context_dma;
            INSERT_PADDING_WORDS_NOINIT(0x1C);
            Surface dst;
            CpuIndexWrap pixels_from_cpu_index_wrap;
            uint32_t kind2d_check_enable;
            Surface src;
            SectorPromotion pixels_from_memory_sector_promotion;
            INSERT_PADDING_WORDS_NOINIT(0x1);
            NumTpcs num_tpcs;
            uint32_t render_enable_addr_upper;
            uint32_t render_enable_addr_lower;
            RenderEnableMode render_enable_mode;
            INSERT_PADDING_WORDS_NOINIT(0x4);
            uint32_t clip_x0;
            uint32_t clip_y0;
            uint32_t clip_width;
            uint32_t clip_height;
            BitField<0, 1, uint32_t> clip_enable;
            BitField<0, 3, ColorKeyFormat> color_key_format;
            uint32_t color_key;
            BitField<0, 1, uint32_t> color_key_enable;
            BitField<0, 8, uint32_t> rop;
            uint32_t beta1;
            Beta4 beta4;
            Operation operation;
            union {
                BitField<0, 6, uint32_t> x;
                BitField<8, 6, uint32_t> y;
            } pattern_offset;
            BitField<0, 2, PatternSelect> pattern_select;
            INSERT_PADDING_WORDS_NOINIT(0xC);
            struct {
                BitField<0, 3, MonochromePatternColorFormat> color_format;
                BitField<0, 1, MonochromePatternFormat> format;
                uint32_t color0;
                uint32_t color1;
                uint32_t pattern0;
                uint32_t pattern1;
            } monochrome_pattern;
            struct {
                std::array<uint32_t, 0x40> X8R8G8B8;
                std::array<uint32_t, 0x20> R5G6B5;
                std::array<uint32_t, 0x20> X1R5G5B5;
                std::array<uint32_t, 0x10> Y8;
            } color_pattern;
            INSERT_PADDING_WORDS_NOINIT(0x10);
            struct {
                uint32_t prim_mode;
                uint32_t prim_color_format;
                uint32_t prim_color;
                uint32_t line_tie_break_bits;
                INSERT_PADDING_WORDS_NOINIT(0x14);
                uint32_t prim_point_xy;
                INSERT_PADDING_WORDS_NOINIT(0x7);
                std::array<Point, 0x40> prim_point;
            } render_solid;
            struct {
                uint32_t data_type;
                uint32_t color_format;
                uint32_t index_format;
                uint32_t mono_format;
                uint32_t wrap;
                uint32_t color0;
                uint32_t color1;
                uint32_t mono_opacity;
                INSERT_PADDING_WORDS_NOINIT(0x6);
                uint32_t src_width;
                uint32_t src_height;
                uint32_t dx_du_frac;
                uint32_t dx_du_int;
                uint32_t dx_dv_frac;
                uint32_t dy_dv_int;
                uint32_t dst_x0_frac;
                uint32_t dst_x0_int;
                uint32_t dst_y0_frac;
                uint32_t dst_y0_int;
                uint32_t data;
            } pixels_from_cpu;
            INSERT_PADDING_WORDS_NOINIT(0x3);
            uint32_t big_endian_control;
            INSERT_PADDING_WORDS_NOINIT(0x3);
            struct {
                BitField<0, 3, uint32_t> block_shape;
                BitField<0, 5, uint32_t> corral_size;
                BitField<0, 1, uint32_t> safe_overlap;
                union {
                    BitField<0, 1, Origin> origin;
                    BitField<4, 1, Filter> filter;
                } sample_mode;
                INSERT_PADDING_WORDS_NOINIT(0x8);
                int32_t dst_x0;
                int32_t dst_y0;
                int32_t dst_width;
                int32_t dst_height;
                int64_t du_dx;
                int64_t dv_dy;
                int64_t src_x0;
                int64_t src_y0;
            } pixels_from_memory;
        };
        std::array<uint32_t, NUM_REGS> reg_array;
    } regs{};

    using Config = VideoCommon::IR::BlitConfig;

private:
    VideoCore::RasterizerInterface* rasterizer = nullptr;
    std::unique_ptr<Blitter::SoftwareBlitEngine> sw_blitter;
    MemoryManager& memory_manager;

    /// Performs the copy from the source surface to the destination surface as configured in the
    /// registers.
    void Blit();

    void ConsumeSinkImpl() override;
};

#define ASSERT_REG_POSITION(field_name, position)                                                  \
    static_assert(offsetof(Fermi2D::Regs, field_name) == position,                                 \
                  "Field " #field_name " has invalid position")

ASSERT_REG_POSITION(object, 0x0);
ASSERT_REG_POSITION(no_operation, 0x100);
ASSERT_REG_POSITION(notify, 0x104);
ASSERT_REG_POSITION(wait_for_idle, 0x110);
ASSERT_REG_POSITION(pm_trigger, 0x140);
ASSERT_REG_POSITION(context_dma_notify, 0x180);
ASSERT_REG_POSITION(dst_context_dma, 0x184);
ASSERT_REG_POSITION(src_context_dma, 0x188);
ASSERT_REG_POSITION(semaphore_context_dma, 0x18C);
ASSERT_REG_POSITION(dst, 0x200);
ASSERT_REG_POSITION(pixels_from_cpu_index_wrap, 0x228);
ASSERT_REG_POSITION(kind2d_check_enable, 0x22C);
ASSERT_REG_POSITION(src, 0x230);
ASSERT_REG_POSITION(pixels_from_memory_sector_promotion, 0x258);
ASSERT_REG_POSITION(num_tpcs, 0x260);
ASSERT_REG_POSITION(render_enable_addr_upper, 0x264);
ASSERT_REG_POSITION(render_enable_addr_lower, 0x268);
ASSERT_REG_POSITION(clip_x0, 0x280);
ASSERT_REG_POSITION(clip_y0, 0x284);
ASSERT_REG_POSITION(clip_width, 0x288);
ASSERT_REG_POSITION(clip_height, 0x28c);
ASSERT_REG_POSITION(clip_enable, 0x290);
ASSERT_REG_POSITION(color_key_format, 0x294);
ASSERT_REG_POSITION(color_key, 0x298);
ASSERT_REG_POSITION(rop, 0x2A0);
ASSERT_REG_POSITION(beta1, 0x2A4);
ASSERT_REG_POSITION(beta4, 0x2A8);
ASSERT_REG_POSITION(operation, 0x2AC);
ASSERT_REG_POSITION(pattern_offset, 0x2B0);
ASSERT_REG_POSITION(pattern_select, 0x2B4);
ASSERT_REG_POSITION(monochrome_pattern, 0x2E8);
ASSERT_REG_POSITION(color_pattern, 0x300);
ASSERT_REG_POSITION(render_solid, 0x580);
ASSERT_REG_POSITION(pixels_from_cpu, 0x800);
ASSERT_REG_POSITION(big_endian_control, 0x870);
ASSERT_REG_POSITION(pixels_from_memory, 0x880);

#undef ASSERT_REG_POSITION

} // namespace Tegra::Engines
