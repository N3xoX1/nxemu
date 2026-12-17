// SPDX-License-Identifier: GPL-2.0-or-later

// Dynamic state of the draws, from their GPU IR blocks

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

#include <boost/container/static_vector.hpp>

#include "yuzu_common/common_types.h"
#include "yuzu_common/logging/log.h"
#include "video_settings.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/renderer_vulkan/ir_to_vk.h"
#include "yuzu_video_core/renderer_vulkan/maxwell_to_vk.h"
#include "yuzu_video_core/renderer_vulkan/surface_clip_state.h"
#include "yuzu_video_core/renderer_vulkan/vk_draw_state.h"
#include "yuzu_video_core/renderer_vulkan/vk_rasterizer.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

namespace IR = VideoCommon::IR;
using VideoCore::Surface::PixelFormat;

namespace {

bool IsD24(PixelFormat format) {
    return format == PixelFormat::S8_UINT_D24_UNORM || format == PixelFormat::D24_UNORM_S8_UINT ||
           format == PixelFormat::X8_D24_UNORM;
}

/// Records a stencil value of both faces with set(cmdbuf, faces, value)
template <typename Set>
void RecordStencilFaces(Scheduler& scheduler, u32 front, u32 back, Set set) {
    scheduler.Record([front, back, set](vk::CommandBuffer cmdbuf) {
        if (front == back) {
            set(cmdbuf, VK_STENCIL_FACE_FRONT_AND_BACK, front);
            return;
        }
        set(cmdbuf, VK_STENCIL_FACE_FRONT_BIT, front);
        set(cmdbuf, VK_STENCIL_FACE_BACK_BIT, back);
    });
}

template <typename T>
bool SameBytes(const T& lhs, const T& rhs) {
    return std::memcmp(&lhs, &rhs, sizeof(T)) == 0;
}

/// Returns the depth offset that lets ordered depth tests pass on values a 24-bit buffer would
/// store as equal, for hosts that keep those buffers in a floating point format
// TODO: confirm on AMD for safety
float EmulatedDepthCompareOffset(const Device& device, const IR::DrawBlocks& blocks) {
    const IR::DepthStencilBlock& state = *blocks.depth_stencil;
    if (device.SupportsD24DepthBuffer() || state.depth_test == 0 || state.depth_write != 0) {
        return 0.0f;
    }
    switch (blocks.targets->depth_format) {
    case PixelFormat::S8_UINT_D24_UNORM:
    case PixelFormat::D24_UNORM_S8_UINT:
    case PixelFormat::X8_D24_UNORM:
        break;
    default:
        return 0.0f;
    }
    static constexpr float step = 1.0f / 16777215.0f;
    switch (state.depth_compare) {
    case IR::CompareOp::GreaterEqual:
        return step;
    case IR::CompareOp::LessEqual:
        return -step;
    default:
        return 0.0f;
    }
}

/// The render area, which the viewports of a block with whole_render_area are
struct RenderArea {
    u32 x;
    u32 y;
    u32 width;
    u32 height;
    bool upside_down;
};

RenderArea ToRenderArea(const IR::ViewportsBlock& block) {
    const IR::ViewportsBlock::Viewport& src = block.viewports[0];
    const bool upside_down = std::signbit(src.height);
    return RenderArea{
        .x = static_cast<u32>(src.x),
        .y = static_cast<u32>(upside_down ? src.y + src.height : src.y),
        .width = static_cast<u32>(src.width),
        .height = static_cast<u32>(std::abs(src.height)),
        .upside_down = upside_down,
    };
}

ViewportList BlockViewports(const Device& device, const IR::ViewportsBlock& block, float scale,
                            float depth_offset) {
    ViewportList list;
    if (block.whole_render_area != 0) {
        const RenderArea area = ToRenderArea(block);
        list.fill(SurfaceClipViewport(area.x, area.y, area.width, area.height, area.upside_down,
                                      scale));
        return list;
    }
    for (size_t index = 0; index < list.size(); ++index) {
        list[index] = GetViewportState(device, block, index, scale, depth_offset);
    }
    return list;
}

ScissorList BlockScissors(const IR::ViewportsBlock& block, u32 up_scale, u32 down_shift) {
    ScissorList list;
    if (block.whole_render_area != 0) {
        list.fill(RenderAreaScissor(block, up_scale, down_shift));
        return list;
    }
    for (size_t index = 0; index < list.size(); ++index) {
        list[index] = GetScissorState(block, index, up_scale, down_shift);
    }
    return list;
}

} // Anonymous namespace

float ScaleViewportValue(float value, float scale) {
    float new_value = value * scale;
    if (scale < 1.0f) {
        const bool sign = std::signbit(value);
        new_value = std::round(std::abs(new_value));
        new_value = sign ? -new_value : new_value;
    }
    return new_value;
}

VkViewport MakeHostViewport(const Device& device, float x, float y, float width, float height,
                            float min_depth, float max_depth, bool negative_y) {
    if (!device.IsNvViewportSwizzleSupported() && negative_y) {
        // Flip by viewport height
        y += height;
        height = -height;
    }
    VkViewport viewport{
        .x = x,
        .y = y,
        .width = width != 0.0f ? width : 1.0f,
        .height = height != 0.0f ? height : 1.0f,
        .minDepth = min_depth,
        .maxDepth = max_depth,
    };
    if (!device.IsExtDepthRangeUnrestrictedSupported()) {
        viewport.minDepth = std::clamp(viewport.minDepth, 0.0f, 1.0f);
        viewport.maxDepth = std::clamp(viewport.maxDepth, 0.0f, 1.0f);
    }
    return viewport;
}

VkViewport GetViewportState(const Device& device, const IR::ViewportsBlock& block,
                            size_t index, float scale, float depth_offset) {
    const IR::ViewportsBlock::Viewport& src = block.viewports[index];
    return MakeHostViewport(device, ScaleViewportValue(src.x, scale),
                            ScaleViewportValue(src.y, scale), ScaleViewportValue(src.width, scale),
                            ScaleViewportValue(src.height, scale), src.min_depth + depth_offset,
                            src.max_depth + depth_offset,
                            src.swizzle[1] == IR::ViewportSwizzle::NegativeY);
}

VkRect2D MakeScissor(s32 min_x, s32 max_x, s32 min_y, s32 max_y, u32 up_scale, u32 down_shift) {
    const auto scale_up = [&](s32 value) -> s32 {
        if (value == 0) {
            return 0U;
        }
        const s32 upset = value * up_scale;
        s32 acumm = 0;
        if ((up_scale >> down_shift) == 0) {
            acumm = upset % 2;
        }
        const s32 converted_value = (value * up_scale) >> down_shift;
        return value < 0 ? std::min<s32>(converted_value - acumm, -1)
                         : std::max<s32>(converted_value + acumm, 1);
    };
    min_y = std::max(min_y, 0);
    max_y = std::max(max_y, 0);
    VkRect2D scissor;
    scissor.offset.x = scale_up(min_x);
    scissor.offset.y = scale_up(min_y);
    scissor.extent.width = scale_up(max_x - min_x);
    scissor.extent.height = scale_up(max_y - min_y);
    return scissor;
}

VkRect2D GetScissorState(const IR::ViewportsBlock& block, size_t index, u32 up_scale,
                         u32 down_shift) {
    if ((block.scissor_mask >> index & 1) == 0) {
        return VkRect2D{.offset = {0, 0},
                        .extent = {static_cast<u32>(std::numeric_limits<s32>::max()),
                                   static_cast<u32>(std::numeric_limits<s32>::max())}};
    }
    const IR::ViewportsBlock::Scissor& src = block.scissors[index];
    return MakeScissor(src.min_x, src.max_x, src.min_y, src.max_y, up_scale, down_shift);
}

VkRect2D RenderAreaScissor(const IR::ViewportsBlock& block, u32 up_scale, u32 down_shift) {
    const RenderArea area = ToRenderArea(block);
    return SurfaceClipScissor(area.x, area.y, area.width, area.height, up_scale, down_shift);
}

void RasterizerVulkan::SetDepthCompareOffset(float offset) {
    if (depth_compare_offset != offset) {
        depth_compare_offset = offset;
        state_tracker.InvalidateViewports();
    }
}

void RasterizerVulkan::UpdateViewportsState(const IR::DrawBlocks& blocks) {
    const float depth_offset = EmulatedDepthCompareOffset(device, blocks);
    SetDepthCompareOffset(depth_offset);
    if (!state_tracker.TouchViewports()) {
        return;
    }
    maxwell3d->dirty.flags[Dirty::Scissors] = true;
    const float scale = texture_cache.IsRescaling() ? videoSettings.resolution_info.up_factor : 1.0f;
    const ViewportList list = BlockViewports(device, *blocks.viewports, scale, depth_offset);
    if (IR::GetMode() == IR::Mode::Verify) [[unlikely]] {
        VerifyViewports(device, maxwell3d->regs, list, scale, depth_offset);
    }
    scheduler.Record([this, list](vk::CommandBuffer cmdbuf) {
        const u32 num_viewports = std::min<u32>(device.GetMaxViewports(), IR::ViewportsBlock::Count);
        cmdbuf.SetViewport(0, vk::Span<VkViewport>(list.data(), num_viewports));
    });
}

void RasterizerVulkan::UpdateScissorsState(const IR::ViewportsBlock& block) {
    if (!state_tracker.TouchScissors()) {
        return;
    }
    const bool scaled = texture_cache.IsRescaling();
    const u32 up_scale = scaled ? videoSettings.resolution_info.up_scale : 1U;
    const u32 down_shift = scaled ? videoSettings.resolution_info.down_shift : 0U;
    const ScissorList list = BlockScissors(block, up_scale, down_shift);
    if (IR::GetMode() == IR::Mode::Verify) [[unlikely]] {
        VerifyScissors(maxwell3d->regs, list, up_scale, down_shift);
    }
    scheduler.Record([this, list](vk::CommandBuffer cmdbuf) {
        const u32 num_scissors = std::min<u32>(device.GetMaxViewports(), IR::ViewportsBlock::Count);
        cmdbuf.SetScissor(0, vk::Span<VkRect2D>(list.data(), num_scissors));
    });
}

float RasterizerVulkan::ScaleD24DepthBias(float units) const {
    if (device.SupportsD24DepthBuffer() || program_id != 0x1006A800016E000ULL) {
        return units;
    }
    // Only activate this in Super Smash Brothers Ultimate
    // the base formulas can be obtained from here:
    //   https://docs.microsoft.com/en-us/windows/win32/direct3d11/d3d10-graphics-programming-guide-output-merger-stage-depth-bias
    const double rescale_factor =
        static_cast<double>(1ULL << (32 - 24)) / (static_cast<double>(0x1.ep+127));
    return static_cast<float>(static_cast<double>(units) * rescale_factor);
}

void RasterizerVulkan::UpdateDynamicStates(const IR::DrawBlocks& blocks) {
    const IR::RasterBlock& raster = *blocks.raster;
    const IR::DepthStencilBlock& depth_stencil = *blocks.depth_stencil;
    const IR::BlendBlock& blend = *blocks.blend;

    if (!state_tracker.HasDynamicChanges()) [[likely]] {
        // Only the enable of the depth bias also depends on the draw
        if (device.IsExtExtendedDynamicStateSupported() &&
            device.IsExtExtendedDynamicState2Supported()) {
            UpdateDepthBiasEnable(raster, blocks.command.args.topology);
        }
        return;
    }
    UpdateViewportsState(blocks);
    UpdateScissorsState(*blocks.viewports);
    if (state_tracker.TouchDepthBias()) {
        float units = raster.depth_bias_constant;
        if (IsD24(blocks.targets->depth_format)) {
            units = ScaleD24DepthBias(units);
        }
        scheduler.Record([units, clamp = raster.depth_bias_clamp,
                          slope = raster.depth_bias_slope](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetDepthBias(units, clamp, slope);
        });
    }
    if (state_tracker.TouchBlendConstants()) {
        scheduler.Record([constants = blend.constants](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetBlendConstants(constants.data());
        });
    }
    if (state_tracker.TouchDepthBounds() && device.CanUseDepthBoundsDynamicState()) {
        scheduler.Record([min = depth_stencil.min_bounds,
                          max = depth_stencil.max_bounds](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetDepthBounds(min, max);
        });
    }
    UpdateStencilFaces(depth_stencil);
    if (state_tracker.TouchLineWidth()) {
        scheduler.Record([width = raster.line_width](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetLineWidth(width);
        });
    }
    if (device.IsExtExtendedDynamicStateSupported()) {
        if (state_tracker.TouchCullMode()) {
            scheduler.Record([mode = IrToVK::CullMode(raster)](vk::CommandBuffer cmdbuf) {
                cmdbuf.SetCullModeEXT(mode);
            });
        }
        if (state_tracker.TouchDepthCompareOp()) {
            scheduler.Record([op = IrToVK::CompareOp(depth_stencil.depth_compare)](
                                 vk::CommandBuffer cmdbuf) { cmdbuf.SetDepthCompareOpEXT(op); });
        }
        if (state_tracker.TouchFrontFace()) {
            scheduler.Record([face = IrToVK::FrontFace(raster.front_face)](
                                 vk::CommandBuffer cmdbuf) { cmdbuf.SetFrontFaceEXT(face); });
        }
        if (state_tracker.TouchStencilOp()) {
            scheduler.Record([front = depth_stencil.front,
                              back = depth_stencil.back](vk::CommandBuffer cmdbuf) {
                const auto set = [&cmdbuf](VkStencilFaceFlags faces,
                                           const IR::DepthStencilBlock::Face& face) {
                    cmdbuf.SetStencilOpEXT(faces, IrToVK::StencilOp(face.fail),
                                           IrToVK::StencilOp(face.pass),
                                           IrToVK::StencilOp(face.depth_fail),
                                           IrToVK::CompareOp(face.compare));
                };
                if (SameBytes(front, back)) {
                    set(VK_STENCIL_FACE_FRONT_AND_BACK, front);
                    return;
                }
                set(VK_STENCIL_FACE_FRONT_BIT, front);
                set(VK_STENCIL_FACE_BACK_BIT, back);
            });
        }
        if (state_tracker.TouchStateEnable()) {
            UpdateStateEnables(blocks);
        }
        if (device.IsExtExtendedDynamicState2Supported()) {
            UpdateDepthBiasEnable(raster, blocks.command.args.topology);
        }
        if (device.IsExtExtendedDynamicState2ExtrasSupported() && state_tracker.TouchLogicOp()) {
            scheduler.Record([op = IrToVK::LogicOp(blend.logic_op)](vk::CommandBuffer cmdbuf) {
                cmdbuf.SetLogicOpEXT(op);
            });
        }
        if (device.IsExtExtendedDynamicState3Supported()) {
            UpdateBlending(blocks);
        }
    }
    if (has_dynamic_vertex_input && maxwell3d->dirty.flags[Dirty::VertexInput]) {
        RefreshVertexInput(*blocks.vertex_input, *blocks.vertex_buffers);
    }
}

void RasterizerVulkan::UpdateDepthBiasEnable(const IR::RasterBlock& raster,
                                             IR::Topology topology) {
    // The bias has an enable for points, one for lines and one for polygons, so a draw that only
    // changes the topology can need another one
    const bool topology_changed = state_tracker.ChangePrimitiveTopology(
        static_cast<Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology>(topology));
    if (state_tracker.TouchDepthBiasEnable() || topology_changed) {
        scheduler.Record([enable = IR::DepthBiasApplies(raster, topology)](
                             vk::CommandBuffer cmdbuf) { cmdbuf.SetDepthBiasEnableEXT(enable); });
    }
}

void RasterizerVulkan::UpdateStencilFaces(const IR::DepthStencilBlock& block) {
    if (!state_tracker.TouchStencilProperties()) {
        return;
    }
    state_tracker.TouchStencilReference();
    state_tracker.TouchStencilWriteMask();
    state_tracker.TouchStencilCompare();

    const IR::DepthStencilBlock::Face& front = block.front;
    const IR::DepthStencilBlock::Face& back = block.back;
    const bool front_ref = state_tracker.CheckStencilReferenceFront(front.reference);
    const bool back_ref = state_tracker.CheckStencilReferenceBack(back.reference);
    if (front_ref || back_ref) {
        RecordStencilFaces(scheduler, front.reference, back.reference,
                           [](vk::CommandBuffer cmdbuf, VkStencilFaceFlags faces, u32 value) {
                               cmdbuf.SetStencilReference(faces, value);
                           });
    }
    const bool front_write = state_tracker.CheckStencilWriteMaskFront(front.write_mask);
    const bool back_write = state_tracker.CheckStencilWriteMaskBack(back.write_mask);
    if (front_write || back_write) {
        RecordStencilFaces(scheduler, front.write_mask, back.write_mask,
                           [](vk::CommandBuffer cmdbuf, VkStencilFaceFlags faces, u32 value) {
                               cmdbuf.SetStencilWriteMask(faces, value);
                           });
    }
    const bool front_compare = state_tracker.CheckStencilCompareMaskFront(front.compare_mask);
    const bool back_compare = state_tracker.CheckStencilCompareMaskBack(back.compare_mask);
    if (front_compare || back_compare) {
        RecordStencilFaces(scheduler, front.compare_mask, back.compare_mask,
                           [](vk::CommandBuffer cmdbuf, VkStencilFaceFlags faces, u32 value) {
                               cmdbuf.SetStencilCompareMask(faces, value);
                           });
    }
    state_tracker.ClearStencilReset();
}

void RasterizerVulkan::UpdateStateEnables(const IR::DrawBlocks& blocks) {
    const IR::RasterBlock& raster = *blocks.raster;
    const IR::DepthStencilBlock& depth_stencil = *blocks.depth_stencil;
    if (state_tracker.TouchDepthBoundsTestEnable() && device.CanUseDepthBoundsDynamicState()) {
        bool enable = depth_stencil.bounds_test != 0;
        if (enable && !device.IsDepthBoundsSupported()) {
            LOG_WARNING(Render_Vulkan, "Depth bounds is enabled but not supported");
            enable = false;
        }
        scheduler.Record([enable](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetDepthBoundsTestEnableEXT(enable);
        });
    }
    if (state_tracker.TouchDepthTestEnable()) {
        scheduler.Record([enable = depth_stencil.depth_test != 0](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetDepthTestEnableEXT(enable);
        });
    }
    if (state_tracker.TouchDepthWriteEnable()) {
        scheduler.Record([enable = depth_stencil.depth_write != 0](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetDepthWriteEnableEXT(enable);
        });
    }
    if (state_tracker.TouchStencilTestEnable()) {
        scheduler.Record([enable = depth_stencil.stencil_test != 0](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetStencilTestEnableEXT(enable);
        });
    }
    if (device.IsExtExtendedDynamicState2Supported()) {
        if (state_tracker.TouchPrimitiveRestartEnable()) {
            scheduler.Record([enable = raster.primitive_restart != 0](vk::CommandBuffer cmdbuf) {
                cmdbuf.SetPrimitiveRestartEnableEXT(enable);
            });
        }
        if (state_tracker.TouchRasterizerDiscardEnable()) {
            scheduler.Record([enable = raster.discard != 0](vk::CommandBuffer cmdbuf) {
                cmdbuf.SetRasterizerDiscardEnableEXT(enable);
            });
        }
    }
    if (device.IsExtExtendedDynamicState3EnablesSupported()) {
        if (state_tracker.TouchLogicOpEnable()) {
            scheduler.Record([enable = blocks.blend->logic_op_enable != 0](
                                 vk::CommandBuffer cmdbuf) { cmdbuf.SetLogicOpEnableEXT(enable); });
        }
        if (state_tracker.TouchDepthClampEnable()) {
            scheduler.Record([enable = raster.depth_clamp != 0](vk::CommandBuffer cmdbuf) {
                cmdbuf.SetDepthClampEnableEXT(enable);
            });
        }
    }
}

void RasterizerVulkan::UpdateBlending(const IR::DrawBlocks& blocks) {
    const IR::BlendBlock& blend = *blocks.blend;
    if (!state_tracker.TouchBlending()) {
        return;
    }
    if (state_tracker.TouchColorMask()) {
        std::array<VkColorComponentFlags, IR::TargetsBlock::MaxColors> masks;
        std::ranges::transform(blend.targets, masks.begin(), IrToVK::ColorMask);
        scheduler.Record(
            [masks](vk::CommandBuffer cmdbuf) { cmdbuf.SetColorWriteMaskEXT(0, masks); });
    }
    if (state_tracker.TouchBlendEnable()) {
        std::array<VkBool32, IR::TargetsBlock::MaxColors> enables;
        for (size_t index = 0; index < enables.size(); ++index) {
            // Blending is not defined for integer formats
            const PixelFormat format = blocks.targets->output_formats[index];
            const bool is_integer = format != PixelFormat::Invalid &&
                                    VideoCore::Surface::IsPixelFormatInteger(format);
            enables[index] =
                blend.targets[index].enable != 0 && !is_integer ? VK_TRUE : VK_FALSE;
        }
        scheduler.Record(
            [enables](vk::CommandBuffer cmdbuf) { cmdbuf.SetColorBlendEnableEXT(0, enables); });
    }
    if (state_tracker.TouchBlendEquations()) {
        std::array<VkColorBlendEquationEXT, IR::TargetsBlock::MaxColors> equations;
        for (size_t index = 0; index < equations.size(); ++index) {
            const IR::BlendBlock::Target& target = blend.targets[index];
            equations[index] = VkColorBlendEquationEXT{
                .srcColorBlendFactor = IrToVK::BlendFactor(target.src_color),
                .dstColorBlendFactor = IrToVK::BlendFactor(target.dst_color),
                .colorBlendOp = IrToVK::BlendOp(target.color_op),
                .srcAlphaBlendFactor = IrToVK::BlendFactor(target.src_alpha),
                .dstAlphaBlendFactor = IrToVK::BlendFactor(target.dst_alpha),
                .alphaBlendOp = IrToVK::BlendOp(target.alpha_op),
            };
        }
        scheduler.Record([equations](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetColorBlendEquationEXT(0, equations);
        });
    }
}

void RasterizerVulkan::RefreshVertexInput(const IR::VertexInputBlock& input,
                                          const IR::VertexBuffersBlock& buffers) {
    boost::container::static_vector<VkVertexInputBindingDescription2EXT, 32> bindings;
    boost::container::static_vector<VkVertexInputAttributeDescription2EXT, 32> attributes;

    // vkCmdSetVertexInputEXT replaces the complete vertex input state
    u32 used_bindings{};
    for (u32 index = 0; index < IR::VertexInputBlock::Count; ++index) {
        const IR::VertexInputBlock::Attribute& attribute = input.attributes[index];
        if (attribute.enable == 0) {
            continue;
        }
        VkFormat& format = vertex_format_cache[(static_cast<u32>(attribute.numeric) << 6) |
                                               static_cast<u32>(attribute.layout)];
        if (format == VK_FORMAT_UNDEFINED) [[unlikely]] {
            // Both enums have the numbers of the registers (checked in maxwell_lowering.cpp)
            using GuestAttribute = Tegra::Engines::Maxwell3D::Regs::VertexAttribute;
            format = MaxwellToVK::VertexFormat(
                device, static_cast<GuestAttribute::Type>(attribute.numeric),
                static_cast<GuestAttribute::Size>(attribute.layout));
        }
        attributes.push_back({
            .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
            .pNext = nullptr,
            .location = index,
            .binding = attribute.buffer,
            .format = format,
            .offset = attribute.offset,
        });
        used_bindings |= u32{1} << attribute.buffer;
    }
    for (u32 mask = used_bindings; mask != 0; mask &= mask - 1) {
        const u32 binding = static_cast<u32>(std::countr_zero(mask));
        const bool is_instanced = ((input.instanced_mask >> binding) & 1) != 0;
        bindings.push_back({
            .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
            .pNext = nullptr,
            .binding = binding,
            .stride = buffers.buffers[binding].stride,
            .inputRate = is_instanced ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX,
            .divisor = is_instanced ? input.divisors[binding] : 1,
        });
    }
    maxwell3d->dirty.flags[Dirty::VertexInput] = false;
    scheduler.Record([bindings, attributes](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetVertexInputEXT(bindings, attributes);
    });
}

void RasterizerVulkan::HandleTransformFeedback(const IR::DrawBlocks& blocks) {
    const bool enable = blocks.transform_feedback->enable != 0;
    if (!device.IsExtTransformFeedbackSupported()) {
        // The pipelines write what transform feedback captures themselves
        buffer_cache.runtime.SetEmulatedTransformFeedbackEnabled(enable);
        return;
    }
    query_cache.CounterEnable(VideoCommon::QueryType::StreamingByteCount, enable);
    if (enable) {
        static constexpr size_t TESSELLATION_CONTROL = 2;
        static constexpr size_t TESSELLATION_EVALUATION = 3;
        UNIMPLEMENTED_IF(blocks.programs->programs[TESSELLATION_CONTROL] != 0 ||
                         blocks.programs->programs[TESSELLATION_EVALUATION] != 0);
    }
}

} // namespace Vulkan

