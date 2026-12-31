// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <vector>
#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/engines/ampere_qmd.h"
#include "yuzu_video_core/engines/engine_interface.h"
#include "yuzu_video_core/engines/engine_upload.h"
#include "yuzu_video_core/ir/compute_command.h"
#include "yuzu_video_core/textures/texture.h"

namespace Core {
class System;
}

namespace Tegra {
class MemoryManager;
struct AmpereChannel;
class TuringMacroEngine;
}

namespace VideoCore {
class RasterizerInterface;
}

namespace Tegra::Engines {

/**
 * This Engine is known as GK104_Compute. Documentation can be found in:
 * https://github.com/envytools/envytools/blob/master/rnndb/graph/gk104_compute.xml
 * https://cgit.freedesktop.org/mesa/mesa/tree/src/gallium/drivers/nouveau/nvc0/nve4_compute.xml.h
 */

#define KEPLER_COMPUTE_REG_INDEX(field_name)                                                       \
    (offsetof(Tegra::Engines::KeplerCompute::Regs, field_name) / sizeof(uint32_t))

#define LAUNCH_REG_INDEX(field_name)                                                               \
    (offsetof(Tegra::Engines::KeplerCompute::LaunchParams, field_name) / sizeof(uint32_t))

class KeplerCompute final : public EngineInterface {
public:
    explicit KeplerCompute(MemoryManager& memory_manager);
    ~KeplerCompute();

    /// Binds a rasterizer to this engine.
    void BindRasterizer(VideoCore::RasterizerInterface* rasterizer);

    static constexpr std::size_t NumConstBuffers = 8;

    struct Regs {
        static constexpr std::size_t NUM_REGS = 0xCF8;

        union {
            struct {
                INSERT_PADDING_WORDS_NOINIT(0x60);

                Upload::Registers upload;

                struct {
                    union {
                        BitField<0, 1, uint32_t> linear;
                    };
                } exec_upload;

                uint32_t data_upload;

                INSERT_PADDING_WORDS_NOINIT(0x3F);

                struct {
                    uint32_t address;
                    GPUVAddr Address() const {
                        return GPUVAddr{address} << 8;
                    }
                } launch_desc_loc;

                INSERT_PADDING_WORDS_NOINIT(0x1);

                uint32_t launch;

                INSERT_PADDING_WORDS_NOINIT(0x4A7);

                struct {
                    uint32_t address_high;
                    uint32_t address_low;
                    uint32_t limit;
                    GPUVAddr Address() const {
                        return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
                    }
                } tsc;

                INSERT_PADDING_WORDS_NOINIT(0x3);

                struct {
                    uint32_t address_high;
                    uint32_t address_low;
                    uint32_t limit;
                    GPUVAddr Address() const {
                        return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
                    }
                } tic;

                INSERT_PADDING_WORDS_NOINIT(0x22);

                struct {
                    uint32_t address_high;
                    uint32_t address_low;
                    GPUVAddr Address() const {
                        return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
                    }
                } code_loc;

                INSERT_PADDING_WORDS_NOINIT(0x3FE);

                uint32_t tex_cb_index;

                INSERT_PADDING_WORDS_NOINIT(0x374);
            };
            std::array<uint32_t, NUM_REGS> reg_array;
        };
    } regs{};

    struct LaunchParams {
        static constexpr std::size_t NUM_LAUNCH_PARAMETERS = 0x40;

        INSERT_PADDING_WORDS(0x8);

        uint32_t program_start;

        INSERT_PADDING_WORDS(0x2);

        BitField<30, 1, uint32_t> linked_tsc;

        BitField<0, 31, uint32_t> grid_dim_x;
        union {
            BitField<0, 16, uint32_t> grid_dim_y;
            BitField<16, 16, uint32_t> grid_dim_z;
        };

        INSERT_PADDING_WORDS(0x3);

        BitField<0, 18, uint32_t> shared_alloc;

        BitField<16, 16, uint32_t> block_dim_x;
        union {
            BitField<0, 16, uint32_t> block_dim_y;
            BitField<16, 16, uint32_t> block_dim_z;
        };

        union {
            BitField<0, 8, uint32_t> const_buffer_enable_mask;
            BitField<29, 2, uint32_t> cache_layout;
        };

        INSERT_PADDING_WORDS(0x8);

        struct ConstBufferConfig {
            uint32_t address_low;
            union {
                BitField<0, 8, uint32_t> address_high;
                BitField<15, 17, uint32_t> size;
            };
            GPUVAddr Address() const {
                return (GPUVAddr{address_high.Value()} << 32) | GPUVAddr{address_low};
            }
        };
        std::array<ConstBufferConfig, NumConstBuffers> const_buffer_config;

        union {
            BitField<0, 20, uint32_t> local_pos_alloc;
            BitField<27, 5, uint32_t> barrier_alloc;
        };

        union {
            BitField<0, 20, uint32_t> local_neg_alloc;
            BitField<24, 5, uint32_t> gpr_alloc;
        };

        union {
            BitField<0, 20, uint32_t> local_crs_alloc;
            BitField<24, 5, uint32_t> sass_version;
        };

        INSERT_PADDING_WORDS(0x10);

        [[nodiscard]] VideoCommon::IR::ComputeCommand LowerDispatch(
            std::optional<GPUVAddr> indirect, uint32_t texture_count) const {
            VideoCommon::IR::ComputeCommand command{
                .grid = {grid_dim_x.Value(), grid_dim_y.Value(), grid_dim_z.Value()},
                .workgroup = {block_dim_x.Value(), block_dim_y.Value(), block_dim_z.Value()},
                .indirect_address = indirect,
                .shared_memory_size = shared_alloc.Value(),
                .texture_table_size = texture_count,
                .constant_buffer_sizes = {},
            };
            command.program_start = program_start;
            command.local_memory_size = local_pos_alloc.Value() + local_crs_alloc.Value();
            command.local_crs_size = local_crs_alloc.Value();
            command.linked_samplers = linked_tsc.Value() != 0;
            command.constant_buffer_mask = const_buffer_enable_mask.Value();
            static_assert(NumConstBuffers == command.constant_buffer_sizes.size());
            for (size_t i = 0; i < NumConstBuffers; ++i) {
                if ((const_buffer_enable_mask.Value() & (1U << i)) != 0) {
                    command.constant_buffer_addresses[i] = const_buffer_config[i].Address();
                    command.constant_buffer_sizes[i] = const_buffer_config[i].size.Value();
                }
            }
            return command;
        }
    };

    [[nodiscard]] const VideoCommon::IR::ComputeCommand& CurrentDispatch() const noexcept {
        return dispatch;
    }

    struct {
        uint32_t write_offset = 0;
        uint32_t copy_size = 0;
        std::vector<uint8_t> inner_buffer;
    } state{};

    static_assert(sizeof(Regs) == Regs::NUM_REGS * sizeof(uint32_t),
                  "KeplerCompute Regs has wrong size");

    static_assert(sizeof(LaunchParams) == LaunchParams::NUM_LAUNCH_PARAMETERS * sizeof(uint32_t),
                  "KeplerCompute LaunchParams has wrong size");

    /// Write the value to the register identified by method.
    void CallMethod(uint32_t method, uint32_t method_argument, bool is_last_call) override;

    /// Write multiple values to the register identified by method.
    void CallMultiMethod(uint32_t method, const uint32_t* base_start, uint32_t amount,
                         uint32_t methods_pending) override;

    /// Switch 2 channels run Turing macros and launch QMDs of a newer version.
    void SetAmpereChannel(AmpereChannel* channel);

private:
    VideoCommon::IR::ComputeCommand dispatch{};
    void ProcessLaunch(std::optional<GPUVAddr> indirect);

    void ConsumeSinkImpl() override;

    /// Returns false when the method is the same as in the older compute class
    bool CallAmpereMethod(uint32_t method, uint32_t argument, bool is_last_call);
    void CallAmpereMacro(uint32_t method, uint32_t argument, bool is_last_call);
    TuringMacroEngine& ComputeMacros();
    void LaunchInlineQmd();
    void SignalQmd(GPUVAddr address, uint32_t argument);
    bool DispatchQmd(const QmdScheduler::Descriptor& qmd);
    void ReleaseQmdSemaphore(GPUVAddr address, uint32_t payload, uint32_t flags);
    void ReleaseReportSemaphore(uint32_t control);
    void CombineSemaphore(GPUVAddr address, uint32_t payload, uint32_t operation, bool is_signed);

    /// Retrieves information about a specific TIC entry from the TIC buffer.
    Texture::TICEntry GetTICEntry(uint32_t tic_index) const;

    /// Retrieves information about a specific TSC entry from the TSC buffer.
    Texture::TSCEntry GetTSCEntry(uint32_t tsc_index) const;

    MemoryManager& memory_manager;
    VideoCore::RasterizerInterface* rasterizer = nullptr;
    Upload::State upload_state;
    GPUVAddr upload_address{};
    bool upload_dirty{};

    struct UploadInfo {
        GPUVAddr upload_address;
        GPUVAddr exec_address;
        uint32_t copy_size;
        bool was_dirty;
    };
    std::vector<UploadInfo> uploads;
    static constexpr size_t NUM_AMPERE_REGS = 0xE00;

    AmpereChannel* ampere{};
    std::array<uint32_t, NUM_AMPERE_REGS> ampere_regs{};
    /// Macro being fed parameters, 0 if none
    uint32_t ampere_macro{};
    std::vector<uint32_t> macro_parameters;
    uint32_t macro_bind_index{};
    /// The compute engine runs the 3D engine's macros until it gets its own
    bool has_compute_macros{};
};

#define ASSERT_REG_POSITION(field_name, position)                                                  \
    static_assert(offsetof(KeplerCompute::Regs, field_name) == position * 4,                       \
                  "Field " #field_name " has invalid position")

#define ASSERT_LAUNCH_PARAM_POSITION(field_name, position)                                         \
    static_assert(offsetof(KeplerCompute::LaunchParams, field_name) == position * 4,               \
                  "Field " #field_name " has invalid position")

ASSERT_REG_POSITION(upload, 0x60);
ASSERT_REG_POSITION(exec_upload, 0x6C);
ASSERT_REG_POSITION(data_upload, 0x6D);
ASSERT_REG_POSITION(launch, 0xAF);
ASSERT_REG_POSITION(tsc, 0x557);
ASSERT_REG_POSITION(tic, 0x55D);
ASSERT_REG_POSITION(code_loc, 0x582);
ASSERT_REG_POSITION(tex_cb_index, 0x982);
ASSERT_LAUNCH_PARAM_POSITION(program_start, 0x8);
ASSERT_LAUNCH_PARAM_POSITION(grid_dim_x, 0xC);
ASSERT_LAUNCH_PARAM_POSITION(shared_alloc, 0x11);
ASSERT_LAUNCH_PARAM_POSITION(block_dim_x, 0x12);
ASSERT_LAUNCH_PARAM_POSITION(const_buffer_enable_mask, 0x14);
ASSERT_LAUNCH_PARAM_POSITION(const_buffer_config, 0x1D);

#undef ASSERT_REG_POSITION

} // namespace Tegra::Engines
