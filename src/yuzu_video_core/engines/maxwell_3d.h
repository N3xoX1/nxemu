// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <array>
#include <bit>
#include <bitset>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/asserts.h"
#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/math_util.h"
#include "yuzu_video_core/bindings/draw_bindings.h"
#include "yuzu_video_core/engines/const_buffer_info.h"
#include "yuzu_video_core/engines/engine_interface.h"
#include "yuzu_video_core/engines/engine_upload.h"
#include "yuzu_video_core/engines/word_stream.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/macro/macro.h"
#include "yuzu_video_core/textures/texture.h"

namespace VideoCapture {
class StateAccess;
}

namespace Core {
class System;
}

namespace Tegra {
class MemoryManager;
struct AmpereChannel;
namespace Host1x {
class SyncpointManager;
}
}

namespace VideoCore {
class RasterizerInterface;
}

namespace VideoCommon::IR {
class DecodeFrontend;
}

namespace Tegra::Engines {

class DrawManager;

/**
 * This Engine is known as GF100_3D. Documentation can be found in:
 * https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/3d/clb197.h
 * https://github.com/envytools/envytools/blob/master/rnndb/graph/gf100_3d.xml
 * https://cgit.freedesktop.org/mesa/mesa/tree/src/gallium/drivers/nouveau/nvc0/nvc0_3d.xml.h
 *
 * Note: nVidia have confirmed that their open docs have had parts redacted, so this list is
 * currently incomplete, and the gaps are still worth exploring.
 */

#define MAXWELL3D_REG_INDEX(field_name) (offsetof(Maxwell3D::Regs, field_name) / sizeof(uint32_t))

/// First register of the byte counts that the Ampere class has instead of vertex stream limits
inline constexpr size_t AMPERE_VERTEX_STREAM_SIZES = 0x180;

class Maxwell3D final : public EngineInterface {
public:
    friend class ::VideoCapture::StateAccess;
    explicit Maxwell3D(MemoryManager& memory_manager);
    ~Maxwell3D();

    /// Binds a rasterizer to this engine.
    void BindRasterizer(VideoCore::RasterizerInterface* rasterizer);

    void StartUniformPrefetch() override;
    void RefreshUniformPrefetch() override;
    bool StopUniformPrefetch() override;

    /// Register structure of the Maxwell3D engine.
    struct Regs {
        static constexpr std::size_t NUM_REGS = 0xE00;

        static constexpr std::size_t NumRenderTargets = 8;
        static constexpr std::size_t NumViewports = 16;
        static constexpr std::size_t NumCBData = 16;
        static constexpr std::size_t NumVertexArrays = 32;
        static constexpr std::size_t NumVertexAttributes = 32;
        static constexpr std::size_t NumVaryings = 31;
        static constexpr std::size_t NumImages = 8; // TODO(Rodrigo): Investigate this number
        static constexpr std::size_t NumClipDistances = 8;
        static constexpr std::size_t NumTransformFeedbackBuffers = 4;
        static constexpr std::size_t MaxShaderProgram = 6;
        static constexpr std::size_t MaxShaderStage = 5;
        // Maximum number of const buffers per shader stage.
        static constexpr std::size_t MaxConstBuffers = 18;
        static constexpr std::size_t MaxConstBufferSize = 0x10000;

        struct ID {
            union {
                BitField<0, 16, uint32_t> cls;
                BitField<16, 5, uint32_t> engine;
            };
        };

        struct LoadMME {
            uint32_t instruction_ptr;
            uint32_t instruction;
            uint32_t start_address_ptr;
            uint32_t start_address;
        };

        struct Notify {
            uint32_t address_high;
            uint32_t address_low;
            uint32_t type;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        struct PeerSemaphore {
            uint32_t address_high;
            uint32_t address_low;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        struct GlobalRender {
            enum class Mode : uint32_t {
                False = 0,
                True = 1,
                Conditional = 2,
                IfEqual = 3,
                IfNotEqual = 4,
            };
            uint32_t offset_high;
            uint32_t offset_low;
            Mode mode;

            GPUVAddr Address() const {
                return (GPUVAddr{offset_high} << 32) | GPUVAddr{offset_low};
            }
        };

        enum class ReductionOp : uint32_t {
            RedAdd = 0,
            RedMin = 1,
            RedMax = 2,
            RedInc = 3,
            RedDec = 4,
            RedAnd = 5,
            RedOr = 6,
            RedXor = 7,
        };

        struct LaunchDMA {
            enum class Layout : uint32_t {
                Blocklinear = 0,
                Pitch = 1,
            };

            enum class CompletionType : uint32_t {
                FlushDisable = 0,
                FlushOnly = 1,
                Release = 2,
            };

            union {
                BitField<0, 1, Layout> memory_layout;
                BitField<4, 2, CompletionType> completion_type;
                BitField<8, 2, uint32_t> interrupt_type;
                BitField<12, 1, uint32_t> sem_size;
                BitField<1, 1, uint32_t> reduction_enable;
                BitField<13, 3, ReductionOp> reduction_op;
                BitField<2, 2, uint32_t> reduction_format;
                BitField<6, 1, uint32_t> sysmembar_disable;
            };
        };

        struct I2M {
            uint32_t address_high;
            uint32_t address_low;
            uint32_t payload;
            INSERT_PADDING_BYTES_NOINIT(0x8);
            uint32_t nop0;
            uint32_t nop1;
            uint32_t nop2;
            uint32_t nop3;
        };

        struct OpportunisticEarlyZ {
            BitField<0, 5, uint32_t> threshold;

            uint32_t Threshold() const {
                switch (threshold) {
                case 0x0:
                    return 0;
                case 0x1F:
                    return 0x1F;
                default:
                    // Thresholds begin at 0x10 (1 << 4)
                    // Threshold is in the range 0x1 to 0x13
                    return 1U << (4 + threshold.Value() - 1);
                }
            }
        };

        struct GeometryShaderDmFifo {
            union {
                BitField<0, 13, uint32_t> raster_on;
                BitField<16, 13, uint32_t> raster_off;
                BitField<31, 1, uint32_t> spill_enabled;
            };
        };

        struct L2CacheControl {
            enum class EvictPolicy : uint32_t {
                First = 0,
                Normal = 1,
                Last = 2,
            };

            union {
                BitField<4, 2, EvictPolicy> policy;
            };
        };

        struct InvalidateShaderCache {
            union {
                BitField<0, 1, uint32_t> instruction;
                BitField<4, 1, uint32_t> data;
                BitField<12, 1, uint32_t> constant;
                BitField<1, 1, uint32_t> locks;
                BitField<2, 1, uint32_t> flush_data;
            };
        };

        struct SyncInfo {
            enum class Condition : uint32_t {
                StreamOutWritesDone = 0,
                RopWritesDone = 1,
            };

            union {
                BitField<0, 16, uint32_t> sync_point;
                BitField<16, 1, uint32_t> clean_l2;
                BitField<20, 1, Condition> condition;
            };
        };

        struct SurfaceClipBlockId {
            union {
                BitField<0, 4, uint32_t> block_width;
                BitField<4, 4, uint32_t> block_height;
                BitField<8, 4, uint32_t> block_depth;
            };
        };

        struct DecompressSurface {
            union {
                BitField<0, 3, uint32_t> mrt_select;
                BitField<4, 16, uint32_t> rt_array_index;
            };
        };

        struct ZCullRopBypass {
            union {
                BitField<0, 1, uint32_t> enable;
                BitField<4, 1, uint32_t> no_stall;
                BitField<8, 1, uint32_t> cull_everything;
                BitField<12, 4, uint32_t> threshold;
            };
        };

        struct ZCullSubregion {
            union {
                BitField<0, 1, uint32_t> enable;
                BitField<4, 24, uint32_t> normalized_aliquots;
            };
        };

        struct RasterBoundingBox {
            enum class Mode : uint32_t {
                BoundingBox = 0,
                FullViewport = 1,
            };

            union {
                uint32_t raw;
                BitField<0, 1, Mode> mode;
                BitField<4, 8, uint32_t> pad;
            };
        };

        struct IteratedBlendOptimization {
            enum class Noop : uint32_t {
                Never = 0,
                SourceRGBA0000 = 1,
                SourceAlpha = 2,
                SourceRGBA0001 = 3,
            };

            union {
                BitField<0, 1, Noop> noop;
            };
        };

        struct ZCullSubregionAllocation {
            enum class Format : uint32_t {
                Z_16x16x2_4x4 = 0,
                ZS_16x16_4x4 = 1,
                Z_16x16_4x2 = 2,
                Z_16x16_2x4 = 3,
                Z_16x8_4x4 = 4,
                Z_8x8_4x2 = 5,
                Z_8x8_2x4 = 6,
                Z_16x16_4x8 = 7,
                Z_4x8_2x2 = 8,
                ZS_16x8_4x2 = 9,
                ZS_16x8_2x4 = 10,
                ZS_8x8_2x2 = 11,
                Z_4x8_1x1 = 12,
                None = 15,
            };

            union {
                BitField<0, 8, uint32_t> id;
                BitField<8, 16, uint32_t> aliquots;
                BitField<24, 4, Format> format;
            };
        };

        enum class ZCullSubregionAlgorithm : uint32_t {
            Static = 0,
            Adaptive = 1,
        };

        struct PixelShaderOutputSampleMaskUsage {
            union {
                BitField<0, 1, uint32_t> enable;
                BitField<1, 1, uint32_t> qualify_by_aa;
            };
        };

        struct L1Configuration {
            enum class AddressableMemory : uint32_t {
                Size16Kb = 0,
                Size48Kb = 3,
            };
            union {
                BitField<0, 3, AddressableMemory> direct_addressable_memory;
            };
        };

        struct SPAVersion {
            union {
                BitField<0, 8, uint32_t> minor;
                BitField<8, 8, uint32_t> major;
            };
        };

        struct SnapGrid {
            enum class Location : uint32_t {
                Pixel2x2 = 1,
                Pixel4x4 = 2,
                Pixel8x8 = 3,
                Pixel16x16 = 4,
                Pixel32x32 = 5,
                Pixel64x64 = 6,
                Pixel128x128 = 7,
                Pixel256x256 = 8,
            };

            enum class Mode : uint32_t {
                RTNE = 0,
                Tesla = 1,
            };

            struct {
                union {
                    BitField<0, 4, Location> location;
                    BitField<8, 1, Mode> rounding_mode;
                };
            } line;

            struct {
                union {
                    BitField<0, 4, Location> location;
                    BitField<8, 1, Mode> rounding_mode;
                };
            } non_line;
        };

        struct Tessellation {
            enum class DomainType : uint32_t {
                Isolines = 0,
                Triangles = 1,
                Quads = 2,
            };

            enum class Spacing : uint32_t {
                Integer = 0,
                FractionalOdd = 1,
                FractionalEven = 2,
            };

            enum class OutputPrimitives : uint32_t {
                Points = 0,
                Lines = 1,
                Triangles_CW = 2,
                Triangles_CCW = 3,
            };

            struct Parameters {
                union {
                    BitField<0, 2, DomainType> domain_type;
                    BitField<4, 2, Spacing> spacing;
                    BitField<8, 2, OutputPrimitives> output_primitives;
                };
            } params;

            struct LOD {
                std::array<float, 4> outer;
                std::array<float, 2> inner;
            } lod;

            std::array<uint32_t, 9> reserved;
        };

        struct SubTilingPerf {
            struct {
                union {
                    BitField<0, 8, uint32_t> spm_triangle_register_file_per;
                    BitField<8, 8, uint32_t> spm_pixel_output_buffer_per;
                    BitField<16, 8, uint32_t> spm_triangle_ram_per;
                    BitField<24, 8, uint32_t> max_quads_per;
                };
            } knob_a;

            struct {
                union {
                    BitField<0, 8, uint32_t> max_primitives_per;
                };
            } knob_b;

            uint32_t knob_c;
        };

        struct ZCullSubregionReport {
            enum class ReportType : uint32_t {
                DepthTest = 0,
                DepthTestNoAccept = 1,
                DepthTestLateZ = 2,
                StencilTest = 3,
            };

            union {
                BitField<0, 1, uint32_t> enabled;
                BitField<4, 8, uint32_t> subregion_id;
            } to_report;

            union {
                BitField<0, 1, uint32_t> enabled;
                BitField<4, 3, ReportType> type;
            } report_type;
        };

        struct BalancedPrimitiveWorkload {
            union {
                BitField<0, 1, uint32_t> unpartitioned_mode;
                BitField<4, 1, uint32_t> timesliced_mode;
            };
        };

        struct TransformFeedback {
            struct Buffer {
                uint32_t enable;
                uint32_t address_high;
                uint32_t address_low;
                int32_t size;
                int32_t start_offset;
                INSERT_PADDING_BYTES_NOINIT(0xC);

                GPUVAddr Address() const {
                    return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
                }
            };
            static_assert(sizeof(Buffer) == 0x20);

            struct Control {
                uint32_t stream;
                uint32_t varying_count;
                uint32_t stride;
                INSERT_PADDING_BYTES_NOINIT(0x4);
            };
            static_assert(sizeof(Control) == 0x10);

            std::array<TransformFeedback::Buffer, NumTransformFeedbackBuffers> buffers;

            INSERT_PADDING_BYTES_NOINIT(0x300);

            std::array<TransformFeedback::Control, NumTransformFeedbackBuffers> controls;
        };

        struct HybridAntiAliasControl {
            enum class Centroid : uint32_t {
                PerFragment = 0,
                PerPass = 1,
            };
            union {
                BitField<0, 4, uint32_t> passes;
                BitField<4, 1, Centroid> centroid;
                BitField<5, 1, uint32_t> passes_extended;
            };
        };

        struct ShaderLocalMemory {
            uint32_t base_address;
            INSERT_PADDING_BYTES_NOINIT(0x10);
            uint32_t address_high;
            uint32_t address_low;
            uint32_t size_high;
            uint32_t size_low;
            uint32_t default_size_per_warp;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }

            uint64_t Size() const {
                return (uint64_t{size_high} << 32) | uint64_t{size_low};
            }
        };

        struct ZCullRegion {
            uint32_t width;
            uint32_t height;
            uint32_t depth;
            uint32_t offset;
            INSERT_PADDING_BYTES_NOINIT(0xC);
            uint32_t fetch_streams_once;
            union {
                BitField<0, 16, uint32_t> start_aliquot;
                BitField<16, 16, uint32_t> aliquot_count;
            } location;
            uint32_t aliquots_per_layer;
            uint32_t storage_address_high;
            uint32_t storage_address_low;
            uint32_t storage_limit_address_high;
            uint32_t storage_limit_address_low;

            GPUVAddr StorageAddress() const {
                return (GPUVAddr{storage_address_high} << 32) | GPUVAddr{storage_address_low};
            }
            GPUVAddr StorageLimitAddress() const {
                return (GPUVAddr{storage_limit_address_high} << 32) |
                       GPUVAddr{storage_limit_address_low};
            }
        };

        struct ZetaReadOnly {
            union {
                BitField<0, 1, uint32_t> enable_z;
                BitField<4, 1, uint32_t> enable_stencil;
            };
        };

        struct VertexAttribute {
            enum class Size : uint32_t {
                Invalid = 0x0,
                Size_R32_G32_B32_A32 = 0x01,
                Size_R32_G32_B32 = 0x02,
                Size_R16_G16_B16_A16 = 0x03,
                Size_R32_G32 = 0x04,
                Size_R16_G16_B16 = 0x05,
                Size_R8_G8_B8_A8 = 0x0A,
                Size_R16_G16 = 0x0F,
                Size_R32 = 0x12,
                Size_R8_G8_B8 = 0x13,
                Size_R8_G8 = 0x18,
                Size_R16 = 0x1B,
                Size_R8 = 0x1D,
                Size_A2_B10_G10_R10 = 0x30,
                Size_B10_G11_R11 = 0x31,
                Size_G8_R8 = 0x32,
                Size_X8_B8_G8_R8 = 0x33,
                Size_A8 = 0x34,
            };

            enum class Type : uint32_t {
                UnusedEnumDoNotUseBecauseItWillGoAway = 0,
                SNorm = 1,
                UNorm = 2,
                SInt = 3,
                UInt = 4,
                UScaled = 5,
                SScaled = 6,
                Float = 7,
            };

            union {
                BitField<0, 5, uint32_t> buffer;
                BitField<6, 1, uint32_t> constant;
                BitField<7, 14, uint32_t> offset;
                BitField<21, 6, Size> size;
                BitField<27, 3, Type> type;
                BitField<31, 1, uint32_t> bgra;
                uint32_t hex;
            };

            uint32_t ComponentCount() const {
                switch (size) {
                case Size::Size_R32_G32_B32_A32:
                    return 4;
                case Size::Size_R32_G32_B32:
                    return 3;
                case Size::Size_R16_G16_B16_A16:
                    return 4;
                case Size::Size_R32_G32:
                    return 2;
                case Size::Size_R16_G16_B16:
                    return 3;
                case Size::Size_R8_G8_B8_A8:
                case Size::Size_X8_B8_G8_R8:
                    return 4;
                case Size::Size_R16_G16:
                    return 2;
                case Size::Size_R32:
                    return 1;
                case Size::Size_R8_G8_B8:
                    return 3;
                case Size::Size_R8_G8:
                case Size::Size_G8_R8:
                    return 2;
                case Size::Size_R16:
                    return 1;
                case Size::Size_R8:
                case Size::Size_A8:
                    return 1;
                case Size::Size_A2_B10_G10_R10:
                    return 4;
                case Size::Size_B10_G11_R11:
                    return 3;
                default:
                    ASSERT(false);
                    return 1;
                }
            }

            uint32_t SizeInBytes() const {
                switch (size) {
                case Size::Size_R32_G32_B32_A32:
                    return 16;
                case Size::Size_R32_G32_B32:
                    return 12;
                case Size::Size_R16_G16_B16_A16:
                    return 8;
                case Size::Size_R32_G32:
                    return 8;
                case Size::Size_R16_G16_B16:
                    return 6;
                case Size::Size_R8_G8_B8_A8:
                case Size::Size_X8_B8_G8_R8:
                    return 4;
                case Size::Size_R16_G16:
                    return 4;
                case Size::Size_R32:
                    return 4;
                case Size::Size_R8_G8_B8:
                    return 3;
                case Size::Size_R8_G8:
                case Size::Size_G8_R8:
                    return 2;
                case Size::Size_R16:
                    return 2;
                case Size::Size_R8:
                case Size::Size_A8:
                    return 1;
                case Size::Size_A2_B10_G10_R10:
                    return 4;
                case Size::Size_B10_G11_R11:
                    return 4;
                default:
                    ASSERT(false);
                    return 1;
                }
            }

            std::string SizeString() const {
                switch (size) {
                case Size::Size_R32_G32_B32_A32:
                    return "32_32_32_32";
                case Size::Size_R32_G32_B32:
                    return "32_32_32";
                case Size::Size_R16_G16_B16_A16:
                    return "16_16_16_16";
                case Size::Size_R32_G32:
                    return "32_32";
                case Size::Size_R16_G16_B16:
                    return "16_16_16";
                case Size::Size_R8_G8_B8_A8:
                    return "8_8_8_8";
                case Size::Size_R16_G16:
                    return "16_16";
                case Size::Size_R32:
                    return "32";
                case Size::Size_R8_G8_B8:
                    return "8_8_8";
                case Size::Size_R8_G8:
                case Size::Size_G8_R8:
                    return "8_8";
                case Size::Size_R16:
                    return "16";
                case Size::Size_R8:
                case Size::Size_A8:
                    return "8";
                case Size::Size_A2_B10_G10_R10:
                    return "2_10_10_10";
                case Size::Size_B10_G11_R11:
                    return "10_11_11";
                default:
                    ASSERT(false);
                    return {};
                }
            }

            std::string TypeString() const {
                switch (type) {
                case Type::UnusedEnumDoNotUseBecauseItWillGoAway:
                    return "Unused";
                case Type::SNorm:
                    return "SNORM";
                case Type::UNorm:
                    return "UNORM";
                case Type::SInt:
                    return "SINT";
                case Type::UInt:
                    return "UINT";
                case Type::UScaled:
                    return "USCALED";
                case Type::SScaled:
                    return "SSCALED";
                case Type::Float:
                    return "FLOAT";
                }
                ASSERT(false);
                return {};
            }

            bool IsNormalized() const {
                return (type == Type::SNorm) || (type == Type::UNorm);
            }

            bool IsValid() const {
                return size != Size::Invalid;
            }

            bool operator<(const VertexAttribute& other) const {
                return hex < other.hex;
            }
        };
        static_assert(sizeof(VertexAttribute) == 0x4);

        struct MsaaSampleLocation {
            union {
                BitField<0, 4, uint32_t> x0;
                BitField<4, 4, uint32_t> y0;
                BitField<8, 4, uint32_t> x1;
                BitField<12, 4, uint32_t> y1;
                BitField<16, 4, uint32_t> x2;
                BitField<20, 4, uint32_t> y2;
                BitField<24, 4, uint32_t> x3;
                BitField<28, 4, uint32_t> y3;
            };

            constexpr std::pair<uint32_t, uint32_t> Location(int index) const {
                switch (index) {
                case 0:
                    return {x0, y0};
                case 1:
                    return {x1, y1};
                case 2:
                    return {x2, y2};
                case 3:
                    return {x3, y3};
                default:
                    ASSERT(false);
                    return {0, 0};
                }
            }
        };

        struct MultisampleCoverageToColor {
            union {
                BitField<0, 1, uint32_t> enable;
                BitField<4, 3, uint32_t> target;
            };
        };

        struct DecompressZetaSurface {
            union {
                BitField<0, 1, uint32_t> z_enable;
                BitField<4, 1, uint32_t> stencil_enable;
            };
        };

        struct ZetaSparse {
            enum class UnmappedCompare : uint32_t {
                Unmapped = 0,
                FailAlways = 1,
            };
            union {
                BitField<0, 1, uint32_t> enable;
                BitField<1, 1, UnmappedCompare> unmapped_compare;
            };
        };

        struct RtControl {
            union {
                BitField<0, 4, uint32_t> count;
                BitField<4, 3, uint32_t> target0;
                BitField<7, 3, uint32_t> target1;
                BitField<10, 3, uint32_t> target2;
                BitField<13, 3, uint32_t> target3;
                BitField<16, 3, uint32_t> target4;
                BitField<19, 3, uint32_t> target5;
                BitField<22, 3, uint32_t> target6;
                BitField<25, 3, uint32_t> target7;
            };

            uint32_t Map(std::size_t index) const {
                const std::array<uint32_t, NumRenderTargets> maps{target0, target1, target2, target3,
                                                             target4, target5, target6, target7};
                ASSERT(index < maps.size());
                return maps[index];
            }
        };

        struct CompressionThresholdSamples {
            uint32_t samples;

            uint32_t Samples() const {
                if (samples == 0) {
                    return 0;
                }
                return 1U << (samples - 1);
            }
        };

        struct PixelShaderInterlockControl {
            enum class TileMode : uint32_t {
                NoConflictDetect = 0,
                DetectSampleConflict = 1,
                DetectPixelConflict = 2,
            };
            enum class TileSize : uint32_t {
                Size_16x16 = 0,
                Size_8x8 = 1,
            };
            enum class FragmentOrder : uint32_t {
                FragmentOrdered = 0,
                FragmentUnordered = 1,
            };
            union {
                BitField<0, 2, TileMode> tile_mode;
                BitField<2, 1, TileSize> tile_size;
                BitField<3, 1, FragmentOrder> fragment_order;
            };
        };

        struct ZetaSize {
            enum class DimensionControl : uint32_t {
                DefineArraySize = 0,
                ArraySizeIsOne = 1,
            };

            uint32_t width;
            uint32_t height;
            union {
                BitField<0, 16, uint32_t> depth;
                BitField<16, 1, DimensionControl> dim_control;
            };
        };

        enum class PrimitiveTopology : uint32_t {
            Points = 0x0,
            Lines = 0x1,
            LineLoop = 0x2,
            LineStrip = 0x3,
            Triangles = 0x4,
            TriangleStrip = 0x5,
            TriangleFan = 0x6,
            Quads = 0x7,
            QuadStrip = 0x8,
            Polygon = 0x9,
            LinesAdjacency = 0xA,
            LineStripAdjacency = 0xB,
            TrianglesAdjacency = 0xC,
            TriangleStripAdjacency = 0xD,
            Patches = 0xE,
        };

        struct VertexArray {
            union {
                BitField<0, 16, uint32_t> start;
                BitField<16, 12, uint32_t> count;
                BitField<28, 3, PrimitiveTopology> topology;
            };
        };

        enum class PrimitiveTopologyOverride : uint32_t {
            None = 0x0,
            Points = 0x1,
            Lines = 0x2,
            LineStrip = 0x3,
            Triangles = 0x4,
            TriangleStrip = 0x5,
            LinesAdjacency = 0xA,
            LineStripAdjacency = 0xB,
            TrianglesAdjacency = 0xC,
            TriangleStripAdjacency = 0xD,
            Patches = 0xE,

            LegacyPoints = 0x1001,
            LegacyIndexedLines = 0x1002,
            LegacyIndexedTriangles = 0x1003,
            LegacyLines = 0x100F,
            LegacyLineStrip = 0x1010,
            LegacyIndexedLineStrip = 0x1011,
            LegacyTriangles = 0x1012,
            LegacyTriangleStrip = 0x1013,
            LegacyIndexedTriangleStrip = 0x1014,
            LegacyTriangleFan = 0x1015,
            LegacyIndexedTriangleFan = 0x1016,
            LegacyTriangleFanImm = 0x1017,
            LegacyLinesImm = 0x1018,
            LegacyIndexedTriangles2 = 0x101A,
            LegacyIndexedLines2 = 0x101B,
        };

        enum class DepthMode : uint32_t {
            MinusOneToOne = 0,
            ZeroToOne = 1,
        };

        enum class IndexFormat : uint32_t {
            UnsignedByte = 0x0,
            UnsignedShort = 0x1,
            UnsignedInt = 0x2,
        };

        enum class ComparisonOp : uint32_t {
            Never_D3D = 1,
            Less_D3D = 2,
            Equal_D3D = 3,
            LessEqual_D3D = 4,
            Greater_D3D = 5,
            NotEqual_D3D = 6,
            GreaterEqual_D3D = 7,
            Always_D3D = 8,

            Never_GL = 0x200,
            Less_GL = 0x201,
            Equal_GL = 0x202,
            LessEqual_GL = 0x203,
            Greater_GL = 0x204,
            NotEqual_GL = 0x205,
            GreaterEqual_GL = 0x206,
            Always_GL = 0x207,
        };

        enum class ClearReport : uint32_t {
            ZPassPixelCount = 0x01,
            ZCullStats = 0x02,
            StreamingPrimitivesNeededMinusSucceeded = 0x03,
            AlphaBetaClocks = 0x04,
            StreamingPrimitivesSucceeded = 0x10,
            StreamingPrimitivesNeeded = 0x11,
            VerticesGenerated = 0x12,
            PrimitivesGenerated = 0x13,
            VertexShaderInvocations = 0x15,
            TessellationInitInvocations = 0x16,
            TessellationShaderInvocations = 0x17,
            TessellationShaderPrimitivesGenerated = 0x18,
            GeometryShaderInvocations = 0x1A,
            GeometryShaderPrimitivesGenerated = 0x1B,
            ClipperInvocations = 0x1C,
            ClipperPrimitivesGenerated = 0x1D,
            PixelShaderInvocations = 0x1E,
            VtgPrimitivesOut = 0x1F,
        };

        enum class FrontFace : uint32_t {
            ClockWise = 0x900,
            CounterClockWise = 0x901,
        };

        enum class CullFace : uint32_t {
            Front = 0x404,
            Back = 0x405,
            FrontAndBack = 0x408,
        };

        struct Blend {
            enum class Equation : uint32_t {
                Add_D3D = 1,
                Subtract_D3D = 2,
                ReverseSubtract_D3D = 3,
                Min_D3D = 4,
                Max_D3D = 5,

                Add_GL = 0x8006,
                Min_GL = 0x8007,
                Max_GL = 0x8008,
                Subtract_GL = 0x800A,
                ReverseSubtract_GL = 0x800B
            };

            enum class Factor : uint32_t {
                Zero_D3D = 0x1,
                One_D3D = 0x2,
                SourceColor_D3D = 0x3,
                OneMinusSourceColor_D3D = 0x4,
                SourceAlpha_D3D = 0x5,
                OneMinusSourceAlpha_D3D = 0x6,
                DestAlpha_D3D = 0x7,
                OneMinusDestAlpha_D3D = 0x8,
                DestColor_D3D = 0x9,
                OneMinusDestColor_D3D = 0xA,
                SourceAlphaSaturate_D3D = 0xB,
                BothSourceAlpha_D3D = 0xC,
                OneMinusBothSourceAlpha_D3D = 0xD,
                BlendFactor_D3D = 0xE,
                OneMinusBlendFactor_D3D = 0xF,
                Source1Color_D3D = 0x10,
                OneMinusSource1Color_D3D = 0x11,
                Source1Alpha_D3D = 0x12,
                OneMinusSource1Alpha_D3D = 0x13,

                Zero_GL = 0x4000,
                One_GL = 0x4001,
                SourceColor_GL = 0x4300,
                OneMinusSourceColor_GL = 0x4301,
                SourceAlpha_GL = 0x4302,
                OneMinusSourceAlpha_GL = 0x4303,
                DestAlpha_GL = 0x4304,
                OneMinusDestAlpha_GL = 0x4305,
                DestColor_GL = 0x4306,
                OneMinusDestColor_GL = 0x4307,
                SourceAlphaSaturate_GL = 0x4308,
                ConstantColor_GL = 0xC001,
                OneMinusConstantColor_GL = 0xC002,
                ConstantAlpha_GL = 0xC003,
                OneMinusConstantAlpha_GL = 0xC004,
                Source1Color_GL = 0xC900,
                OneMinusSource1Color_GL = 0xC901,
                Source1Alpha_GL = 0xC902,
                OneMinusSource1Alpha_GL = 0xC903,
            };

            uint32_t separate_alpha;
            Equation color_op;
            Factor color_source;
            Factor color_dest;
            Equation alpha_op;
            Factor alpha_source;
            uint32_t enable_global_color_key;
            Factor alpha_dest;

            uint32_t single_rop_control_enable;
            uint32_t enable[NumRenderTargets];
        };

        struct BlendPerTarget {
            uint32_t separate_alpha;
            Blend::Equation color_op;
            Blend::Factor color_source;
            Blend::Factor color_dest;
            Blend::Equation alpha_op;
            Blend::Factor alpha_source;
            Blend::Factor alpha_dest;
            INSERT_PADDING_BYTES_NOINIT(0x4);
        };
        static_assert(sizeof(BlendPerTarget) == 0x20);

        enum class PolygonMode : uint32_t {
            Point = 0x1B00,
            Line = 0x1B01,
            Fill = 0x1B02,
        };

        enum class ShadowRamControl : uint32_t {
            // write value to shadow ram
            Track = 0,
            // write value to shadow ram ( with validation ??? )
            TrackWithFilter = 1,
            // only write to real hw register
            Passthrough = 2,
            // write value from shadow ram to real hw register
            Replay = 3,
        };

        enum class ViewportSwizzle : uint32_t {
            PositiveX = 0,
            NegativeX = 1,
            PositiveY = 2,
            NegativeY = 3,
            PositiveZ = 4,
            NegativeZ = 5,
            PositiveW = 6,
            NegativeW = 7,
        };

        enum class SamplerBinding : uint32_t {
            Independently = 0,
            ViaHeaderBinding = 1,
        };

        struct TileMode {
            enum class DimensionControl : uint32_t {
                DefineArraySize = 0,
                DefineDepthSize = 1,
            };
            union {
                BitField<0, 4, uint32_t> block_width;
                BitField<4, 4, uint32_t> block_height;
                BitField<8, 4, uint32_t> block_depth;
                BitField<12, 1, uint32_t> is_pitch_linear;
                BitField<16, 1, DimensionControl> dim_control;
            };
        };
        static_assert(sizeof(TileMode) == 4);

        struct RenderTargetConfig {
            uint32_t address_high;
            uint32_t address_low;
            uint32_t width;
            uint32_t height;
            Tegra::RenderTargetFormat format;
            TileMode tile_mode;
            union {
                BitField<0, 16, uint32_t> depth;
                BitField<16, 1, uint32_t> volume;
            };
            uint32_t array_pitch;
            uint32_t base_layer;
            uint32_t mark_ieee_clean;
            INSERT_PADDING_BYTES_NOINIT(0x18);

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };
        static_assert(sizeof(RenderTargetConfig) == 0x40);

        struct ColorMask {
            union {
                uint32_t raw;
                BitField<0, 1, uint32_t> R;
                BitField<4, 1, uint32_t> G;
                BitField<8, 1, uint32_t> B;
                BitField<12, 1, uint32_t> A;
            };
        };

        struct ViewportTransform {
            float scale_x;
            float scale_y;
            float scale_z;
            float translate_x;
            float translate_y;
            float translate_z;

            union {
                uint32_t raw;
                BitField<0, 3, ViewportSwizzle> x;
                BitField<4, 3, ViewportSwizzle> y;
                BitField<8, 3, ViewportSwizzle> z;
                BitField<12, 3, ViewportSwizzle> w;
            } swizzle;

            union {
                BitField<0, 5, uint32_t> x;
                BitField<8, 5, uint32_t> y;
            } snap_grid_precision;

            Common::Rectangle<float> GetRect() const {
                return {
                    GetX(),               // left
                    GetY() + GetHeight(), // top
                    GetX() + GetWidth(),  // right
                    GetY()                // bottom
                };
            }

            float GetX() const {
                return std::max(0.0f, translate_x - std::fabs(scale_x));
            }

            float GetY() const {
                return std::max(0.0f, translate_y - std::fabs(scale_y));
            }

            float GetWidth() const {
                return translate_x + std::fabs(scale_x) - GetX();
            }

            float GetHeight() const {
                return translate_y + std::fabs(scale_y) - GetY();
            }
        };
        static_assert(sizeof(ViewportTransform) == 0x20);

        struct Viewport {
            enum class PixelCenter : uint32_t {
                HalfIntegers = 0,
                Integers = 1,
            };

            union {
                BitField<0, 16, uint32_t> x;
                BitField<16, 16, uint32_t> width;
            };
            union {
                BitField<0, 16, uint32_t> y;
                BitField<16, 16, uint32_t> height;
            };
            float depth_range_near;
            float depth_range_far;
        };
        static_assert(sizeof(Viewport) == 0x10);

        struct Window {
            union {
                uint32_t raw_x;
                BitField<0, 16, uint32_t> x_min;
                BitField<16, 16, uint32_t> x_max;
            };
            union {
                uint32_t raw_y;
                BitField<0, 16, uint32_t> y_min;
                BitField<16, 16, uint32_t> y_max;
            };
        };
        static_assert(sizeof(Window) == 0x8);

        struct ClipIdExtent {
            union {
                BitField<0, 16, uint32_t> x;
                BitField<16, 16, uint32_t> width;
            };
            union {
                BitField<0, 16, uint32_t> y;
                BitField<16, 16, uint32_t> height;
            };
        };
        static_assert(sizeof(ClipIdExtent) == 0x8);

        enum class VisibleCallLimit : uint32_t {
            Limit0 = 0,
            Limit1 = 1,
            Limit2 = 2,
            Limit4 = 3,
            Limit8 = 4,
            Limit16 = 5,
            Limit32 = 6,
            Limit64 = 7,
            Limit128 = 8,
            None = 15,
        };

        struct StatisticsCounter {
            union {
                BitField<0, 1, uint32_t> da_vertices;
                BitField<1, 1, uint32_t> da_primitives;
                BitField<2, 1, uint32_t> vs_invocations;
                BitField<3, 1, uint32_t> gs_invocations;
                BitField<4, 1, uint32_t> gs_primitives;
                BitField<5, 1, uint32_t> streaming_primitives_succeeded;
                BitField<6, 1, uint32_t> streaming_primitives_needed;
                BitField<7, 1, uint32_t> clipper_invocations;
                BitField<8, 1, uint32_t> clipper_primitives;
                BitField<9, 1, uint32_t> ps_invocations;
                BitField<11, 1, uint32_t> ti_invocations;
                BitField<12, 1, uint32_t> ts_invocations;
                BitField<13, 1, uint32_t> ts_primitives;
                BitField<14, 1, uint32_t> total_streaming_primitives_needed_succeeded;
                BitField<10, 1, uint32_t> vtg_primitives_out;
                BitField<15, 1, uint32_t> alpha_beta_clocks;
            };
        };

        struct ClearRect {
            union {
                BitField<0, 16, uint32_t> x_min;
                BitField<16, 16, uint32_t> x_max;
            };
            union {
                BitField<0, 16, uint32_t> y_min;
                BitField<16, 16, uint32_t> y_max;
            };
        };

        struct VertexBuffer {
            uint32_t first;
            uint32_t count;
        };

        struct InvalidateShaderCacheNoWFI {
            union {
                BitField<0, 1, uint32_t> instruction;
                BitField<4, 1, uint32_t> global_data;
                BitField<12, 1, uint32_t> constant;
            };
        };

        struct ZCullSerialization {
            enum class Applied : uint32_t {
                Always = 0,
                LateZ = 1,
                OutOfGamutZ = 2,
                LateZOrOutOfGamutZ = 3,
            };
            union {
                BitField<0, 1, uint32_t> enable;
                BitField<4, 2, Applied> applied;
            };
        };

        struct ZCullDirFormat {
            enum class Zdir : uint32_t {
                Less = 0,
                Greater = 1,
            };
            enum class Zformat : uint32_t {
                MSB = 0,
                FP = 1,
                Ztrick = 2,
                Zf32 = 3,
            };

            union {
                BitField<0, 16, Zdir> dir;
                BitField<16, 16, Zformat> format;
            };
        };

        struct IteratedBlend {
            union {
                BitField<0, 1, uint32_t> enable;
                BitField<1, 1, uint32_t> enable_alpha;
            };
            uint32_t pass_count;
        };

        struct ZCullCriterion {
            enum class Sfunc : uint32_t {
                Never = 0,
                Less = 1,
                Equal = 2,
                LessOrEqual = 3,
                Greater = 4,
                NotEqual = 5,
                GreaterOrEqual = 6,
                Always = 7,
            };

            union {
                BitField<0, 8, Sfunc> sfunc;
                BitField<8, 1, uint32_t> no_invalidate;
                BitField<9, 1, uint32_t> force_match;
                BitField<16, 8, uint32_t> sref;
                BitField<24, 8, uint32_t> smask;
            };
        };

        struct LoadIteratedBlend {
            enum class Test : uint32_t {
                False = 0,
                True = 1,
                Equal = 2,
                NotEqual = 3,
                LessThan = 4,
                LessOrEqual = 5,
                Greater = 6,
                GreaterOrEqual = 7,
            };
            enum class Operation : uint32_t {
                AddProducts = 0,
                SubProducts = 1,
                Min = 2,
                Max = 3,
                Reciprocal = 4,
                Add = 5,
                Sub = 6,
            };
            enum class OperandA : uint32_t {
                SrcRGB = 0,
                DstRGB = 1,
                SrcAAA = 2,
                DstAAA = 3,
                Temp0_RGB = 4,
                Temp1_RGB = 5,
                Temp2_RGB = 6,
                PBR_RGB = 7,
            };
            enum class OperandB : uint32_t {
                Zero = 0,
                One = 1,
                SrcRGB = 2,
                SrcAAA = 3,
                OneMinusSrcAAA = 4,
                DstRGB = 5,
                DstAAA = 6,
                OneMinusDstAAA = 7,
                Temp0_RGB = 9,
                Temp1_RGB = 10,
                Temp2_RGB = 11,
                PBR_RGB = 12,
                ConstRGB = 13,
                ZeroATimesB = 14,
            };
            enum class Swizzle : uint32_t {
                RGB = 0,
                GBR = 1,
                RRR = 2,
                GGG = 3,
                BBB = 4,
                RToA = 5,
            };
            enum class WriteMask : uint32_t {
                RGB = 0,
                ROnly = 1,
                GOnly = 2,
                BOnly = 3,
            };
            enum class Pass : uint32_t {
                Temp0 = 0,
                Temp1 = 1,
                Temp2 = 2,
                None = 3,
            };

            uint32_t instruction_ptr;
            union {
                BitField<0, 3, Test> test;
                BitField<3, 3, Operation> operation;
                BitField<6, 3, uint32_t> const_input;
                BitField<9, 3, OperandA> operand_a;
                BitField<12, 4, OperandB> operand_b;
                BitField<16, 3, OperandA> operand_c;
                BitField<19, 4, OperandB> operand_d;
                BitField<23, 3, Swizzle> output_swizzle;
                BitField<26, 2, WriteMask> output_mask;
                BitField<28, 2, Pass> output_pass;
                BitField<31, 1, uint32_t> test_enabled;
            };
        };

        struct ScissorTest {
            uint32_t enable;
            union {
                BitField<0, 16, uint32_t> min_x;
                BitField<16, 16, uint32_t> max_x;
            };
            union {
                BitField<0, 16, uint32_t> min_y;
                BitField<16, 16, uint32_t> max_y;
            };
            INSERT_PADDING_BYTES_NOINIT(0x4);
        };
        static_assert(sizeof(ScissorTest) == 0x10);

        struct VPCPerf {
            union {
                BitField<0, 8, uint32_t> culled_small_lines;
                BitField<8, 8, uint32_t> culled_small_triangles;
                BitField<16, 8, uint32_t> nonculled_lines_and_points;
                BitField<24, 8, uint32_t> nonculled_triangles;
            };
        };

        struct ConstantColorRendering {
            uint32_t enabled;
            uint32_t red;
            uint32_t green;
            uint32_t blue;
            uint32_t alpha;
        };

        struct VertexStreamSubstitute {
            uint32_t address_high;
            uint32_t address_low;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        struct VTGWarpWatermarks {
            union {
                BitField<0, 16, uint32_t> low;
                BitField<16, 16, uint32_t> high;
            };
        };

        struct SampleMask {
            struct Target {
                union {
                    BitField<0, 1, uint32_t> raster_out;
                    BitField<4, 1, uint32_t> color_target;
                };
                uint32_t target;
            };
            struct Pos {
                uint32_t x0_y0;
                uint32_t x1_y0;
                uint32_t x0_y1;
                uint32_t x1_y1;
            };
        };

        enum class NonMultisampledZ : uint32_t {
            PerSample = 0,
            PixelCenter = 1,
        };

        enum class TIRMode : uint32_t {
            Disabled = 0,
            RasterNTargetM = 1,
        };

        enum class AntiAliasRaster : uint32_t {
            Mode1x1 = 0,
            Mode2x2 = 2,
            Mode4x2_D3D = 4,
            Mode2x1_D3D = 5,
            Mode4x4 = 6,
        };

        struct SurfaceClipIDMemory {
            uint32_t address_high;
            uint32_t address_low;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        struct TIRModulation {
            enum class Component : uint32_t {
                None = 0,
                RGB = 1,
                AlphaOnly = 2,
                RGBA = 3,
            };
            enum class Function : uint32_t {
                Linear = 0,
                Table = 1,
            };
            Component component;
            Function function;
        };

        struct Zeta {
            uint32_t address_high;
            uint32_t address_low;
            Tegra::DepthFormat format;
            TileMode tile_mode;
            uint32_t array_pitch;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        struct SurfaceClip {
            union {
                BitField<0, 16, uint32_t> x;
                BitField<16, 16, uint32_t> width;
            };
            union {
                BitField<0, 16, uint32_t> y;
                BitField<16, 16, uint32_t> height;
            };
        };

        enum class L2CacheControlPolicy : uint32_t {
            First = 0,
            Normal = 1,
            Last = 2,
        };

        struct L2CacheVAFRequests {
            union {
                BitField<0, 1, uint32_t> system_memory_volatile;
                BitField<4, 2, L2CacheControlPolicy> policy;
            };
        };

        enum class ViewportMulticast : uint32_t {
            ViewportOrder = 0,
            PrimitiveOrder = 1,
        };

        struct TIRModulationCoeff {
            union {
                BitField<0, 8, uint32_t> table_v0;
                BitField<8, 8, uint32_t> table_v1;
                BitField<16, 8, uint32_t> table_v2;
                BitField<24, 8, uint32_t> table_v3;
            };
        };
        static_assert(sizeof(TIRModulationCoeff) == 0x4);

        struct DrawTexture {
            int32_t dst_x0;
            int32_t dst_y0;
            int32_t dst_width;
            int32_t dst_height;
            int64_t dx_du;
            int64_t dy_dv;
            uint32_t src_sampler;
            uint32_t src_texture;
            int32_t src_x0;
            int32_t src_y0;
        };
        static_assert(sizeof(DrawTexture) == 0x30);

        struct ReduceColorThreshold {
            union {
                BitField<0, 8, uint32_t> all_hit_once;
                BitField<16, 8, uint32_t> all_covered;
            };
        };

        struct ClearControl {
            union {
                BitField<0, 1, uint32_t> respect_stencil_mask;
                BitField<4, 1, uint32_t> use_clear_rect;
                BitField<8, 1, uint32_t> use_scissor;
                BitField<12, 1, uint32_t> use_viewport_clip0;
            };
        };

        struct L2CacheRopNonInterlockedReads {
            union {
                BitField<4, 2, L2CacheControlPolicy> policy;
            };
        };

        struct VertexOutputAttributeSkipMasks {
            struct Attributes {
                union {
                    BitField<0, 1, uint32_t> attribute0_comp0;
                    BitField<1, 1, uint32_t> attribute0_comp1;
                    BitField<2, 1, uint32_t> attribute0_comp2;
                    BitField<3, 1, uint32_t> attribute0_comp3;
                    BitField<4, 1, uint32_t> attribute1_comp0;
                    BitField<5, 1, uint32_t> attribute1_comp1;
                    BitField<6, 1, uint32_t> attribute1_comp2;
                    BitField<7, 1, uint32_t> attribute1_comp3;
                    BitField<8, 1, uint32_t> attribute2_comp0;
                    BitField<9, 1, uint32_t> attribute2_comp1;
                    BitField<10, 1, uint32_t> attribute2_comp2;
                    BitField<11, 1, uint32_t> attribute2_comp3;
                    BitField<12, 1, uint32_t> attribute3_comp0;
                    BitField<13, 1, uint32_t> attribute3_comp1;
                    BitField<14, 1, uint32_t> attribute3_comp2;
                    BitField<15, 1, uint32_t> attribute3_comp3;
                    BitField<16, 1, uint32_t> attribute4_comp0;
                    BitField<17, 1, uint32_t> attribute4_comp1;
                    BitField<18, 1, uint32_t> attribute4_comp2;
                    BitField<19, 1, uint32_t> attribute4_comp3;
                    BitField<20, 1, uint32_t> attribute5_comp0;
                    BitField<21, 1, uint32_t> attribute5_comp1;
                    BitField<22, 1, uint32_t> attribute5_comp2;
                    BitField<23, 1, uint32_t> attribute5_comp3;
                    BitField<24, 1, uint32_t> attribute6_comp0;
                    BitField<25, 1, uint32_t> attribute6_comp1;
                    BitField<26, 1, uint32_t> attribute6_comp2;
                    BitField<27, 1, uint32_t> attribute6_comp3;
                    BitField<28, 1, uint32_t> attribute7_comp0;
                    BitField<29, 1, uint32_t> attribute7_comp1;
                    BitField<30, 1, uint32_t> attribute7_comp2;
                    BitField<31, 1, uint32_t> attribute7_comp3;
                };
            };

            std::array<Attributes, 2> a;
            std::array<Attributes, 2> b;
        };

        struct TIRControl {
            union {
                BitField<0, 1, uint32_t> z_pass_pixel_count_use_raster_samples;
                BitField<4, 1, uint32_t> alpha_coverage_use_raster_samples;
                BitField<1, 1, uint32_t> reduce_coverage;
            };
        };

        enum class FillViaTriangleMode : uint32_t {
            Disabled = 0,
            FillAll = 1,
            FillBoundingBox = 2,
        };

        struct PsTicketDispenserValue {
            union {
                BitField<0, 8, uint32_t> index;
                BitField<8, 16, uint32_t> value;
            };
        };

        struct RegisterWatermarks {
            union {
                BitField<0, 16, uint32_t> low;
                BitField<16, 16, uint32_t> high;
            };
        };

        enum class InvalidateCacheLines : uint32_t {
            All = 0,
            One = 1,
        };

        struct InvalidateTextureDataCacheNoWfi {
            union {
                BitField<0, 1, InvalidateCacheLines> lines;
                BitField<4, 22, uint32_t> tag;
            };
        };

        struct ZCullRegionEnable {
            union {
                BitField<0, 1, uint32_t> enable_z;
                BitField<4, 1, uint32_t> enable_stencil;
                BitField<1, 1, uint32_t> rect_clear;
                BitField<2, 1, uint32_t> use_rt_array_index;
                BitField<5, 16, uint32_t> rt_array_index;
                BitField<3, 1, uint32_t> make_conservative;
            };
        };

        enum class FillMode : uint32_t {
            Point = 1,
            Wireframe = 2,
            Solid = 3,
        };

        enum class ShadeMode : uint32_t {
            Flat = 0x1,
            Gouraud = 0x2,
            GL_Flat = 0x1D00,
            GL_Smooth = 0x1D01,
        };

        enum class AlphaToCoverageDither : uint32_t {
            Footprint_1x1 = 0,
            Footprint_2x2 = 1,
            Footprint_1x1_Virtual = 2,
        };

        struct InlineIndex4x8 {
            union {
                BitField<0, 30, uint32_t> count;
                BitField<30, 2, uint32_t> start;
            };
            union {
                BitField<0, 8, uint32_t> index0;
                BitField<8, 8, uint32_t> index1;
                BitField<16, 8, uint32_t> index2;
                BitField<24, 8, uint32_t> index3;
            };
        };

        enum class D3DCullMode : uint32_t {
            None = 0,
            CW = 1,
            CCW = 2,
        };

        struct BlendColor {
            float r;
            float g;
            float b;
            float a;
        };

        struct StencilOp {
            enum class Op : uint32_t {
                Keep_D3D = 1,
                Zero_D3D = 2,
                Replace_D3D = 3,
                IncrSaturate_D3D = 4,
                DecrSaturate_D3D = 5,
                Invert_D3D = 6,
                Incr_D3D = 7,
                Decr_D3D = 8,

                Keep_GL = 0x1E00,
                Zero_GL = 0,
                Replace_GL = 0x1E01,
                IncrSaturate_GL = 0x1E02,
                DecrSaturate_GL = 0x1E03,
                Invert_GL = 0x150A,
                Incr_GL = 0x8507,
                Decr_GL = 0x8508,
            };

            Op fail;
            Op zfail;
            Op zpass;
            ComparisonOp func;
        };

        struct PsSaturate {
            // Opposite of DepthMode
            enum class Depth : uint32_t {
                ZeroToOne = 0,
                MinusOneToOne = 1,
            };

            union {
                BitField<0, 1, uint32_t> output0_enable;
                BitField<1, 1, Depth> output0_range;
                BitField<4, 1, uint32_t> output1_enable;
                BitField<5, 1, Depth> output1_range;
                BitField<8, 1, uint32_t> output2_enable;
                BitField<9, 1, Depth> output2_range;
                BitField<12, 1, uint32_t> output3_enable;
                BitField<13, 1, Depth> output3_range;
                BitField<16, 1, uint32_t> output4_enable;
                BitField<17, 1, Depth> output4_range;
                BitField<20, 1, uint32_t> output5_enable;
                BitField<21, 1, Depth> output5_range;
                BitField<24, 1, uint32_t> output6_enable;
                BitField<25, 1, Depth> output6_range;
                BitField<28, 1, uint32_t> output7_enable;
                BitField<29, 1, Depth> output7_range;
            };

            bool AnyEnabled() const {
                return output0_enable || output1_enable || output2_enable || output3_enable ||
                       output4_enable || output5_enable || output6_enable || output7_enable;
            }
        };

        struct WindowOrigin {
            enum class Mode : uint32_t {
                UpperLeft = 0,
                LowerLeft = 1,
            };
            union {
                BitField<0, 1, Mode> mode;
                BitField<4, 1, uint32_t> flip_y;
            };
        };

        struct IteratedBlendConstants {
            uint32_t r;
            uint32_t g;
            uint32_t b;
            INSERT_PADDING_BYTES_NOINIT(0x4);
        };
        static_assert(sizeof(IteratedBlendConstants) == 0x10);

        struct UserClip {
            struct Enable {
                union {
                    uint32_t raw;
                    BitField<0, 1, uint32_t> plane0;
                    BitField<1, 1, uint32_t> plane1;
                    BitField<2, 1, uint32_t> plane2;
                    BitField<3, 1, uint32_t> plane3;
                    BitField<4, 1, uint32_t> plane4;
                    BitField<5, 1, uint32_t> plane5;
                    BitField<6, 1, uint32_t> plane6;
                    BitField<7, 1, uint32_t> plane7;
                };

                bool AnyEnabled() const {
                    return plane0 || plane1 || plane2 || plane3 || plane4 || plane5 || plane6 ||
                           plane7;
                }
            };

            struct Op {
                enum class ClipOrCull : uint32_t {
                    Clip = 0,
                    Cull = 1,
                };

                union {
                    uint32_t raw;
                    BitField<0, 1, ClipOrCull> plane0;
                    BitField<4, 1, ClipOrCull> plane1;
                    BitField<8, 1, ClipOrCull> plane2;
                    BitField<12, 1, ClipOrCull> plane3;
                    BitField<16, 1, ClipOrCull> plane4;
                    BitField<20, 1, ClipOrCull> plane5;
                    BitField<24, 1, ClipOrCull> plane6;
                    BitField<28, 1, ClipOrCull> plane7;
                };
            };
        };

        struct AntiAliasAlphaControl {
            union {
                BitField<0, 1, uint32_t> alpha_to_coverage;
                BitField<4, 1, uint32_t> alpha_to_one;
            };
        };

        struct RenderEnable {
            enum class Override : uint32_t {
                UseRenderEnable = 0,
                AlwaysRender = 1,
                NeverRender = 2,
            };

            enum class Mode : uint32_t {
                False = 0,
                True = 1,
                Conditional = 2,
                IfEqual = 3,
                IfNotEqual = 4,
            };

            uint32_t address_high;
            uint32_t address_low;
            Mode mode;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        struct TexSampler {
            uint32_t address_high;
            uint32_t address_low;
            uint32_t limit;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        struct TexHeader {
            uint32_t address_high;
            uint32_t address_low;
            uint32_t limit;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        enum class ZCullRegionFormat : uint32_t {
            Z_4x4 = 0,
            ZS_4x4 = 1,
            Z_4x2 = 2,
            Z_2x4 = 3,
            Z_16x8_4x4 = 4,
            Z_8x8_4x2 = 5,
            Z_8x8_2x4 = 6,
            Z_16x16_4x8 = 7,
            Z_4x8_2x2 = 8,
            ZS_16x8_4x2 = 9,
            ZS_16x8_2x4 = 10,
            ZS_8x8_2x2 = 11,
            Z_4x8_1x1 = 12,
        };

        struct RtLayer {
            enum class Control {
                LayerSelectsLayer = 0,
                GeometryShaderSelectsLayer = 1,
            };

            union {
                BitField<0, 16, uint32_t> layer;
                BitField<16, 1, uint32_t> control;
            };
        };

        struct InlineIndex2x16 {
            union {
                BitField<0, 31, uint32_t> count;
                BitField<31, 1, uint32_t> start_odd;
            };
            union {
                BitField<0, 16, uint32_t> even;
                BitField<16, 16, uint32_t> odd;
            };
        };

        struct VertexGlobalBaseOffset {
            uint32_t address_high;
            uint32_t address_low;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        struct ZCullRegionPixelOffset {
            uint32_t width;
            uint32_t height;
        };

        struct PointSprite {
            enum class RMode : uint32_t {
                Zero = 0,
                FromR = 1,
                FromS = 2,
            };
            enum class Origin : uint32_t {
                Bottom = 0,
                Top = 1,
            };
            enum class Texture : uint32_t {
                Passthrough = 0,
                Generate = 1,
            };

            union {
                BitField<0, 2, RMode> rmode;
                BitField<2, 1, Origin> origin;
                BitField<3, 1, Texture> texture0;
                BitField<4, 1, Texture> texture1;
                BitField<5, 1, Texture> texture2;
                BitField<6, 1, Texture> texture3;
                BitField<7, 1, Texture> texture4;
                BitField<8, 1, Texture> texture5;
                BitField<9, 1, Texture> texture6;
                BitField<10, 1, Texture> texture7;
                BitField<11, 1, Texture> texture8;
                BitField<12, 1, Texture> texture9;
            };
        };

        struct ProgramRegion {
            uint32_t address_high;
            uint32_t address_low;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        struct DefaultAttributes {
            enum class Diffuse : uint32_t {
                Vector_0001 = 0,
                Vector_1111 = 1,
            };
            enum class Specular : uint32_t {
                Vector_0000 = 0,
                Vector_0001 = 1,
            };
            enum class Vector : uint32_t {
                Vector_0000 = 0,
                Vector_0001 = 1,
            };
            enum class FixedFncTexture : uint32_t {
                Vector_0000 = 0,
                Vector_0001 = 1,
            };
            enum class DX9Color0 : uint32_t {
                Vector_0000 = 0,
                Vector_1111 = 1,
            };
            enum class DX9Color1To15 : uint32_t {
                Vector_0000 = 0,
                Vector_0001 = 1,
            };

            union {
                BitField<0, 1, Diffuse> color_front_diffuse;
                BitField<1, 1, Specular> color_front_specular;
                BitField<2, 1, Vector> generic_vector;
                BitField<3, 1, FixedFncTexture> fixed_fnc_texture;
                BitField<4, 1, DX9Color0> dx9_color0;
                BitField<5, 1, DX9Color1To15> dx9_color1_to_15;
            };
        };

        struct Draw {
            enum class PrimitiveId : uint32_t {
                First = 0,
                Unchanged = 1,
            };
            enum class InstanceId : uint32_t {
                First = 0,
                Subsequent = 1,
                Unchanged = 2,
            };
            enum class SplitMode : uint32_t {
                NormalBeginNormal = 0,
                NormalBeginOpen = 1,
                OpenBeginOpen = 2,
                OpenBeginNormal = 3,
            };

            uint32_t end;
            union {
                uint32_t begin;
                BitField<0, 16, PrimitiveTopology> topology;
                BitField<24, 1, PrimitiveId> primitive_id;
                BitField<26, 2, InstanceId> instance_id;
                BitField<29, 2, SplitMode> split_mode;
            };
        };

        struct VertexIdCopy {
            union {
                BitField<0, 1, uint32_t> enable;
                BitField<4, 8, uint32_t> attribute_slot;
            };
        };

        struct ShaderBasedCull {
            union {
                BitField<1, 1, uint32_t> batch_cull_enable;
                BitField<0, 1, uint32_t> before_fetch_enable;
            };
        };

        struct ClassVersion {
            union {
                BitField<0, 16, uint32_t> current;
                BitField<16, 16, uint32_t> oldest_supported;
            };
        };

        struct PrimitiveRestart {
            uint32_t enabled;
            uint32_t index;
        };

        struct OutputVertexId {
            union {
                BitField<12, 1, uint32_t> uses_array_start;
            };
        };

        enum class PointCenterMode : uint32_t {
            GL = 0,
            D3D = 1,
        };

        enum class LineSmoothParams : uint32_t {
            Falloff_1_00 = 0,
            Falloff_1_33 = 1,
            Falloff_1_66 = 2,
        };

        struct LineSmoothEdgeTable {
            union {
                BitField<0, 8, uint32_t> v0;
                BitField<8, 8, uint32_t> v1;
                BitField<16, 8, uint32_t> v2;
                BitField<24, 8, uint32_t> v3;
            };
        };

        struct LineStippleParams {
            union {
                BitField<0, 8, uint32_t> factor;
                BitField<8, 16, uint32_t> pattern;
            };
        };

        enum class ProvokingVertex : uint32_t {
            First = 0,
            Last = 1,
        };

        struct ShaderControl {
            enum class Partial : uint32_t {
                Zero = 0,
                Infinity = 1,
            };
            enum class FP32NanBehavior : uint32_t {
                Legacy = 0,
                FP64Compatible = 1,
            };
            enum class FP32F2INanBehavior : uint32_t {
                PassZero = 0,
                PassIndefinite = 1,
            };

            union {
                BitField<0, 1, Partial> default_partial;
                BitField<1, 1, FP32NanBehavior> fp32_nan_behavior;
                BitField<2, 1, FP32F2INanBehavior> fp32_f2i_nan_behavior;
            };
        };

        struct SphVersion {
            union {
                BitField<0, 16, uint32_t> current;
                BitField<16, 16, uint32_t> oldest_supported;
            };
        };

        struct AlphaToCoverageOverride {
            union {
                BitField<0, 1, uint32_t> qualify_by_anti_alias_enable;
                BitField<1, 1, uint32_t> qualify_by_ps_sample_mask_enable;
            };
        };

        struct AamVersion {
            union {
                BitField<0, 16, uint32_t> current;
                BitField<16, 16, uint32_t> oldest_supported;
            };
        };

        struct IndexBuffer {
            uint32_t start_addr_high;
            uint32_t start_addr_low;
            uint32_t limit_addr_high;
            uint32_t limit_addr_low;
            IndexFormat format;
            uint32_t first;
            uint32_t count;

            unsigned FormatSizeInBytes() const {
                switch (format) {
                case IndexFormat::UnsignedByte:
                    return 1;
                case IndexFormat::UnsignedShort:
                    return 2;
                case IndexFormat::UnsignedInt:
                    return 4;
                }
                ASSERT(false);
                return 1;
            }

            GPUVAddr StartAddress() const {
                return (GPUVAddr{start_addr_high} << 32) | GPUVAddr{start_addr_low};
            }

            GPUVAddr EndAddress() const {
                return (GPUVAddr{limit_addr_high} << 32) | GPUVAddr{limit_addr_low};
            }

            /// Adjust the index buffer offset so it points to the first desired index.
            GPUVAddr IndexStart() const {
                return StartAddress() + size_t{first} * size_t{FormatSizeInBytes()};
            }
        };

        struct IndexBufferSmall {
            union {
                uint32_t raw;
                BitField<0, 16, uint32_t> first;
                BitField<16, 12, uint32_t> count;
                BitField<28, 4, PrimitiveTopology> topology;
            };
        };

        struct VertexStreamInstances {
            std::array<uint32_t, NumVertexArrays> is_instanced;

            /// Returns whether the vertex array specified by index is supposed to be
            /// accessed per instance or not.
            bool IsInstancingEnabled(std::size_t index) const {
                return is_instanced[index];
            }
        };

        struct AttributePointSize {
            union {
                BitField<0, 1, uint32_t> enabled;
                BitField<4, 8, uint32_t> slot;
            };
        };

        struct ViewportClipControl {
            enum class GeometryGuardband : uint32_t {
                Scale256 = 0,
                Scale1 = 1,
            };
            enum class GeometryClip : uint32_t {
                WZero = 0,
                Passthrough = 1,
                FrustumXY = 2,
                FrustumXYZ = 3,
                WZeroNoZCull = 4,
                FrustumZ = 5,
                WZeroTriFillOrClip = 6,
            };
            enum class GeometryGuardbandZ : uint32_t {
                SameAsXY = 0,
                Scale256 = 1,
                Scale1 = 2,
            };

            union {
                BitField<0, 1, uint32_t> depth_0_to_1;
                BitField<3, 1, uint32_t> pixel_min_z;
                BitField<4, 1, uint32_t> pixel_max_z;
                BitField<7, 1, GeometryGuardband> geometry_guardband;
                BitField<11, 3, GeometryClip> geometry_clip;
                BitField<1, 2, GeometryGuardbandZ> geometry_guardband_z;
            };
        };

        enum class PrimitiveTopologyControl : uint32_t {
            UseInBeginMethods = 0,
            UseSeparateState = 1,
        };

        struct WindowClip {
            enum class Type : uint32_t {
                Inclusive = 0,
                Exclusive = 1,
                ClipAll = 2,
            };

            uint32_t enable;
            Type type;
        };

        enum class InvalidateZCull : uint32_t {
            Invalidate = 0,
        };

        struct ZCull {
            union {
                BitField<0, 1, uint32_t> z_enable;
                BitField<1, 1, uint32_t> stencil_enable;
            };
            union {
                BitField<0, 1, uint32_t> z_min_enbounded;
                BitField<1, 1, uint32_t> z_max_unbounded;
            };
        };

        struct LogicOp {
            enum class Op : uint32_t {
                Clear = 0x1500,
                And = 0x1501,
                AndReverse = 0x1502,
                Copy = 0x1503,
                AndInverted = 0x1504,
                NoOp = 0x1505,
                Xor = 0x1506,
                Or = 0x1507,
                Nor = 0x1508,
                Equiv = 0x1509,
                Invert = 0x150A,
                OrReverse = 0x150B,
                CopyInverted = 0x150C,
                OrInverted = 0x150D,
                Nand = 0x150E,
                Set = 0x150F,
            };

            uint32_t enable;
            Op op;
        };

        struct ClearSurface {
            union {
                uint32_t raw;
                BitField<0, 1, uint32_t> Z;
                BitField<1, 1, uint32_t> S;
                BitField<2, 1, uint32_t> R;
                BitField<3, 1, uint32_t> G;
                BitField<4, 1, uint32_t> B;
                BitField<5, 1, uint32_t> A;
                BitField<6, 4, uint32_t> RT;
                BitField<10, 16, uint32_t> layer;
            };
        };

        struct ReportSemaphore {
            struct Compare {
                uint32_t initial_sequence;
                uint32_t initial_mode;
                uint32_t unknown1;
                uint32_t unknown2;
                uint32_t current_sequence;
                uint32_t current_mode;
            };

            enum class Operation : uint32_t {
                Release = 0,
                Acquire = 1,
                ReportOnly = 2,
                Trap = 3,
            };

            enum class Release : uint32_t {
                AfterAllPrecedingReads = 0,
                AfterAllPrecedingWrites = 1,
            };

            enum class Acquire : uint32_t {
                BeforeAnyFollowingWrites = 0,
                BeforeAnyFollowingReads = 1,
            };

            enum class Location : uint32_t {
                None = 0,
                VertexFetch = 1,
                VertexShader = 2,
                VPC = 4,
                StreamingOutput = 5,
                GeometryShader = 6,
                ZCull = 7,
                TessellationInit = 8,
                TessellationShader = 9,
                PixelShader = 10,
                DepthTest = 12,
                All = 15,
            };

            enum class Comparison : uint32_t {
                NotEqual = 0,
                GreaterOrEqual = 1,
            };

            enum class Report : uint32_t {
                Payload = 0, // "None" in docs, but confirmed via hardware to return the payload
                VerticesGenerated = 1,
                ZPassPixelCount = 2,
                PrimitivesGenerated = 3,
                AlphaBetaClocks = 4,
                VertexShaderInvocations = 5,
                StreamingPrimitivesNeededMinusSucceeded = 6,
                GeometryShaderInvocations = 7,
                GeometryShaderPrimitivesGenerated = 9,
                ZCullStats0 = 10,
                StreamingPrimitivesSucceeded = 11,
                ZCullStats1 = 12,
                StreamingPrimitivesNeeded = 13,
                ZCullStats2 = 14,
                ClipperInvocations = 15,
                ZCullStats3 = 16,
                ClipperPrimitivesGenerated = 17,
                VtgPrimitivesOut = 18,
                PixelShaderInvocations = 19,
                ZPassPixelCount64 = 21,
                IEEECleanColorTarget = 24,
                IEEECleanZetaTarget = 25,
                StreamingByteCount = 26,
                TessellationInitInvocations = 27,
                BoundingRectangle = 28,
                TessellationShaderInvocations = 29,
                TotalStreamingPrimitivesNeededMinusSucceeded = 30,
                TessellationShaderPrimitivesGenerated = 31,
            };

            uint32_t address_high;
            uint32_t address_low;
            uint32_t payload;
            union {
                uint32_t raw;
                BitField<0, 2, Operation> operation;
                BitField<4, 1, Release> release;
                BitField<8, 1, Acquire> acquire;
                BitField<12, 4, Location> location;
                BitField<16, 1, Comparison> comparison;
                BitField<20, 1, uint32_t> awaken_enable;
                BitField<23, 5, Report> report;
                BitField<28, 1, uint32_t> short_query;
                BitField<5, 3, uint32_t> sub_report;
                BitField<21, 1, uint32_t> dword_number;
                BitField<2, 1, uint32_t> disable_flush;
                BitField<3, 1, uint32_t> reduction_enable;
                BitField<9, 3, ReductionOp> reduction_op;
                BitField<17, 2, uint32_t> format_signed;
            } query;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        struct VertexStream {
            union {
                BitField<0, 12, uint32_t> stride;
                BitField<12, 1, uint32_t> enable;
            };
            uint32_t address_high;
            uint32_t address_low;
            uint32_t frequency;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }

            bool IsEnabled() const {
                return enable != 0 && Address() != 0;
            }
        };
        static_assert(sizeof(VertexStream) == 0x10);

        struct VertexStreamLimit {
            uint32_t address_high;
            uint32_t address_low;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };
        static_assert(sizeof(VertexStreamLimit) == 0x8);

        enum class ShaderType : uint32_t {
            VertexA = 0,
            VertexB = 1,
            TessellationInit = 2,
            Tessellation = 3,
            Geometry = 4,
            Pixel = 5,
        };

        struct Pipeline {
            union {
                BitField<0, 1, uint32_t> enable;
                BitField<4, 4, ShaderType> program;
            };
            uint32_t offset;
            uint32_t reservedA;
            uint32_t register_count;
            uint32_t binding_group;
            std::array<uint32_t, 4> reserved;
            INSERT_PADDING_BYTES_NOINIT(0x1C);

            /// Switch 2 programs are placed anywhere, not at an offset in the program region
            GPUVAddr NativeAddress() const {
                return (GPUVAddr{reserved[0] & 0xFF} << 32) | reserved[1];
            }
        };
        static_assert(sizeof(Pipeline) == 0x40);

        bool IsShaderConfigEnabled(std::size_t index) const {
            // The VertexB is always enabled.
            if (index == static_cast<std::size_t>(ShaderType::VertexB)) {
                return true;
            }
            return pipelines[index].enable != 0;
        }

        bool IsShaderConfigEnabled(ShaderType type) const {
            return IsShaderConfigEnabled(static_cast<std::size_t>(type));
        }

        // Switch 2 task and mesh pipelines: SET_MESH_CONTROL, SET_MESH_SHADER_A and _B and
        // SET_MESH_INIT_SHADER. While mesh control is on, the vertex slot holds the task program
        // (or the mesh program when there is no task), the tessellation slot the mesh program and
        // the geometry slot a pass-through header naming the per-primitive outputs.
        static constexpr std::size_t MeshControl = 0x114c / 4;
        static constexpr std::size_t MeshShaderA = 0x1150 / 4;
        static constexpr std::size_t MeshShaderB = 0x1154 / 4;
        static constexpr std::size_t MeshInitShader = 0x1158 / 4;

        bool IsMeshEnabled() const {
            return (reg_array[MeshControl] & 1) != 0;
        }

        /// Bytes in a vertex stream from its start address. The Ampere class sets them with
        /// 40-bit counts, Maxwell with the address of the stream's last byte.
        uint64_t VertexStreamSize(std::size_t index, bool is_ampere) const;

        struct ConstantBuffer {
            uint32_t size;
            uint32_t address_high;
            uint32_t address_low;
            uint32_t offset;
            std::array<uint32_t, NumCBData> buffer;

            GPUVAddr Address() const {
                return (GPUVAddr{address_high} << 32) | GPUVAddr{address_low};
            }
        };

        struct BindGroup {
            std::array<uint32_t, 4> reserved;
            union {
                uint32_t raw_config;
                BitField<0, 1, uint32_t> valid;
                BitField<4, 5, uint32_t> shader_slot;
            };
            INSERT_PADDING_BYTES_NOINIT(0xC);
        };
        static_assert(sizeof(BindGroup) == 0x20);

        struct StreamOutLayout {
            union {
                BitField<0, 8, uint32_t> attribute0;
                BitField<8, 8, uint32_t> attribute1;
                BitField<16, 8, uint32_t> attribute2;
                BitField<24, 8, uint32_t> attribute3;
            };
        };

        struct ShaderPerformance {
            struct ControlA {
                union {
                    BitField<0, 2, uint32_t> event0;
                    BitField<2, 3, uint32_t> bit0;
                    BitField<5, 2, uint32_t> event1;
                    BitField<7, 3, uint32_t> bit1;
                    BitField<10, 2, uint32_t> event2;
                    BitField<12, 3, uint32_t> bit2;
                    BitField<15, 2, uint32_t> event3;
                    BitField<17, 3, uint32_t> bit3;
                    BitField<20, 2, uint32_t> event4;
                    BitField<22, 3, uint32_t> bit4;
                    BitField<25, 2, uint32_t> event5;
                    BitField<27, 3, uint32_t> bit5;
                    BitField<30, 2, uint32_t> spare;
                };
            };

            struct ControlB {
                union {
                    BitField<0, 1, uint32_t> edge;
                    BitField<1, 2, uint32_t> mode;
                    BitField<3, 1, uint32_t> windowed;
                    BitField<4, 16, uint32_t> func;
                };
            };

            std::array<uint32_t, 8> values_upper;
            std::array<uint32_t, 8> values;
            std::array<uint32_t, 8> events;
            std::array<ControlA, 8> control_a;
            std::array<ControlB, 8> control_b;
            uint32_t trap_control_mask;
            uint32_t start_shader_mask;
            uint32_t stop_shader_mask;
        };

        // clang-format off
        union {
            struct {
                ID object_id;                                                          ///< 0x0000
                INSERT_PADDING_BYTES_NOINIT(0xFC);
                uint32_t nop;                                                               ///< 0x0100
                Notify notify;                                                         ///< 0x0104
                uint32_t wait_for_idle;                                                     ///< 0x0110
                LoadMME load_mme;                                                      ///< 0x0114
                ShadowRamControl shadow_ram_control;                                   ///< 0x0124
                PeerSemaphore peer;                                                    ///< 0x0128
                GlobalRender global_render;                                            ///< 0x0130
                uint32_t go_idle;                                                           ///< 0x013C
                uint32_t trigger;                                                           ///< 0x0140
                uint32_t trigger_wfi;                                                       ///< 0x0144
                INSERT_PADDING_BYTES_NOINIT(0x8);
                uint32_t instrumentation_method_header;                                     ///< 0x0150
                uint32_t instrumentation_method_data;                                       ///< 0x0154
                INSERT_PADDING_BYTES_NOINIT(0x28);
                Upload::Registers upload;                                              ///< 0x0180
                LaunchDMA launch_dma;                                                  ///< 0x01B0
                uint32_t inline_data;                                                       ///< 0x01B4
                INSERT_PADDING_BYTES_NOINIT(0x24);
                I2M i2m;                                                               ///< 0x01DC
                uint32_t run_ds_now;                                                        ///< 0x0200
                OpportunisticEarlyZ opportunistic_early_z;                             ///< 0x0204
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t aliased_line_width_enabled;                                        ///< 0x020C
                uint32_t mandated_early_z;                                                  ///< 0x0210
                GeometryShaderDmFifo gs_dm_fifo;                                       ///< 0x0214
                L2CacheControl l2_cache_control;                                       ///< 0x0218
                InvalidateShaderCache invalidate_shader_cache;                         ///< 0x021C
                INSERT_PADDING_BYTES_NOINIT(0xA8);
                SyncInfo sync_info;                                                    ///< 0x02C8
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t prim_circular_buffer_throttle;                                     ///< 0x02D0
                uint32_t flush_invalidate_rop_mini_cache;                                   ///< 0x02D4
                SurfaceClipBlockId surface_clip_block_id;                              ///< 0x02D8
                uint32_t alpha_circular_buffer_size;                                        ///< 0x02DC
                DecompressSurface decompress_surface;                                  ///< 0x02E0
                ZCullRopBypass zcull_rop_bypass;                                       ///< 0x02E4
                ZCullSubregion zcull_subregion;                                        ///< 0x02E8
                RasterBoundingBox raster_bounding_box;                                 ///< 0x02EC
                uint32_t peer_semaphore_release;                                            ///< 0x02F0
                uint32_t iterated_blend_optimization;                                       ///< 0x02F4
                ZCullSubregionAllocation zcull_subregion_allocation;                   ///< 0x02F8
                ZCullSubregionAlgorithm zcull_subregion_algorithm;                     ///< 0x02FC
                PixelShaderOutputSampleMaskUsage ps_output_sample_mask_usage;          ///< 0x0300
                uint32_t draw_zero_index;                                                   ///< 0x0304
                L1Configuration l1_configuration;                                      ///< 0x0308
                uint32_t render_enable_control_load_const_buffer;                           ///< 0x030C
                SPAVersion spa_version;                                                ///< 0x0310
                uint32_t ieee_clean_update;                                                 ///< 0x0314
                SnapGrid snap_grid;                                                    ///< 0x0318
                Tessellation tessellation;                                             ///< 0x0320
                SubTilingPerf sub_tiling_perf;                                         ///< 0x0360
                ZCullSubregionReport zcull_subregion_report;                           ///< 0x036C
                BalancedPrimitiveWorkload balanced_primitive_workload;                 ///< 0x0374
                uint32_t max_patches_per_batch;                                             ///< 0x0378
                uint32_t rasterize_enable;                                                  ///< 0x037C
                TransformFeedback transform_feedback;                                  ///< 0x0380
                uint32_t raster_input;                                                      ///< 0x0740
                uint32_t transform_feedback_enabled;                                        ///< 0x0744
                uint32_t primitive_restart_topology_change_enable;                          ///< 0x0748
                uint32_t alpha_fraction;                                                    ///< 0x074C
                INSERT_PADDING_BYTES_NOINIT(0x4);
                HybridAntiAliasControl hybrid_aa_control;                              ///< 0x0754
                INSERT_PADDING_BYTES_NOINIT(0x24);
                ShaderLocalMemory shader_local_memory;                                 ///< 0x077C
                uint32_t color_zero_bandwidth_clear;                                        ///< 0x07A4
                uint32_t z_zero_bandwidth_clear;                                            ///< 0x07A8
                uint32_t isbe_save_restore_program_offset;                                  ///< 0x07AC
                INSERT_PADDING_BYTES_NOINIT(0x10);
                ZCullRegion zcull_region;                                              ///< 0x07C0
                ZetaReadOnly zeta_read_only;                                           ///< 0x07F8
                INSERT_PADDING_BYTES_NOINIT(0x4);
                std::array<RenderTargetConfig, NumRenderTargets> rt;                   ///< 0x0800
                std::array<ViewportTransform, NumViewports> viewport_transform;        ///< 0x0A00
                std::array<Viewport, NumViewports> viewports;                          ///< 0x0C00
                std::array<Window, 8> windows;                                         ///< 0x0D00
                std::array<ClipIdExtent, 4> clip_id_extent;                            ///< 0x0D40
                uint32_t max_geometry_instances_per_task;                                   ///< 0x0D60
                VisibleCallLimit visible_call_limit;                                   ///< 0x0D64
                StatisticsCounter statistics_count;                                    ///< 0x0D68
                ClearRect clear_rect;                                                  ///< 0x0D6C
                VertexBuffer vertex_buffer;                                            ///< 0x0D74
                DepthMode depth_mode;                                                  ///< 0x0D7C
                std::array<float, 4> clear_color;                                        ///< 0x0D80
                float clear_depth;                                                       ///< 0x0D90
                uint32_t shader_cache_icache_prefetch;                                      ///< 0x0D94
                uint32_t force_transition_to_beta;                                          ///< 0x0D98
                uint32_t reduce_colour_thresholds;                                          ///< 0x0D9C
                int32_t clear_stencil;                                                     ///< 0x0DA0
                InvalidateShaderCacheNoWFI invalidate_shader_cache_no_wfi;             ///< 0x0DA4
                ZCullSerialization zcull_serialization;                                ///< 0x0DA8
                PolygonMode polygon_mode_front;                                        ///< 0x0DAC
                PolygonMode polygon_mode_back;                                         ///< 0x0DB0
                uint32_t polygon_smooth;                                                    ///< 0x0DB4
                uint32_t zeta_mark_clean_ieee;                                              ///< 0x0DB8
                ZCullDirFormat zcull_dir_format;                                       ///< 0x0DBC
                uint32_t polygon_offset_point_enable;                                       ///< 0x0DC0
                uint32_t polygon_offset_line_enable;                                        ///< 0x0DC4
                uint32_t polygon_offset_fill_enable;                                        ///< 0x0DC8
                uint32_t patch_vertices;                                                    ///< 0x0DCC
                IteratedBlend iterated_blend;                                          ///< 0x0DD0
                ZCullCriterion zcull_criteria;                                         ///< 0x0DD8
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t fragment_barrier;                                                  ///< 0x0DE0
                uint32_t sm_timeout;                                                        ///< 0x0DE4
                uint32_t primitive_restart_array;                                           ///< 0x0DE8
                INSERT_PADDING_BYTES_NOINIT(0x4);
                LoadIteratedBlend load_iterated_blend;                                 ///< 0x0DF0
                uint32_t window_offset_x;                                                   ///< 0x0DF8
                uint32_t window_offset_y;                                                   ///< 0x0DFC
                std::array<ScissorTest, NumViewports> scissor_test;                    ///< 0x0E00
                INSERT_PADDING_BYTES_NOINIT(0x10);
                uint32_t select_texture_headers;                                            ///< 0x0F10
                VPCPerf vpc_perf;                                                      ///< 0x0F14
                uint32_t pm_local_trigger;                                                  ///< 0x0F18
                uint32_t post_z_pixel_imask;                                                ///< 0x0F1C
                INSERT_PADDING_BYTES_NOINIT(0x20);
                ConstantColorRendering const_color_rendering;                          ///< 0x0F40
                uint32_t stencil_back_ref;                                                  ///< 0x0F54
                uint32_t stencil_back_mask;                                                 ///< 0x0F58
                uint32_t stencil_back_func_mask;                                            ///< 0x0F5C
                INSERT_PADDING_BYTES_NOINIT(0x14);
                uint32_t invalidate_texture_data_cache;                                     ///< 0x0F74 Assumed - Not in official docs.
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t tiled_cache_barrier;                                               ///< 0x0F7C Assumed - Not in official docs.
                INSERT_PADDING_BYTES_NOINIT(0x4);
                VertexStreamSubstitute vertex_stream_substitute;                       ///< 0x0F84
                uint32_t line_mode_clip_generated_edge_do_not_draw;                         ///< 0x0F8C
                uint32_t color_mask_common;                                                 ///< 0x0F90
                INSERT_PADDING_BYTES_NOINIT(0x4);
                VTGWarpWatermarks vtg_warp_watermarks;                                 ///< 0x0F98
                float depth_bounds[2];                                                   ///< 0x0F9C
                SampleMask::Target sample_mask_target;                                 ///< 0x0FA4
                uint32_t color_target_mrt_enable;                                           ///< 0x0FAC
                NonMultisampledZ non_multisampled_z;                                   ///< 0x0FB0
                TIRMode tir_mode;                                                      ///< 0x0FB4
                AntiAliasRaster anti_alias_raster;                                     ///< 0x0FB8
                SampleMask::Pos sample_mask_pos;                                       ///< 0x0FBC
                SurfaceClipIDMemory surface_clip_id_memory;                            ///< 0x0FCC
                TIRModulation tir_modulation;                                          ///< 0x0FD4
                uint32_t blend_control_allow_float_pixel_kills;                             ///< 0x0FDC
                Zeta zeta;                                                             ///< 0x0FE0
                SurfaceClip surface_clip;                                              ///< 0x0FF4
                uint32_t tiled_cache_treat_heavy_as_light;                                  ///< 0x0FFC
                L2CacheVAFRequests l2_cache_vaf;                                       ///< 0x1000
                ViewportMulticast viewport_multicast;                                  ///< 0x1004
                uint32_t tessellation_cut_height;                                           ///< 0x1008
                uint32_t max_gs_instances_per_task;                                         ///< 0x100C
                uint32_t max_gs_output_vertices_per_task;                                   ///< 0x1010
                uint32_t reserved_sw_method0;                                               ///< 0x1014
                uint32_t gs_output_cb_storage_multiplier;                                   ///< 0x1018
                uint32_t beta_cb_storage_constant;                                          ///< 0x101C
                uint32_t ti_output_cb_storage_multiplier;                                   ///< 0x1020
                uint32_t alpha_cb_storage_constraint;                                       ///< 0x1024
                uint32_t reserved_sw_method1;                                               ///< 0x1028
                uint32_t reserved_sw_method2;                                               ///< 0x102C
                std::array<TIRModulationCoeff, 5> tir_modulation_coeff;                ///< 0x1030
                std::array<uint32_t, 15> spare_nop;                                         ///< 0x1044
                DrawTexture draw_texture;                                              ///< 0x1080
                std::array<uint32_t, 7> reserved_sw_method3_to_7;                           ///< 0x10B0
                ReduceColorThreshold reduce_color_thresholds_unorm8;                   ///< 0x10CC
                std::array<uint32_t, 4> reserved_sw_method10_to_13;                         ///< 0x10D0
                ReduceColorThreshold reduce_color_thresholds_unorm10;                  ///< 0x10E0
                ReduceColorThreshold reduce_color_thresholds_unorm16;                  ///< 0x10E4
                ReduceColorThreshold reduce_color_thresholds_fp11;                     ///< 0x10E8
                ReduceColorThreshold reduce_color_thresholds_fp16;                     ///< 0x10EC
                ReduceColorThreshold reduce_color_thresholds_srgb8;                    ///< 0x10F0
                uint32_t unbind_all_constant_buffers;                                       ///< 0x10F4
                ClearControl clear_control;                                            ///< 0x10F8
                L2CacheRopNonInterlockedReads l2_cache_rop_non_interlocked_reads;      ///< 0x10FC
                uint32_t reserved_sw_method14;                                              ///< 0x1100
                uint32_t reserved_sw_method15;                                              ///< 0x1104
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t no_operation_data_high;                                            ///< 0x110C
                uint32_t depth_bias_control;                                                ///< 0x1110
                uint32_t pm_trigger_end;                                                    ///< 0x1114
                uint32_t vertex_id_base;                                                    ///< 0x1118
                uint32_t stencil_compression_enabled;                                       ///< 0x111C
                VertexOutputAttributeSkipMasks vertex_output_attribute_skip_masks;     ///< 0x1120
                TIRControl tir_control;                                                ///< 0x1130
                uint32_t mutable_method_treat_mutable_as_heavy;                             ///< 0x1134
                uint32_t post_ps_use_pre_ps_coverage;                                       ///< 0x1138
                FillViaTriangleMode fill_via_triangle_mode;                            ///< 0x113C
                uint32_t blend_per_format_snorm8_unorm16_snorm16_enabled;                   ///< 0x1140
                uint32_t flush_pending_writes_sm_gloal_store;                               ///< 0x1144
                uint32_t conservative_raster_enable;                                        ///< 0x1148 Assumed - Not in official docs.
                INSERT_PADDING_BYTES_NOINIT(0x14);
                std::array<VertexAttribute, NumVertexAttributes> vertex_attrib_format; ///< 0x1160
                std::array<MsaaSampleLocation, 4> multisample_sample_locations;        ///< 0x11E0
                uint32_t offset_render_target_index_by_viewport_index;                      ///< 0x11F0
                uint32_t force_heavy_method_sync;                                           ///< 0x11F4
                MultisampleCoverageToColor multisample_coverage_to_color;              ///< 0x11F8
                DecompressZetaSurface decompress_zeta_surface;                         ///< 0x11FC
                INSERT_PADDING_BYTES_NOINIT(0x8);
                ZetaSparse zeta_sparse;                                                ///< 0x1208
                uint32_t invalidate_sampler_cache;                                          ///< 0x120C
                uint32_t invalidate_texture_header_cache;                                   ///< 0x1210
                VertexArray vertex_array_instance_first;                               ///< 0x1214
                VertexArray vertex_array_instance_subsequent;                          ///< 0x1218
                RtControl rt_control;                                                  ///< 0x121C
                CompressionThresholdSamples compression_threshold_samples;             ///< 0x1220
                PixelShaderInterlockControl ps_interlock_control;                      ///< 0x1224
                ZetaSize zeta_size;                                                    ///< 0x1228
                SamplerBinding sampler_binding;                                        ///< 0x1234
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t draw_auto_byte_count;                                              ///< 0x123C
                std::array<uint32_t, 8> post_vtg_shader_attrib_skip_mask;                   ///< 0x1240
                PsTicketDispenserValue ps_ticket_dispenser_value;                      ///< 0x1260
                INSERT_PADDING_BYTES_NOINIT(0x1C);
                uint32_t circular_buffer_size;                                              ///< 0x1280
                RegisterWatermarks vtg_register_watermarks;                            ///< 0x1284
                InvalidateTextureDataCacheNoWfi invalidate_texture_cache_no_wfi;       ///< 0x1288
                INSERT_PADDING_BYTES_NOINIT(0x4);
                L2CacheRopNonInterlockedReads l2_cache_rop_interlocked_reads;          ///< 0x1290
                INSERT_PADDING_BYTES_NOINIT(0x10);
                uint32_t primitive_restart_topology_change_index;                           ///< 0x12A4
                INSERT_PADDING_BYTES_NOINIT(0x20);
                ZCullRegionEnable zcull_region_enable;                                 ///< 0x12C8
                uint32_t depth_test_enable;                                                 ///< 0x12CC
                FillMode fill_mode;                                                    ///< 0x12D0
                ShadeMode shade_mode;                                                  ///< 0x12D4
                L2CacheRopNonInterlockedReads l2_cache_rop_non_interlocked_writes;     ///< 0x12D8
                L2CacheRopNonInterlockedReads l2_cache_rop_interlocked_writes;         ///< 0x12DC
                AlphaToCoverageDither alpha_to_coverage_dither;                        ///< 0x12E0
                uint32_t blend_per_target_enabled;                                          ///< 0x12E4
                uint32_t depth_write_enabled;                                               ///< 0x12E8
                uint32_t alpha_test_enabled;                                                ///< 0x12EC
                INSERT_PADDING_BYTES_NOINIT(0x10);
                InlineIndex4x8 inline_index_4x8;                                       ///< 0x1300
                D3DCullMode d3d_cull_mode;                                             ///< 0x1308
                ComparisonOp depth_test_func;                                          ///< 0x130C
                float alpha_test_ref;                                                    ///< 0x1310
                ComparisonOp alpha_test_func;                                          ///< 0x1314
                uint32_t draw_auto_stride;                                                  ///< 0x1318
                BlendColor blend_color;                                                ///< 0x131C
                INSERT_PADDING_BYTES_NOINIT(0x4);
                InvalidateCacheLines invalidate_sampler_cache_lines;                   ///< 0x1330
                InvalidateCacheLines invalidate_texture_header_cache_lines;            ///< 0x1334
                InvalidateCacheLines invalidate_texture_data_cache_lines;              ///< 0x1338
                Blend blend;                                                           ///< 0x133C
                uint32_t stencil_enable;                                                    ///< 0x1380
                StencilOp stencil_front_op;                                            ///< 0x1384
                uint32_t stencil_front_ref;                                                 ///< 0x1394
                uint32_t stencil_front_func_mask;                                           ///< 0x1398
                uint32_t stencil_front_mask;                                                ///< 0x139C
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t draw_auto_start_byte_count;                                        ///< 0x13A4
                PsSaturate frag_color_clamp;                                           ///< 0x13A8
                WindowOrigin window_origin;                                            ///< 0x13AC
                float line_width_smooth;                                                 ///< 0x13B0
                float line_width_aliased;                                                ///< 0x13B4
                INSERT_PADDING_BYTES_NOINIT(0x60);
                uint32_t line_override_multisample;                                         ///< 0x1418
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t alpha_hysteresis_rounds;                                           ///< 0x1420
                InvalidateCacheLines invalidate_sampler_cache_no_wfi;                  ///< 0x1424
                InvalidateCacheLines invalidate_texture_header_cache_no_wfi;           ///< 0x1428
                INSERT_PADDING_BYTES_NOINIT(0x8);
                uint32_t global_base_vertex_index;                                          ///< 0x1434
                uint32_t global_base_instance_index;                                        ///< 0x1438
                INSERT_PADDING_BYTES_NOINIT(0x14);
                RegisterWatermarks ps_warp_watermarks;                                 ///< 0x1450
                RegisterWatermarks ps_register_watermarks;                              ///< 0x1454
                INSERT_PADDING_BYTES_NOINIT(0xC);
                uint32_t store_zcull;                                                       ///< 0x1464
                INSERT_PADDING_BYTES_NOINIT(0x18);
                std::array<IteratedBlendConstants, NumRenderTargets>
                    iterated_blend_constants;                                          ///< 0x1480
                uint32_t load_zcull;                                                        ///< 0x1500
                uint32_t surface_clip_id_height;                                            ///< 0x1504
                Window surface_clip_id_clear_rect;                                     ///< 0x1508
                UserClip::Enable user_clip_enable;                                     ///< 0x1510
                uint32_t zpass_pixel_count_enable;                                          ///< 0x1514
                float point_size;                                                        ///< 0x1518
                uint32_t zcull_stats_enable;                                                ///< 0x151C
                uint32_t point_sprite_enable;                                               ///< 0x1520
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t shader_exceptions_enable;                                          ///< 0x1528
                INSERT_PADDING_BYTES_NOINIT(0x4);
                ClearReport clear_report_value;                                        ///< 0x1530
                uint32_t anti_alias_enable;                                                 ///< 0x1534
                uint32_t zeta_enable;                                                       ///< 0x1538
                AntiAliasAlphaControl anti_alias_alpha_control;                        ///< 0x153C
                INSERT_PADDING_BYTES_NOINIT(0x10);
                RenderEnable render_enable;                                            ///< 0x1550
                TexSampler tex_sampler;                                                ///< 0x155C
                INSERT_PADDING_BYTES_NOINIT(0x4);
                float slope_scale_depth_bias;                                            ///< 0x156C
                uint32_t line_anti_alias_enable;                                            ///< 0x1570
                TexHeader tex_header;                                                  ///< 0x1574
                INSERT_PADDING_BYTES_NOINIT(0x10);
                uint32_t active_zcull_region_id;                                            ///< 0x1590
                uint32_t stencil_two_side_enable;                                           ///< 0x1594
                StencilOp stencil_back_op;                                             ///< 0x1598
                INSERT_PADDING_BYTES_NOINIT(0x10);
                uint32_t framebuffer_srgb;                                                  ///< 0x15B8
                float depth_bias;                                                        ///< 0x15BC
                INSERT_PADDING_BYTES_NOINIT(0x8);
                ZCullRegionFormat zcull_region_format;                                 ///< 0x15C8
                RtLayer rt_layer;                                                      ///< 0x15CC
                Tegra::Texture::MsaaMode anti_alias_samples_mode;                      ///< 0x15D0
                INSERT_PADDING_BYTES_NOINIT(0x10);
                uint32_t edge_flag;                                                         ///< 0x15E4
                uint32_t draw_inline_index;                                                 ///< 0x15E8
                InlineIndex2x16 inline_index_2x16;                                     ///< 0x15EC
                VertexGlobalBaseOffset vertex_global_base_offset;                      ///< 0x15F4
                ZCullRegionPixelOffset zcull_region_pixel_offset;                      ///< 0x15FC
                PointSprite point_sprite;                                              ///< 0x1604
                ProgramRegion program_region;                                          ///< 0x1608
                DefaultAttributes default_attributes;                                  ///< 0x1610
                Draw draw;                                                             ///< 0x1614
                VertexIdCopy vertex_id_copy;                                           ///< 0x161C
                uint32_t add_to_primitive_id;                                               ///< 0x1620
                uint32_t load_to_primitive_id;                                              ///< 0x1624
                INSERT_PADDING_BYTES_NOINIT(0x4);
                ShaderBasedCull shader_based_cull;                                     ///< 0x162C
                INSERT_PADDING_BYTES_NOINIT(0x8);
                ClassVersion class_version;                                            ///< 0x1638
                INSERT_PADDING_BYTES_NOINIT(0x8);
                PrimitiveRestart primitive_restart;                                    ///< 0x1644
                OutputVertexId output_vertex_id;                                       ///< 0x164C
                INSERT_PADDING_BYTES_NOINIT(0x8);
                uint32_t anti_alias_point_enable;                                           ///< 0x1658
                PointCenterMode point_center_mode;                                     ///< 0x165C
                INSERT_PADDING_BYTES_NOINIT(0x8);
                LineSmoothParams line_smooth_params;                                   ///< 0x1668
                uint32_t line_stipple_enable;                                               ///< 0x166C
                std::array<LineSmoothEdgeTable, 4> line_smooth_edge_table;             ///< 0x1670
                LineStippleParams line_stipple_params;                                 ///< 0x1680
                ProvokingVertex provoking_vertex;                                      ///< 0x1684
                uint32_t two_sided_light_enabled;                                           ///< 0x1688
                uint32_t polygon_stipple_enabled;                                           ///< 0x168C
                ShaderControl shader_control;                                          ///< 0x1690
                INSERT_PADDING_BYTES_NOINIT(0xC);
                ClassVersion class_version_check;                                      ///< 0x16A0
                SphVersion sph_version;                                                ///< 0x16A4
                SphVersion sph_version_check;                                          ///< 0x16A8
                INSERT_PADDING_BYTES_NOINIT(0x8);
                AlphaToCoverageOverride alpha_to_coverage_override;                    ///< 0x16B4
                INSERT_PADDING_BYTES_NOINIT(0x48);
                std::array<uint32_t, 32> polygon_stipple_pattern;                           ///< 0x1700
                INSERT_PADDING_BYTES_NOINIT(0x10);
                AamVersion aam_version;                                                ///< 0x1790
                AamVersion aam_version_check;                                          ///< 0x1794
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t zeta_layer_offset;                                                 ///< 0x179C
                INSERT_PADDING_BYTES_NOINIT(0x28);
                IndexBuffer index_buffer;                                              ///< 0x17C8
                IndexBufferSmall index_buffer32_first;                                 ///< 0x17E4
                IndexBufferSmall index_buffer16_first;                                 ///< 0x17E8
                IndexBufferSmall index_buffer8_first;                                  ///< 0x17EC
                IndexBufferSmall index_buffer32_subsequent;                            ///< 0x17F0
                IndexBufferSmall index_buffer16_subsequent;                            ///< 0x17F4
                IndexBufferSmall index_buffer8_subsequent;                             ///< 0x17F8
                INSERT_PADDING_BYTES_NOINIT(0x80);
                float depth_bias_clamp;                                                  ///< 0x187C
                VertexStreamInstances vertex_stream_instances;                         ///< 0x1880
                INSERT_PADDING_BYTES_NOINIT(0x10);
                AttributePointSize point_size_attribute;                               ///< 0x1910
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t gl_cull_test_enabled;                                              ///< 0x1918
                FrontFace gl_front_face;                                               ///< 0x191C
                CullFace gl_cull_face;                                                 ///< 0x1920
                Viewport::PixelCenter viewport_pixel_center;                           ///< 0x1924
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t viewport_scale_offset_enabled;                                     ///< 0x192C
                INSERT_PADDING_BYTES_NOINIT(0xC);
                ViewportClipControl viewport_clip_control;                             ///< 0x193C
                UserClip::Op user_clip_op;                                             ///< 0x1940
                RenderEnable::Override render_enable_override;                         ///< 0x1944
                PrimitiveTopologyControl primitive_topology_control;                   ///< 0x1948
                WindowClip window_clip_enable;                                         ///< 0x194C
                INSERT_PADDING_BYTES_NOINIT(0x4);
                InvalidateZCull invalidate_zcull;                                      ///< 0x1958
                INSERT_PADDING_BYTES_NOINIT(0xC);
                ZCull zcull;                                                           ///< 0x1968
                PrimitiveTopologyOverride topology_override;                           ///< 0x1970
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t zcull_sync;                                                        ///< 0x1978
                uint32_t clip_id_test_enable;                                               ///< 0x197C
                uint32_t surface_clip_id_width;                                             ///< 0x1980
                uint32_t clip_id;                                                           ///< 0x1984
                INSERT_PADDING_BYTES_NOINIT(0x34);
                uint32_t depth_bounds_enable;                                               ///< 0x19BC
                uint32_t blend_float_zero_times_anything_is_zero;                           ///< 0x19C0
                LogicOp logic_op;                                                      ///< 0x19C4
                uint32_t z_compression_enable;                                              ///< 0x19CC
                ClearSurface clear_surface;                                            ///< 0x19D0
                uint32_t clear_clip_id_surface;                                             ///< 0x19D4
                INSERT_PADDING_BYTES_NOINIT(0x8);
                std::array<uint32_t, NumRenderTargets> color_compression_enable;            ///< 0x19E0
                std::array<ColorMask, NumRenderTargets> color_mask;                    ///< 0x1A00
                INSERT_PADDING_BYTES_NOINIT(0xC);
                uint32_t pipe_nop;                                                          ///< 0x1A2C
                std::array<uint32_t, 4> spare;                                              ///< 0x1A30
                INSERT_PADDING_BYTES_NOINIT(0xC0);
                ReportSemaphore report_semaphore;                                      ///< 0x1B00
                INSERT_PADDING_BYTES_NOINIT(0xF0);
                std::array<VertexStream, NumVertexArrays> vertex_streams;              ///< 0x1C00
                BlendPerTarget blend_per_target[NumRenderTargets];                     ///< 0x1E00
                std::array<VertexStreamLimit, NumVertexArrays> vertex_stream_limits;   ///< 0x1F00
                std::array<Pipeline, MaxShaderProgram> pipelines;                      ///< 0x2000
                INSERT_PADDING_BYTES_NOINIT(0x180);
                uint32_t falcon[32];                                                        ///< 0x2300
                ConstantBuffer const_buffer;                                           ///< 0x2380
                INSERT_PADDING_BYTES_NOINIT(0x30);
                BindGroup bind_groups[MaxShaderStage];                                 ///< 0x2400
                INSERT_PADDING_BYTES_NOINIT(0x160);
                uint32_t color_clamp_enable;                                                ///< 0x2600
                INSERT_PADDING_BYTES_NOINIT(0x4);
                uint32_t bindless_texture_const_buffer_slot;                                ///< 0x2608
                uint32_t trap_handler;                                                      ///< 0x260C
                INSERT_PADDING_BYTES_NOINIT(0x1F0);
                std::array<std::array<StreamOutLayout, 32>, NumTransformFeedbackBuffers>
                    stream_out_layout;                                                 ///< 0x2800
                INSERT_PADDING_BYTES_NOINIT(0x93C);
                ShaderPerformance shader_performance;                                  ///< 0x333C
                INSERT_PADDING_BYTES_NOINIT(0x18);
                std::array<uint32_t, 0x100> shadow_scratch;                                 ///< 0x3400
            };
            std::array<uint32_t, NUM_REGS> reg_array;
        };
    };
    // clang-format on

    /// Registers of the execute side. The rasterizer, the draw manager and the HLE macros read
    /// these.
    Regs regs{};

    /// Raised by the engine methods whose effects on memory and bindings this frontend does not
    /// declare yet: published bindings are resolved again after one
    [[nodiscard]] uint64_t UndeclaredEffects() const noexcept {
        return undeclared_effects.Value();
    }

    /// Binding and content versions of the uniform buffer slots of this channel
    [[nodiscard]] const VideoCommon::Bindings::UniformSignals& UniformSignals() const noexcept {
        return uniform_signals;
    }

    /// After the state was replaced as a whole (a restored capture): nothing published before
    /// stays valid
    void InvalidateBindingSignals();

    /// Registers of the decode side. Shadow RAM and the macro engine read these. Method calls
    /// write them at once, and write `regs` later when the method stream is drained.
    Regs front_regs{};

    /// Store temporary hw register values, used by some calls to restore state after a operation
    Regs shadow_state;

    // None Engine
    enum class EngineHint : uint32_t {
        None = 0x0,
        OnHLEMacro = 0x1,
    };

    EngineHint engine_state{EngineHint::None};

    enum class HLEReplacementAttributeType : uint32_t {
        BaseVertex = 0x0,
        BaseInstance = 0x1,
        DrawID = 0x2,
    };

    void SetHLEReplacementAttributeType(uint32_t bank, uint32_t offset, HLEReplacementAttributeType name);

    /// Small map of the constant buffer words that HLE macros replace. It holds at most a few
    /// entries and is set and cleared on every HLE draw, so a hash map costs too much.
    class ReplaceTable {
    public:
        using value_type = std::pair<uint64_t, HLEReplacementAttributeType>;

        void emplace(uint64_t key, HLEReplacementAttributeType value) {
            if (find(key) != end()) {
                return;
            }
            // With debug asserts off, a full table drops the entry rather than writing past it.
            ASSERT_OR_EXECUTE(count < entries.size(), { return; });
            entries[count++] = value_type{key, value};
        }
        void clear() noexcept {
            count = 0;
        }
        [[nodiscard]] size_t size() const noexcept {
            return count;
        }
        [[nodiscard]] const value_type* begin() const noexcept {
            return entries.data();
        }
        [[nodiscard]] const value_type* end() const noexcept {
            return entries.data() + count;
        }
        [[nodiscard]] const value_type* find(uint64_t key) const noexcept {
            for (size_t i = 0; i < count; ++i) {
                if (entries[i].first == key) {
                    return &entries[i];
                }
            }
            return end();
        }

    private:
        std::array<value_type, 8> entries{};
        size_t count = 0;
    };

    ReplaceTable replace_table;

    static_assert(sizeof(Regs) == Regs::NUM_REGS * sizeof(uint32_t), "Maxwell3D Regs has wrong size");
    static_assert(std::is_trivially_copyable_v<Regs>, "Maxwell3D Regs must be trivially copyable");

    struct State {
        struct ShaderStageInfo {
            std::array<ConstBufferInfo, Regs::MaxConstBuffers> const_buffers;
        };

        std::array<ShaderStageInfo, Regs::MaxShaderStage> shader_stages;
    };

    State state{};

    /// Reads a register value located at the input method address
    uint32_t GetRegisterValue(uint32_t method) const;

    /// Write the value to the register identified by method.
    void CallMethod(uint32_t method, uint32_t method_argument, bool is_last_call) override;

    /// Switch 2 channels run Turing macros and describe vertex streams by their size.
    void SetAmpereChannel(AmpereChannel* channel);

    /// Bytes in a vertex stream, from its start address
    uint64_t VertexStreamSize(size_t index) const;

    /// Write multiple values to the register identified by method.
    void CallMultiMethod(uint32_t method, const uint32_t* base_start, uint32_t amount,
                         uint32_t methods_pending) override;

    bool ShouldExecute() const {
        return execute_on;
    }

    bool ShouldExecuteClear();
    [[nodiscard]] bool IsTransformFeedbackEnabled() const noexcept {
        return regs.transform_feedback_enabled != 0;
    }
    VideoCommon::IR::FeedbackState CurrentFeedback() const;
    VideoCommon::IR::Predicate CurrentPredicate() const;

    VideoCore::RasterizerInterface& Rasterizer() {
        return *rasterizer;
    }

    const VideoCore::RasterizerInterface& Rasterizer() const {
        return *rasterizer;
    }

    struct DirtyState {
        using Flags = std::bitset<std::numeric_limits<uint8_t>::max()>;
        using Table = std::array<uint8_t, Regs::NUM_REGS>;
        using Tables = std::array<Table, 2>;

        Flags flags;
        Tables tables{};
        // Set once by the portable recipe recorder. Address/data writes do not
        // invalidate a recipe; only changes to its canonical graphics inputs do.
        Table shader_profile_registers{};
        uint64_t shader_profile_changes{};
        // One hash per tracked register group: the XOR of ShaderProfileMix(method, value)
        // over the group's registers, updated on each value change so the recorder can
        // identify a draw's inputs without reading the registers again. Groups marked
        // stale are recomputed from the registers by the recorder.
        static constexpr size_t ShaderProfileGroups = 7;
        std::array<uint64_t, ShaderProfileGroups> shader_profile_hashes{};
        uint64_t shader_profile_stale{0xffU};
        static uint64_t ShaderProfileMix(size_t method, uint32_t value) noexcept {
            // Full avalanche (splitmix64 finalizer), so the XOR of several registers has no
            // structured collisions: two different states only collide by 64-bit chance.
            // A single multiply is not enough: the same value change on two registers
            // could cancel out (vertex attributes 1 and 4, RGBA8 SNORM -> UNORM).
            uint64_t x = static_cast<uint64_t>(value) << 32 | method;
            x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
            x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
            return x ^ (x >> 31);
        }
        // For writers that do not know the previous value: the group is rehashed.
        void MarkShaderProfileRegister(size_t method) noexcept {
            shader_profile_changes |= shader_profile_registers[method];
            shader_profile_stale |= shader_profile_registers[method];
        }
        void MarkShaderProfileRegister(size_t method, uint32_t old_value, uint32_t new_value) noexcept {
            const uint8_t group = shader_profile_registers[method];
            if (group == 0) {
                return;
            }
            shader_profile_changes |= group;
            // A stale group is rehashed from the registers before use.
            if (shader_profile_stale & group) {
                return;
            }
            shader_profile_hashes[std::countr_zero(group)] ^=
                ShaderProfileMix(method, old_value) ^ ShaderProfileMix(method, new_value);
        }
        void InvalidateShaderProfile() noexcept {
            shader_profile_changes |= 0xffU;
            shader_profile_stale |= 0xffU;
        }
        bool pipeline_key_changed{true};
        // GPU IR: state that would change the key of another device, for the recipe recorder
        bool dynamic_state_changed{};
        /// Per-method side-effect flags for ProcessMethodCall:
        ///  - MethodUndeclared: mutates memory/bindings outside declared signals (raises UndeclaredEffects)
        ///  - MethodReleaseLocks: must call rasterizer->ReleaseDrawLocks()
        static constexpr uint8_t MethodUndeclared = 1;
        static constexpr uint8_t MethodReleaseLocks = 2;
        Table undeclared_methods{};

        /// What a new value of each register does, in one lookup: whether it is an undeclared
        /// method, and whether the shader profile or dirty flag tables have the register
        static constexpr uint8_t UndeclaredEffect = 1;
        static constexpr uint8_t InShaderProfile = 4;
        static constexpr uint8_t InDirtyTables = 8;
        Table register_effects{};
        /// Set by Maxwell3D on construction so UpdateRegisterEffects can stay inline/header-only
        const VideoCommon::IR::RegisterUse* ir_uses_table{};
        bool allow_drop_ir_regs{false};
        /// False when no register is in shader_profile_registers or dirty tables: plain
        /// register writes in StreamRegs have no side effect beyond storing the new value
        std::atomic<bool> has_plain_effects{true};
        /// True when any IrOnlyBit register has a side effect in register_effects
        std::atomic<bool> has_ir_only_plain_effects{true};
        /// Set by backends/probes that read Maxwell3D::regs directly on the GPU thread
        std::atomic<bool> keep_gpu_regs{false};
        /// True when decode can omit StreamRegs transport for IrOnlyBit registers
        std::atomic<bool> drop_ir_regs{false};

        void SetKeepGpuRegs(bool keep) noexcept {
            keep_gpu_regs.store(keep, std::memory_order_relaxed);
            RefreshDropIrRegs();
        }

        void RefreshDropIrRegs() noexcept {
            const bool drop = allow_drop_ir_regs &&
                              !has_ir_only_plain_effects.load(std::memory_order_relaxed) &&
                              !keep_gpu_regs.load(std::memory_order_relaxed);
            drop_ir_regs.store(drop, std::memory_order_release);
        }

        /// Rebuilds register_effects after changing undeclared_methods, shader_profile_registers
        /// or tables.
        void UpdateRegisterEffects() noexcept {
            bool plain_effects = false;
            bool ir_only_effects = false;
            for (size_t i = 0; i < register_effects.size(); ++i) {
                const uint8_t profile = shader_profile_registers[i] != 0 ? InShaderProfile : 0;
                const uint8_t tables_bit = (tables[0][i] | tables[1][i]) != 0 ? InDirtyTables : 0;
                const uint8_t plain = static_cast<uint8_t>(profile | tables_bit);
                register_effects[i] =
                    static_cast<uint8_t>(((undeclared_methods[i] & MethodUndeclared) != 0
                                         ? UndeclaredEffect
                                         : 0) |
                                    plain);
                if (plain != 0) {
                    plain_effects = true;
                    if (ir_uses_table == nullptr ||
                        (ir_uses_table[i] & VideoCommon::IR::IrOnlyBit) != 0) {
                        ir_only_effects = true;
                    }
                }
            }
            has_plain_effects.store(plain_effects, std::memory_order_relaxed);
            has_ir_only_plain_effects.store(ir_only_effects, std::memory_order_relaxed);
            RefreshDropIrRegs();
        }
    } dirty;

    std::unique_ptr<DrawManager> draw_manager;
    friend class DrawManager;

    /// Macro parameter state of an HLE macro call. The decode side records it, the execute side
    /// runs the macro with it.
    struct HLECall {
        CachedMacro* program{};
        uint32_t method{};
        std::vector<uint32_t> params;
        std::vector<std::pair<GPUVAddr, size_t>> segments;
        std::vector<GPUVAddr> addresses;
        bool dirty{};
        /// The execute side checks the dirty state again and reads the parameters again,
        /// the decode side fetched them before the queued work ran
        bool recheck{};
    };

    /// Queued methods handed to the GPU thread
    struct StreamBlock {
        WordStream words;
        std::vector<HLECall> hle;
        size_t hle_count{};
        /// Decode side registers at the end of the block, for the verify mode
        std::unique_ptr<Regs> front;
        /// Registers whose decode side value was unknown at the end of the block
        std::array<uint32_t, 8> front_stale{};
        uint32_t front_stale_count{};
    };

    // The three functions below are for HLE macros, they run on the execute side.
    GPUVAddr GetMacroAddress(size_t index) const {
        return back_hle->addresses[index];
    }

    /// Whether count parameters from index on are adjacent words in guest memory, so the GPU can
    /// read them as one indirect argument range
    bool IsMacroRangeContiguous(size_t index, size_t count) const;

    void RefreshParameters() {
        if (!back_hle->dirty) {
            return;
        }
        RefreshParametersImpl(back_hle->segments, back_hle->params);
    }

    bool AnyParametersDirty() const {
        return back_hle->dirty;
    }

    /// Copies front_regs into regs for verified IR-only plain registers while decode is idle.
    void SyncIrOnlyRegs() noexcept;

    /// Decode side: refreshes the parameters of a low level macro before it runs.
    void FrontRefreshParameters();

    void SetBackQueue(VideoCommon::GPUThread::BackQueue* queue) {
        back_queue = queue;
    }

    void SignalFencesAtDecode(Host1x::SyncpointManager& syncpoints) {
        decode_syncpoints = &syncpoints;
    }

    /// Decode side: hands the queued methods to the GPU thread, or runs them at once without
    /// a decode thread.
    void Publish(bool verify = true);

    /// Decode side: register value read by the macro engine.
    uint32_t GetFrontRegisterValue(uint32_t method) {
        if (stale_count != 0) [[unlikely]] {
            FrontReadStale(method);
        }
        return front_regs.reg_array[method];
    }

    /// Decode side: a macro reads this register, copies the stale ones back if it is one.
    void FrontReadStale(uint32_t method);
    /// For the macro JIT: it calls FrontReadStale before a read while this count is not zero.
    static size_t StaleCountOffset();

    /// Decode side: queues a plain register write, for HLE macros lowered to writes.
    void FrontWriteRegister(uint32_t method, uint32_t value) {
        FrontWrite(method, value);
    }

    /// Decode side: queues an executable method of a lowered HLE macro, past the shadow RAM.
    void FrontCallMethod(uint32_t method, uint32_t argument);

    void FrontMemoryWrite(GPUVAddr address, uint64_t size);
    void ConvertWriteRanges();
    void ClearWriteRanges();

    /// Decode side: queues an HLE macro call for the execute side.
    void FrontHLEMacro(CachedMacro* program, const std::vector<uint32_t>& parameters, uint32_t method);

    /// Execute side: method calls made by HLE macros.
    void BackCallMethod(uint32_t method, uint32_t argument, bool is_last_call);
    void BackCallMultiMethod(uint32_t method, const uint32_t* base_start, uint32_t amount);

    /// Runs the queued methods on the execute side. Call it before anything that needs the
    /// execute side to be up to date: other engines, the puller, memory the stream writes.
    void DrainStream(bool verify = true);

    /// True when queued methods may write guest memory once they run.
    bool HasPendingMemoryWrites() const {
        return stream_writes_memory;
    }

    /// Decode side: the methods not handed to the GPU thread yet may write these device ranges
    bool UnpublishedMayWrite(std::span<const std::pair<DAddr, std::size_t>> ranges);

    uint32_t GetMaxCurrentVertices();

    size_t EstimateIndexBufferSize();

    /// Number of indices the memory the index buffer starts in can hold
    size_t IndexBufferLayoutSize();

    /// Handles a write to the CLEAR_BUFFERS register.
    void ProcessClearBuffers(uint32_t layer_count);

    /// Handles a write to the CB_BIND register.
    void ProcessCBBind(size_t stage_index);

    /// Handles a write to the CB_DATA[i] register.
    void ProcessCBData(uint32_t value);
    void ProcessCBMultiData(const uint32_t* start_base, uint32_t amount);

private:
    void InitializeRegisterDefaults();

    void InitializeUndeclaredMethods();

    void ProcessMacro(uint32_t method, const uint32_t* base_start, uint32_t amount, bool is_last_call);

    uint32_t ProcessShadowRam(uint32_t method, uint32_t argument);

    void PushMethod(uint32_t method, uint32_t argument) override;
    void PushMethodRun(uint32_t method, std::span<const CommandHeader> arguments) override;

    void ProcessDirtyRegisters(uint32_t method, uint32_t argument);

    void ConsumeSinkImpl() override;

    void ProcessMethodCall(uint32_t method, uint32_t argument);

    /// Retrieves information about a specific TIC entry from the TIC buffer.
    Texture::TICEntry GetTICEntry(uint32_t tic_index) const;

    /// Retrieves information about a specific TSC entry from the TSC buffer.
    Texture::TSCEntry GetTSCEntry(uint32_t tsc_index) const;

    /**
     * Call a macro on this engine.
     *
     * @param method Method to call
     * @param parameters Arguments to the method call
     */
    void CallMacroMethod(uint32_t method, const std::vector<uint32_t>& parameters);

    /// Handles writes to the macro uploading register.
    void ProcessMacroUpload(uint32_t data);

    /// Handles writes to the macro bind register.
    void ProcessMacroBind(uint32_t data);

    /// Handles firmware blob 4
    void ProcessFirmwareCall4();

    /// Handles a write to the QUERY_GET register.
    void ProcessQueryGet();

    /// Handles conditional rendering.
    void ProcessQueryCondition();

    bool RenderConditionPasses(bool skip_pending);
    std::optional<Regs::ReportSemaphore::Compare> ReadRenderCondition(bool skip_pending, bool compares_current);

    /// Handles counter resets.
    void ProcessCounterReset();

    /// Handles writes to syncing register.
    void ProcessSyncPoint();

    /// Reads the parameters again, flush false skips the host GPU flush of GPU written ones
    void RefreshParametersImpl(const std::vector<std::pair<GPUVAddr, size_t>>& segments,
                               std::vector<uint32_t>& params, bool flush = true);

    bool IsMethodExecutable(uint32_t method);

    /// Kinds of entries in the method stream. An entry is a header word followed by its words: the
    /// kind, then `count << 8`, or for registers and calls the method and a number of registers.
    /// The other thread reads every word from the cache of this one, so entries are small.
    enum StreamKind : uint32_t {
        StreamRegs = 0,     ///< values for consecutive registers from the method on
        StreamCall = 1,     ///< argument of the method
        StreamCBData = 2,   ///< `count` words of inline constant buffer data
        StreamInline = 3,   ///< `count` words of inline_data
        StreamHLE = 4,      ///< count is the index in hle_calls
        StreamDeferred = 5, ///< end of a macro that may leave a deferred instanced draw to run
        StreamPrefetch = 6, ///< count is stage | index << 3; device address (2 words), size, offset
        StreamPrefetchReset = 7, ///< prefetch ring position (2 words)
        StreamBlocks = 8,  ///< GPU IR blocks from the decode side, see ir/maxwell_frontend.h
    };

    static constexpr uint32_t MethodHeader(StreamKind kind, uint32_t method) {
        return kind | method << 8;
    }
    static constexpr uint32_t MethodOf(uint32_t header) {
        return header >> 8 & 0xFFF;
    }
    /// Added to the header of a StreamRegs entry for each register
    static constexpr uint32_t OneRegister = 1U << 20;
    static_assert(Regs::NUM_REGS <= 0xFFF);

    struct FrontUniform {
        GPUVAddr address;
        uint32_t size;
    };
    void FrontBindUniform(size_t stage);
    void FrontPrefetchUniform(size_t stage, uint32_t index);
    void FrontPrefetchReset();
    std::array<std::array<FrontUniform, Regs::MaxConstBuffers>, Regs::MaxShaderStage>
        front_uniforms{};
    bool prefetch_owned{};
    bool prefetch_stopped{};

    /// Decode side: writes a plain register.
    void FrontWrite(uint32_t method, uint32_t value) {
        // A stale register is known again once the guest sets it, even to the value decode has
        const bool was_stale = stale_count != 0 && method >= stale_min && method <= stale_max &&
                               ClearStale(method);
        // The execute side holds the same value here, and ProcessDirtyRegisters ignores it
        if (front_regs.reg_array[method] == value && !was_stale) {
            return;
        }
        front_regs.reg_array[method] = value;
        const VideoCommon::IR::RegisterUse use = ir_uses[method];
        ir_dirty |= use;
        if ((use & VideoCommon::IR::IrOnlyBit) != 0 &&
            dirty.drop_ir_regs.load(std::memory_order_relaxed)) {
            return;
        }
        if (stream_run_open && method == stream_run_next) {
            stream.Push(value);
            stream[stream_run_pos] += OneRegister;
            ++stream_run_next;
            return;
        }
        // An open run contains only plain stores. Every observable command closes it.
        // Keep the final value for register readers (including macros and verification).
        if (stream_run_open && method < stream_run_next &&
            !dirty.has_plain_effects.load(std::memory_order_relaxed)) {
            const uint32_t first = MethodOf(stream[stream_run_pos]);
            if (method >= first) {
                stream[stream_run_pos + 1 + method - first] = value;
                return;
            }
        }
        stream_run_pos = stream.Size();
        stream.Push(MethodHeader(StreamRegs, method) + OneRegister, value);
        stream_run_open = true;
        stream_run_next = method + 1;
    }

    /// Decode side: writes consecutive plain registers, `values` gives the value of each.
    template <typename Values>
    void FrontWriteRun(uint32_t method, size_t count, Values&& values);

    /// Decode side: registers an HLE macro may have changed on the execute side, the fallback
    /// of an indirect draw for example. Their decode value is unknown until decode reads them
    /// back (SyncStaleRegisters) or the guest sets them again, so decode does not wait for the
    /// GPU thread at the macro call.
    std::array<uint32_t, 8> stale_regs{};
    uint32_t stale_count{};
    uint32_t stale_min{~uint32_t{0}};
    uint32_t stale_max{};
    bool IsStale(uint32_t method) const;
    /// Returns true when the register was stale
    bool ClearStale(uint32_t method);
    void MarkStale(std::span<const uint32_t> registers);
    /// Decode side: waits for the GPU thread and copies the stale registers back.
    void SyncStaleRegisters();
    /// Decode side: an executable method is about to use or set front registers.
    void FrontStaleMethod(uint32_t method);
    /// Decode side: FrontEffects of an HLE macro, the stale registers it sets become known.
    void FrontEffectsKnown(CachedMacro* program, const std::vector<uint32_t>& parameters, bool dirty);

    void StreamHeader(StreamKind kind, uint32_t count) {
        stream_run_open = false;
        stream.Push(kind | (count << 8));
    }

    /// Decode side: side effects of an executable method that belong to the decode side.
    void FrontMethodCall(uint32_t method, uint32_t argument, uint32_t nonshadow_argument);

    void VerifyRegisters();

    /// Queued methods for the execute side
    WordStream stream;
    size_t stream_run_pos{};
    uint32_t stream_run_next{};
    bool stream_run_open{};
    /// A method since the last StreamDeferred may have left an instanced draw to run
    bool stream_instance_queued{true};
    bool stream_writes_memory{};
    std::vector<std::pair<GPUVAddr, GPUVAddr>> stream_write_ranges;
    std::vector<std::pair<DAddr, DAddr>> device_write_ranges;
    /// The first stream_write_ranges already in device_write_ranges, and their bounds
    size_t converted_write_ranges{};
    DAddr device_writes_begin{~DAddr{}};
    DAddr device_writes_end{};
    bool stream_writes_anywhere{};
    bool stream_draining{};
    std::vector<HLECall> hle_calls;
    size_t hle_count{};
    /// HLE macro call that the execute side is running
    HLECall* back_hle{};
    uint64_t stream_drains{};

    bool IsThreaded() const;
    bool AnySegmentDirty(const std::vector<std::pair<GPUVAddr, size_t>>& segments) const;
    /// Decode side: waits until the GPU thread has run every queued method
    void SyncBack();
    /// Execute side: runs stream words
    void RunWords(const uint32_t* words, size_t size, std::vector<HLECall>& calls);
    void RunBlock(StreamBlock* block);
    /// stale: registers the decode side did not know, they are not compared
    void VerifyAgainst(const Regs& front, std::span<const uint32_t> stale = {});

    VideoCommon::GPUThread::BackQueue* back_queue{};

    /// GPU IR, decode side: per register, the kinds of block that read it, and the kinds whose
    /// registers changed since the last StreamBlocks entry
    VideoCommon::IR::RegisterUseTable ir_uses{};
    VideoCommon::IR::RegisterUse ir_dirty{};
    /// A method that may draw was queued since the last blocks: a deferred instanced draw at the
    /// end of a macro may run with the registers of then
    bool ir_draw_queued{};
    std::unique_ptr<VideoCommon::IR::DecodeFrontend> ir_decode;
    /// Decode side: queues the changed IR blocks before a method that may draw
    void EmitIrBlocks();
    /// Decode side: these registers became known again
    void MarkIrKnown(std::span<const uint32_t> registers);
    Host1x::SyncpointManager* decode_syncpoints{};
    bool current_macro_payload{};
    AmpereChannel* ampere{};
    std::vector<uint32_t> turing_parameters;
    std::vector<std::unique_ptr<StreamBlock>> block_storage;
    std::mutex block_mutex;
    std::vector<StreamBlock*> free_blocks;

    MemoryManager& memory_manager;

    VideoCore::RasterizerInterface* rasterizer = nullptr;

    /// Start offsets of each macro in macro_memory
    std::array<uint32_t, 0x80> macro_positions{};

    /// Macro method that is currently being executed / being fed parameters.
    uint32_t executing_macro = 0;
    /// Parameters that have been submitted to the macro call so far.
    std::vector<uint32_t> macro_params;

    void ExecuteTuringMacro(uint32_t entry, const std::vector<uint32_t>& parameters);
    void ReadTuringMacroMemory(uint32_t method, uint32_t count);
    bool ExecuteReportCompareMacro(std::span<const uint32_t> code, const std::vector<uint32_t> & parameters);

    /// Interpreter for the macro codes uploaded to the GPU.
    std::unique_ptr<MacroEngine> macro_engine;

    Upload::State upload_state;

    alignas(64) VideoCommon::Bindings::LocalSignal undeclared_effects;
    VideoCommon::Bindings::UniformSignals uniform_signals;

    bool execute_on{true};
    bool render_condition_skipped{false};

    // Decode-side macro state separated onto its own cache line to avoid false sharing with
    // GPU-thread writes to uniform_signals.
    alignas(64) std::vector<std::pair<GPUVAddr, size_t>> macro_segments;
    std::vector<GPUVAddr> macro_addresses;
    bool current_macro_dirty{};
};

#define ASSERT_REG_POSITION(field_name, position)                                                  \
    static_assert(offsetof(Maxwell3D::Regs, field_name) == position,                               \
                  "Field " #field_name " has invalid position")

ASSERT_REG_POSITION(object_id, 0x0000);
ASSERT_REG_POSITION(nop, 0x0100);
ASSERT_REG_POSITION(notify, 0x0104);
ASSERT_REG_POSITION(wait_for_idle, 0x0110);
ASSERT_REG_POSITION(load_mme, 0x0114);
ASSERT_REG_POSITION(shadow_ram_control, 0x0124);
ASSERT_REG_POSITION(peer, 0x0128);
ASSERT_REG_POSITION(global_render, 0x0130);
ASSERT_REG_POSITION(go_idle, 0x013C);
ASSERT_REG_POSITION(trigger, 0x0140);
ASSERT_REG_POSITION(trigger_wfi, 0x0144);
ASSERT_REG_POSITION(instrumentation_method_header, 0x0150);
ASSERT_REG_POSITION(instrumentation_method_data, 0x0154);
ASSERT_REG_POSITION(upload, 0x0180);
ASSERT_REG_POSITION(launch_dma, 0x01B0);
ASSERT_REG_POSITION(inline_data, 0x01B4);
ASSERT_REG_POSITION(i2m, 0x01DC);
ASSERT_REG_POSITION(run_ds_now, 0x0200);
ASSERT_REG_POSITION(opportunistic_early_z, 0x0204);
ASSERT_REG_POSITION(aliased_line_width_enabled, 0x020C);
ASSERT_REG_POSITION(mandated_early_z, 0x0210);
ASSERT_REG_POSITION(gs_dm_fifo, 0x0214);
ASSERT_REG_POSITION(l2_cache_control, 0x0218);
ASSERT_REG_POSITION(invalidate_shader_cache, 0x021C);
ASSERT_REG_POSITION(sync_info, 0x02C8);
ASSERT_REG_POSITION(prim_circular_buffer_throttle, 0x02D0);
ASSERT_REG_POSITION(flush_invalidate_rop_mini_cache, 0x02D4);
ASSERT_REG_POSITION(surface_clip_block_id, 0x02D8);
ASSERT_REG_POSITION(alpha_circular_buffer_size, 0x02DC);
ASSERT_REG_POSITION(decompress_surface, 0x02E0);
ASSERT_REG_POSITION(zcull_rop_bypass, 0x02E4);
ASSERT_REG_POSITION(zcull_subregion, 0x02E8);
ASSERT_REG_POSITION(raster_bounding_box, 0x02EC);
ASSERT_REG_POSITION(peer_semaphore_release, 0x02F0);
ASSERT_REG_POSITION(iterated_blend_optimization, 0x02F4);
ASSERT_REG_POSITION(zcull_subregion_allocation, 0x02F8);
ASSERT_REG_POSITION(zcull_subregion_algorithm, 0x02FC);
ASSERT_REG_POSITION(ps_output_sample_mask_usage, 0x0300);
ASSERT_REG_POSITION(draw_zero_index, 0x0304);
ASSERT_REG_POSITION(l1_configuration, 0x0308);
ASSERT_REG_POSITION(render_enable_control_load_const_buffer, 0x030C);
ASSERT_REG_POSITION(spa_version, 0x0310);
ASSERT_REG_POSITION(ieee_clean_update, 0x0314);
ASSERT_REG_POSITION(snap_grid, 0x0318);
ASSERT_REG_POSITION(tessellation, 0x0320);
ASSERT_REG_POSITION(sub_tiling_perf, 0x0360);
ASSERT_REG_POSITION(zcull_subregion_report, 0x036C);
ASSERT_REG_POSITION(balanced_primitive_workload, 0x0374);
ASSERT_REG_POSITION(max_patches_per_batch, 0x0378);
ASSERT_REG_POSITION(rasterize_enable, 0x037C);
ASSERT_REG_POSITION(transform_feedback, 0x0380);
ASSERT_REG_POSITION(transform_feedback.controls, 0x0700);
ASSERT_REG_POSITION(raster_input, 0x0740);
ASSERT_REG_POSITION(transform_feedback_enabled, 0x0744);
ASSERT_REG_POSITION(primitive_restart_topology_change_enable, 0x0748);
ASSERT_REG_POSITION(alpha_fraction, 0x074C);
ASSERT_REG_POSITION(hybrid_aa_control, 0x0754);
ASSERT_REG_POSITION(shader_local_memory, 0x077C);
ASSERT_REG_POSITION(color_zero_bandwidth_clear, 0x07A4);
ASSERT_REG_POSITION(z_zero_bandwidth_clear, 0x07A8);
ASSERT_REG_POSITION(isbe_save_restore_program_offset, 0x07AC);
ASSERT_REG_POSITION(zcull_region, 0x07C0);
ASSERT_REG_POSITION(zeta_read_only, 0x07F8);
ASSERT_REG_POSITION(rt, 0x0800);
ASSERT_REG_POSITION(viewport_transform, 0x0A00);
ASSERT_REG_POSITION(viewports, 0x0C00);
ASSERT_REG_POSITION(windows, 0x0D00);
ASSERT_REG_POSITION(clip_id_extent, 0x0D40);
ASSERT_REG_POSITION(max_geometry_instances_per_task, 0x0D60);
ASSERT_REG_POSITION(visible_call_limit, 0x0D64);
ASSERT_REG_POSITION(statistics_count, 0x0D68);
ASSERT_REG_POSITION(clear_rect, 0x0D6C);
ASSERT_REG_POSITION(vertex_buffer, 0x0D74);
ASSERT_REG_POSITION(depth_mode, 0x0D7C);
ASSERT_REG_POSITION(clear_color, 0x0D80);
ASSERT_REG_POSITION(clear_depth, 0x0D90);
ASSERT_REG_POSITION(shader_cache_icache_prefetch, 0x0D94);
ASSERT_REG_POSITION(force_transition_to_beta, 0x0D98);
ASSERT_REG_POSITION(reduce_colour_thresholds, 0x0D9C);
ASSERT_REG_POSITION(clear_stencil, 0x0DA0);
ASSERT_REG_POSITION(invalidate_shader_cache_no_wfi, 0x0DA4);
ASSERT_REG_POSITION(zcull_serialization, 0x0DA8);
ASSERT_REG_POSITION(polygon_mode_front, 0x0DAC);
ASSERT_REG_POSITION(polygon_mode_back, 0x0DB0);
ASSERT_REG_POSITION(polygon_smooth, 0x0DB4);
ASSERT_REG_POSITION(zeta_mark_clean_ieee, 0x0DB8);
ASSERT_REG_POSITION(zcull_dir_format, 0x0DBC);
ASSERT_REG_POSITION(polygon_offset_point_enable, 0x0DC0);
ASSERT_REG_POSITION(polygon_offset_line_enable, 0x0DC4);
ASSERT_REG_POSITION(polygon_offset_fill_enable, 0x0DC8);
ASSERT_REG_POSITION(patch_vertices, 0x0DCC);
ASSERT_REG_POSITION(iterated_blend, 0x0DD0);
ASSERT_REG_POSITION(zcull_criteria, 0x0DD8);
ASSERT_REG_POSITION(fragment_barrier, 0x0DE0);
ASSERT_REG_POSITION(sm_timeout, 0x0DE4);
ASSERT_REG_POSITION(primitive_restart_array, 0x0DE8);
ASSERT_REG_POSITION(load_iterated_blend, 0x0DF0);
ASSERT_REG_POSITION(window_offset_x, 0x0DF8);
ASSERT_REG_POSITION(window_offset_y, 0x0DFC);
ASSERT_REG_POSITION(scissor_test, 0x0E00);
ASSERT_REG_POSITION(select_texture_headers, 0x0F10);
ASSERT_REG_POSITION(vpc_perf, 0x0F14);
ASSERT_REG_POSITION(pm_local_trigger, 0x0F18);
ASSERT_REG_POSITION(post_z_pixel_imask, 0x0F1C);
ASSERT_REG_POSITION(const_color_rendering, 0x0F40);
ASSERT_REG_POSITION(stencil_back_ref, 0x0F54);
ASSERT_REG_POSITION(stencil_back_mask, 0x0F58);
ASSERT_REG_POSITION(stencil_back_func_mask, 0x0F5C);
ASSERT_REG_POSITION(invalidate_texture_data_cache, 0x0F74);
ASSERT_REG_POSITION(tiled_cache_barrier, 0x0F7C);
ASSERT_REG_POSITION(vertex_stream_substitute, 0x0F84);
ASSERT_REG_POSITION(line_mode_clip_generated_edge_do_not_draw, 0x0F8C);
ASSERT_REG_POSITION(color_mask_common, 0x0F90);
ASSERT_REG_POSITION(vtg_warp_watermarks, 0x0F98);
ASSERT_REG_POSITION(depth_bounds, 0x0F9C);
ASSERT_REG_POSITION(sample_mask_target, 0x0FA4);
ASSERT_REG_POSITION(color_target_mrt_enable, 0x0FAC);
ASSERT_REG_POSITION(non_multisampled_z, 0x0FB0);
ASSERT_REG_POSITION(tir_mode, 0x0FB4);
ASSERT_REG_POSITION(anti_alias_raster, 0x0FB8);
ASSERT_REG_POSITION(sample_mask_pos, 0x0FBC);
ASSERT_REG_POSITION(surface_clip_id_memory, 0x0FCC);
ASSERT_REG_POSITION(tir_modulation, 0x0FD4);
ASSERT_REG_POSITION(blend_control_allow_float_pixel_kills, 0x0FDC);
ASSERT_REG_POSITION(zeta, 0x0FE0);
ASSERT_REG_POSITION(surface_clip, 0x0FF4);
ASSERT_REG_POSITION(tiled_cache_treat_heavy_as_light, 0x0FFC);
ASSERT_REG_POSITION(l2_cache_vaf, 0x1000);
ASSERT_REG_POSITION(viewport_multicast, 0x1004);
ASSERT_REG_POSITION(tessellation_cut_height, 0x1008);
ASSERT_REG_POSITION(max_gs_instances_per_task, 0x100C);
ASSERT_REG_POSITION(max_gs_output_vertices_per_task, 0x1010);
ASSERT_REG_POSITION(reserved_sw_method0, 0x1014);
ASSERT_REG_POSITION(gs_output_cb_storage_multiplier, 0x1018);
ASSERT_REG_POSITION(beta_cb_storage_constant, 0x101C);
ASSERT_REG_POSITION(ti_output_cb_storage_multiplier, 0x1020);
ASSERT_REG_POSITION(alpha_cb_storage_constraint, 0x1024);
ASSERT_REG_POSITION(reserved_sw_method1, 0x1028);
ASSERT_REG_POSITION(reserved_sw_method2, 0x102C);
ASSERT_REG_POSITION(tir_modulation_coeff, 0x1030);
ASSERT_REG_POSITION(spare_nop, 0x1044);
ASSERT_REG_POSITION(reserved_sw_method3_to_7, 0x10B0);
ASSERT_REG_POSITION(reduce_color_thresholds_unorm8, 0x10CC);
ASSERT_REG_POSITION(reserved_sw_method10_to_13, 0x10D0);
ASSERT_REG_POSITION(reduce_color_thresholds_unorm10, 0x10E0);
ASSERT_REG_POSITION(reduce_color_thresholds_unorm16, 0x10E4);
ASSERT_REG_POSITION(reduce_color_thresholds_fp11, 0x10E8);
ASSERT_REG_POSITION(reduce_color_thresholds_fp16, 0x10EC);
ASSERT_REG_POSITION(reduce_color_thresholds_srgb8, 0x10F0);
ASSERT_REG_POSITION(unbind_all_constant_buffers, 0x10F4);
ASSERT_REG_POSITION(clear_control, 0x10F8);
ASSERT_REG_POSITION(l2_cache_rop_non_interlocked_reads, 0x10FC);
ASSERT_REG_POSITION(reserved_sw_method14, 0x1100);
ASSERT_REG_POSITION(reserved_sw_method15, 0x1104);
ASSERT_REG_POSITION(no_operation_data_high, 0x110C);
ASSERT_REG_POSITION(depth_bias_control, 0x1110);
ASSERT_REG_POSITION(pm_trigger_end, 0x1114);
ASSERT_REG_POSITION(vertex_id_base, 0x1118);
ASSERT_REG_POSITION(stencil_compression_enabled, 0x111C);
ASSERT_REG_POSITION(vertex_output_attribute_skip_masks, 0x1120);
ASSERT_REG_POSITION(tir_control, 0x1130);
ASSERT_REG_POSITION(mutable_method_treat_mutable_as_heavy, 0x1134);
ASSERT_REG_POSITION(post_ps_use_pre_ps_coverage, 0x1138);
ASSERT_REG_POSITION(fill_via_triangle_mode, 0x113C);
ASSERT_REG_POSITION(blend_per_format_snorm8_unorm16_snorm16_enabled, 0x1140);
ASSERT_REG_POSITION(flush_pending_writes_sm_gloal_store, 0x1144);
ASSERT_REG_POSITION(conservative_raster_enable, 0x1148);
ASSERT_REG_POSITION(vertex_attrib_format, 0x1160);
ASSERT_REG_POSITION(multisample_sample_locations, 0x11E0);
ASSERT_REG_POSITION(offset_render_target_index_by_viewport_index, 0x11F0);
ASSERT_REG_POSITION(force_heavy_method_sync, 0x11F4);
ASSERT_REG_POSITION(multisample_coverage_to_color, 0x11F8);
ASSERT_REG_POSITION(decompress_zeta_surface, 0x11FC);
ASSERT_REG_POSITION(zeta_sparse, 0x1208);
ASSERT_REG_POSITION(invalidate_sampler_cache, 0x120C);
ASSERT_REG_POSITION(invalidate_texture_header_cache, 0x1210);
ASSERT_REG_POSITION(vertex_array_instance_first, 0x1214);
ASSERT_REG_POSITION(vertex_array_instance_subsequent, 0x1218);
ASSERT_REG_POSITION(rt_control, 0x121C);
ASSERT_REG_POSITION(compression_threshold_samples, 0x1220);
ASSERT_REG_POSITION(ps_interlock_control, 0x1224);
ASSERT_REG_POSITION(zeta_size, 0x1228);
ASSERT_REG_POSITION(sampler_binding, 0x1234);
ASSERT_REG_POSITION(draw_auto_byte_count, 0x123C);
ASSERT_REG_POSITION(post_vtg_shader_attrib_skip_mask, 0x1240);
ASSERT_REG_POSITION(ps_ticket_dispenser_value, 0x1260);
ASSERT_REG_POSITION(circular_buffer_size, 0x1280);
ASSERT_REG_POSITION(vtg_register_watermarks, 0x1284);
ASSERT_REG_POSITION(invalidate_texture_cache_no_wfi, 0x1288);
ASSERT_REG_POSITION(l2_cache_rop_interlocked_reads, 0x1290);
ASSERT_REG_POSITION(primitive_restart_topology_change_index, 0x12A4);
ASSERT_REG_POSITION(zcull_region_enable, 0x12C8);
ASSERT_REG_POSITION(depth_test_enable, 0x12CC);
ASSERT_REG_POSITION(fill_mode, 0x12D0);
ASSERT_REG_POSITION(shade_mode, 0x12D4);
ASSERT_REG_POSITION(l2_cache_rop_non_interlocked_writes, 0x12D8);
ASSERT_REG_POSITION(l2_cache_rop_interlocked_writes, 0x12DC);
ASSERT_REG_POSITION(alpha_to_coverage_dither, 0x12E0);
ASSERT_REG_POSITION(blend_per_target_enabled, 0x12E4);
ASSERT_REG_POSITION(depth_write_enabled, 0x12E8);
ASSERT_REG_POSITION(alpha_test_enabled, 0x12EC);
ASSERT_REG_POSITION(inline_index_4x8, 0x1300);
ASSERT_REG_POSITION(d3d_cull_mode, 0x1308);
ASSERT_REG_POSITION(depth_test_func, 0x130C);
ASSERT_REG_POSITION(alpha_test_ref, 0x1310);
ASSERT_REG_POSITION(alpha_test_func, 0x1314);
ASSERT_REG_POSITION(draw_auto_stride, 0x1318);
ASSERT_REG_POSITION(blend_color, 0x131C);
ASSERT_REG_POSITION(invalidate_sampler_cache_lines, 0x1330);
ASSERT_REG_POSITION(invalidate_texture_header_cache_lines, 0x1334);
ASSERT_REG_POSITION(invalidate_texture_data_cache_lines, 0x1338);
ASSERT_REG_POSITION(blend, 0x133C);
ASSERT_REG_POSITION(stencil_enable, 0x1380);
ASSERT_REG_POSITION(stencil_front_op, 0x1384);
ASSERT_REG_POSITION(stencil_front_ref, 0x1394);
ASSERT_REG_POSITION(stencil_front_func_mask, 0x1398);
ASSERT_REG_POSITION(stencil_front_mask, 0x139C);
ASSERT_REG_POSITION(draw_auto_start_byte_count, 0x13A4);
ASSERT_REG_POSITION(frag_color_clamp, 0x13A8);
ASSERT_REG_POSITION(window_origin, 0x13AC);
ASSERT_REG_POSITION(line_width_smooth, 0x13B0);
ASSERT_REG_POSITION(line_width_aliased, 0x13B4);
ASSERT_REG_POSITION(line_override_multisample, 0x1418);
ASSERT_REG_POSITION(alpha_hysteresis_rounds, 0x1420);
ASSERT_REG_POSITION(invalidate_sampler_cache_no_wfi, 0x1424);
ASSERT_REG_POSITION(invalidate_texture_header_cache_no_wfi, 0x1428);
ASSERT_REG_POSITION(global_base_vertex_index, 0x1434);
ASSERT_REG_POSITION(global_base_instance_index, 0x1438);
ASSERT_REG_POSITION(ps_warp_watermarks, 0x1450);
ASSERT_REG_POSITION(ps_register_watermarks, 0x1454);
ASSERT_REG_POSITION(store_zcull, 0x1464);
ASSERT_REG_POSITION(iterated_blend_constants, 0x1480);
ASSERT_REG_POSITION(load_zcull, 0x1500);
ASSERT_REG_POSITION(surface_clip_id_height, 0x1504);
ASSERT_REG_POSITION(surface_clip_id_clear_rect, 0x1508);
ASSERT_REG_POSITION(user_clip_enable, 0x1510);
ASSERT_REG_POSITION(zpass_pixel_count_enable, 0x1514);
ASSERT_REG_POSITION(point_size, 0x1518);
ASSERT_REG_POSITION(zcull_stats_enable, 0x151C);
ASSERT_REG_POSITION(point_sprite_enable, 0x1520);
ASSERT_REG_POSITION(shader_exceptions_enable, 0x1528);
ASSERT_REG_POSITION(clear_report_value, 0x1530);
ASSERT_REG_POSITION(anti_alias_enable, 0x1534);
ASSERT_REG_POSITION(zeta_enable, 0x1538);
ASSERT_REG_POSITION(anti_alias_alpha_control, 0x153C);
ASSERT_REG_POSITION(render_enable, 0x1550);
ASSERT_REG_POSITION(tex_sampler, 0x155C);
ASSERT_REG_POSITION(slope_scale_depth_bias, 0x156C);
ASSERT_REG_POSITION(line_anti_alias_enable, 0x1570);
ASSERT_REG_POSITION(tex_header, 0x1574);
ASSERT_REG_POSITION(active_zcull_region_id, 0x1590);
ASSERT_REG_POSITION(stencil_two_side_enable, 0x1594);
ASSERT_REG_POSITION(stencil_back_op, 0x1598);
ASSERT_REG_POSITION(framebuffer_srgb, 0x15B8);
ASSERT_REG_POSITION(depth_bias, 0x15BC);
ASSERT_REG_POSITION(zcull_region_format, 0x15C8);
ASSERT_REG_POSITION(rt_layer, 0x15CC);
ASSERT_REG_POSITION(anti_alias_samples_mode, 0x15D0);
ASSERT_REG_POSITION(edge_flag, 0x15E4);
ASSERT_REG_POSITION(draw_inline_index, 0x15E8);
ASSERT_REG_POSITION(inline_index_2x16, 0x15EC);
ASSERT_REG_POSITION(vertex_global_base_offset, 0x15F4);
ASSERT_REG_POSITION(zcull_region_pixel_offset, 0x15FC);
ASSERT_REG_POSITION(point_sprite, 0x1604);
ASSERT_REG_POSITION(program_region, 0x1608);
ASSERT_REG_POSITION(default_attributes, 0x1610);
ASSERT_REG_POSITION(draw, 0x1614);
ASSERT_REG_POSITION(vertex_id_copy, 0x161C);
ASSERT_REG_POSITION(add_to_primitive_id, 0x1620);
ASSERT_REG_POSITION(load_to_primitive_id, 0x1624);
ASSERT_REG_POSITION(shader_based_cull, 0x162C);
ASSERT_REG_POSITION(class_version, 0x1638);
ASSERT_REG_POSITION(primitive_restart, 0x1644);
ASSERT_REG_POSITION(output_vertex_id, 0x164C);
ASSERT_REG_POSITION(anti_alias_point_enable, 0x1658);
ASSERT_REG_POSITION(point_center_mode, 0x165C);
ASSERT_REG_POSITION(line_smooth_params, 0x1668);
ASSERT_REG_POSITION(line_stipple_enable, 0x166C);
ASSERT_REG_POSITION(line_smooth_edge_table, 0x1670);
ASSERT_REG_POSITION(line_stipple_params, 0x1680);
ASSERT_REG_POSITION(provoking_vertex, 0x1684);
ASSERT_REG_POSITION(two_sided_light_enabled, 0x1688);
ASSERT_REG_POSITION(polygon_stipple_enabled, 0x168C);
ASSERT_REG_POSITION(shader_control, 0x1690);
ASSERT_REG_POSITION(class_version_check, 0x16A0);
ASSERT_REG_POSITION(sph_version, 0x16A4);
ASSERT_REG_POSITION(sph_version_check, 0x16A8);
ASSERT_REG_POSITION(alpha_to_coverage_override, 0x16B4);
ASSERT_REG_POSITION(polygon_stipple_pattern, 0x1700);
ASSERT_REG_POSITION(aam_version, 0x1790);
ASSERT_REG_POSITION(aam_version_check, 0x1794);
ASSERT_REG_POSITION(zeta_layer_offset, 0x179C);
ASSERT_REG_POSITION(index_buffer, 0x17C8);
ASSERT_REG_POSITION(index_buffer32_first, 0x17E4);
ASSERT_REG_POSITION(index_buffer16_first, 0x17E8);
ASSERT_REG_POSITION(index_buffer8_first, 0x17EC);
ASSERT_REG_POSITION(index_buffer32_subsequent, 0x17F0);
ASSERT_REG_POSITION(index_buffer16_subsequent, 0x17F4);
ASSERT_REG_POSITION(index_buffer8_subsequent, 0x17F8);
ASSERT_REG_POSITION(depth_bias_clamp, 0x187C);
ASSERT_REG_POSITION(vertex_stream_instances, 0x1880);
ASSERT_REG_POSITION(point_size_attribute, 0x1910);
ASSERT_REG_POSITION(gl_cull_test_enabled, 0x1918);
ASSERT_REG_POSITION(gl_front_face, 0x191C);
ASSERT_REG_POSITION(gl_cull_face, 0x1920);
ASSERT_REG_POSITION(viewport_pixel_center, 0x1924);
ASSERT_REG_POSITION(viewport_scale_offset_enabled, 0x192C);
ASSERT_REG_POSITION(viewport_clip_control, 0x193C);
ASSERT_REG_POSITION(user_clip_op, 0x1940);
ASSERT_REG_POSITION(render_enable_override, 0x1944);
ASSERT_REG_POSITION(primitive_topology_control, 0x1948);
ASSERT_REG_POSITION(window_clip_enable, 0x194C);
ASSERT_REG_POSITION(invalidate_zcull, 0x1958);
ASSERT_REG_POSITION(zcull, 0x1968);
ASSERT_REG_POSITION(topology_override, 0x1970);
ASSERT_REG_POSITION(zcull_sync, 0x1978);
ASSERT_REG_POSITION(clip_id_test_enable, 0x197C);
ASSERT_REG_POSITION(surface_clip_id_width, 0x1980);
ASSERT_REG_POSITION(clip_id, 0x1984);
ASSERT_REG_POSITION(depth_bounds_enable, 0x19BC);
ASSERT_REG_POSITION(blend_float_zero_times_anything_is_zero, 0x19C0);
ASSERT_REG_POSITION(logic_op, 0x19C4);
ASSERT_REG_POSITION(z_compression_enable, 0x19CC);
ASSERT_REG_POSITION(clear_surface, 0x19D0);
ASSERT_REG_POSITION(clear_clip_id_surface, 0x19D4);
ASSERT_REG_POSITION(color_compression_enable, 0x19E0);
ASSERT_REG_POSITION(color_mask, 0x1A00);
ASSERT_REG_POSITION(pipe_nop, 0x1A2C);
ASSERT_REG_POSITION(spare, 0x1A30);
ASSERT_REG_POSITION(report_semaphore, 0x1B00);
ASSERT_REG_POSITION(vertex_streams, 0x1C00);
ASSERT_REG_POSITION(blend_per_target, 0x1E00);
ASSERT_REG_POSITION(vertex_stream_limits, 0x1F00);
ASSERT_REG_POSITION(pipelines, 0x2000);
ASSERT_REG_POSITION(falcon, 0x2300);
ASSERT_REG_POSITION(const_buffer, 0x2380);
ASSERT_REG_POSITION(bind_groups, 0x2400);
ASSERT_REG_POSITION(color_clamp_enable, 0x2600);
ASSERT_REG_POSITION(bindless_texture_const_buffer_slot, 0x2608);
ASSERT_REG_POSITION(trap_handler, 0x260C);
ASSERT_REG_POSITION(stream_out_layout, 0x2800);
ASSERT_REG_POSITION(shader_performance, 0x333C);
ASSERT_REG_POSITION(shadow_scratch, 0x3400);

#undef ASSERT_REG_POSITION

} // namespace Tegra::Engines
