// SPDX-License-Identifier: GPL-2.0-or-later

// Dynamic state of the direct draws that come as GPU IR blocks

#ifdef NXEMU_GPU_IR

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

#include <boost/container/static_vector.hpp>

#include "yuzu_common/common_types.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "yuzu_video_core/renderer_vulkan/ir_to_vk.h"
#include "yuzu_video_core/renderer_vulkan/maxwell_to_vk.h"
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

} // Anonymous namespace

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
    ClearVertexInputFlags();
    scheduler.Record([bindings, attributes](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetVertexInputEXT(bindings, attributes);
    });
}

void RasterizerVulkan::VerifyBlocks(const IR::DrawBlocks& blocks) const {
    const Tegra::Engines::Maxwell3D::Regs& regs = maxwell3d->regs;
    // Without any dynamic state the key holds nearly all the state of a draw
    FixedPipelineState registers{};
    FixedPipelineState from_blocks{};
    FixedPipelineState::RefreshFlags dirty{true, true, true, true};
    registers.RefreshFromRegisters(regs, maxwell3d->draw_manager->GetDrawState().topology,
                                   maxwell3d->engine_state, DynamicFeatures{}, dirty);
    dirty = {true, true, true, true};
    from_blocks.RefreshFromBlocks(blocks, DynamicFeatures{}, dirty);
    const auto check = [](bool same, IR::BlockKind kind) {
        if (!same) {
            IR::ReportBackendMismatch(kind);
        }
    };
    check(registers.raw1 == from_blocks.raw1 && registers.raw2 == from_blocks.raw2 &&
              registers.point_size == from_blocks.point_size &&
              registers.dynamic_state.raw1 == from_blocks.dynamic_state.raw1,
          IR::BlockKind::Raster);
    check(registers.color_formats == from_blocks.color_formats, IR::BlockKind::Targets);
    check(registers.viewport_swizzles == from_blocks.viewport_swizzles, IR::BlockKind::Viewports);
    check(registers.dynamic_state.raw2 == from_blocks.dynamic_state.raw2,
          IR::BlockKind::DepthStencil);
    check(SameBytes(registers.attachments, from_blocks.attachments) &&
              registers.alpha_test_ref == from_blocks.alpha_test_ref,
          IR::BlockKind::Blend);
    check(SameBytes(registers.attributes, from_blocks.attributes) &&
              registers.enabled_divisors == from_blocks.enabled_divisors &&
              registers.binding_divisors == from_blocks.binding_divisors,
          IR::BlockKind::VertexInput);
    check(registers.vertex_strides == from_blocks.vertex_strides, IR::BlockKind::VertexBuffers);

    // What is always dynamic. Bit patterns are compared: the registers can hold a NaN.
    const IR::RasterBlock& raster = *blocks.raster;
    const std::array raster_values{raster.line_width, raster.depth_bias_constant,
                                   raster.depth_bias_clamp, raster.depth_bias_slope};
    const std::array raster_registers{
        regs.line_anti_alias_enable != 0 ? regs.line_width_smooth : regs.line_width_aliased,
        regs.depth_bias / 2.0f, regs.depth_bias_clamp, regs.slope_scale_depth_bias};
    check(SameBytes(raster_values, raster_registers) &&
              (raster.count_samples != 0) == (regs.zpass_pixel_count_enable != 0),
          IR::BlockKind::Raster);

    const std::array blend_registers{regs.blend_color.r, regs.blend_color.g, regs.blend_color.b,
                                     regs.blend_color.a};
    check(SameBytes(blocks.blend->constants, blend_registers), IR::BlockKind::Blend);

    const IR::DepthStencilBlock& depth_stencil = *blocks.depth_stencil;
    const bool two_sided = regs.stencil_two_side_enable != 0;
    const std::array stencil_values{depth_stencil.front.reference, depth_stencil.front.write_mask,
                                    depth_stencil.front.compare_mask, depth_stencil.back.reference,
                                    depth_stencil.back.write_mask, depth_stencil.back.compare_mask};
    const std::array<u32, 6> stencil_registers{
        regs.stencil_front_ref,
        regs.stencil_front_mask,
        regs.stencil_front_func_mask,
        two_sided ? regs.stencil_back_ref : regs.stencil_front_ref,
        two_sided ? regs.stencil_back_mask : regs.stencil_front_mask,
        two_sided ? regs.stencil_back_func_mask : regs.stencil_front_func_mask};
    const std::array bounds{depth_stencil.min_bounds, depth_stencil.max_bounds};
    const std::array bounds_registers{regs.depth_bounds[0], regs.depth_bounds[1]};
    check(stencil_values == stencil_registers && SameBytes(bounds, bounds_registers),
          IR::BlockKind::DepthStencil);

    const IR::ResourceTablesBlock& tables = *blocks.resource_tables;
    const bool linked = regs.sampler_binding ==
                        Tegra::Engines::Maxwell3D::Regs::SamplerBinding::ViaHeaderBinding;
    check(tables.images == regs.tex_header.Address() &&
              tables.samplers == regs.tex_sampler.Address() &&
              tables.last_image == regs.tex_header.limit &&
              tables.last_sampler == (linked ? regs.tex_header.limit : regs.tex_sampler.limit) &&
              (tables.linked_samplers != 0) == linked,
          IR::BlockKind::ResourceTables);
}

} // namespace Vulkan

#endif // NXEMU_GPU_IR
