// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/ir/state_changes.h"

#include <cstring>

namespace VideoCommon::IR {
namespace {

/// Blocks are compared as bytes: the floats can be NaN
template <typename T>
bool Differ(const T& lhs, const T& rhs) {
    return std::memcmp(&lhs, &rhs, sizeof(T)) != 0;
}

} // namespace

StateChanges ChangesBetween(const TargetsBlock& from, const TargetsBlock& to) {
    StateChanges changes{};
    if (from.color_samples != to.color_samples) {
        changes.groups |= GroupRange(StateGroup::Color0, StateGroup::Depth);
    }
    for (std::size_t i = 0; i < TargetsBlock::MaxColors; ++i) {
        // The native pipeline uses only bound formats. Moving an active surface
        // does not change the key, but binding or unbinding it can.
        changes.AddIf(from.colors[i].HasAttachment() != to.colors[i].HasAttachment(),
                      StateGroup::OutputFormats);
        changes.AddIf(Differ(from.colors[i], to.colors[i]),
                      static_cast<StateGroup>(static_cast<std::size_t>(StateGroup::Color0) + i));
    }
    changes.AddIf(from.depth_samples != to.depth_samples || Differ(from.depth, to.depth),
                  StateGroup::Depth);
    changes.AddIf(from.render_width != to.render_width || from.render_height != to.render_height,
                  StateGroup::RenderArea);
    changes.AddIf(Differ(from.output_slots, to.output_slots), StateGroup::OutputSlots);
    changes.AddIf(Differ(from.output_formats, to.output_formats) ||
                      from.depth_format != to.depth_format ||
                      from.opaque_outputs != to.opaque_outputs,
                  StateGroup::OutputFormats);
    return changes;
}

StateChanges ChangesBetween(const ViewportsBlock& from, const ViewportsBlock& to) {
    StateChanges changes{};
    if (Differ(from.viewports, to.viewports)) {
        for (std::size_t i = 0; i < ViewportsBlock::Count; ++i) {
            const ViewportsBlock::Viewport& old_viewport = from.viewports[i];
            const ViewportsBlock::Viewport& viewport = to.viewports[i];
            static_assert(offsetof(ViewportsBlock::Viewport, swizzle) == 6 * sizeof(float));
            const bool rect = std::memcmp(&old_viewport, &viewport,
                                          offsetof(ViewportsBlock::Viewport, swizzle)) != 0;
            changes.AddIf(rect, StateGroup::ViewportRects);
            // Draws are cut by the area then
            changes.AddIf(rect && to.whole_render_area != 0, StateGroup::Scissors);
            changes.AddIf(Differ(old_viewport.swizzle, viewport.swizzle),
                          StateGroup::ViewportSwizzles);
        }
    }
    changes.AddIf(Differ(from.scissors, to.scissors) || from.scissor_mask != to.scissor_mask,
                  StateGroup::Scissors);
    if (from.whole_render_area != to.whole_render_area) {
        changes.Add(StateGroup::ViewportRects);
        changes.Add(StateGroup::Scissors);
    }
    return changes;
}

StateChanges ChangesBetween(const VertexBuffersBlock& from, const VertexBuffersBlock& to) {
    StateChanges changes{};
    for (std::size_t i = 0; i < VertexBuffersBlock::Count; ++i) {
        changes.AddBuffer(i, from.buffers[i], to.buffers[i]);
    }
    return changes;
}

StateChanges ChangesBetween(const ProgramsBlock& from, const ProgramsBlock& to) {
    StateChanges changes{};
    changes.AddIf(Differ(from, to), StateGroup::Programs);
    return changes;
}

StateChanges ChangesBetween(const RasterBlock& from, const RasterBlock& to) {
    StateChanges changes{};
    changes.AddIf(Differ(from.line_width, to.line_width), StateGroup::LineWidth);
    changes.AddIf(Differ(from.depth_bias_constant, to.depth_bias_constant) ||
                      Differ(from.depth_bias_clamp, to.depth_bias_clamp) ||
                      Differ(from.depth_bias_slope, to.depth_bias_slope),
                  StateGroup::DepthBias);
    changes.AddIf(from.depth_bias_points != to.depth_bias_points ||
                      from.depth_bias_lines != to.depth_bias_lines ||
                      from.depth_bias_polygons != to.depth_bias_polygons,
                  StateGroup::DepthBiasEnable);
    changes.AddIf(from.cull_face != to.cull_face || from.cull_enable != to.cull_enable,
                  StateGroup::CullMode);
    changes.AddIf(from.front_face != to.front_face, StateGroup::FrontFace);
    changes.AddIf(from.depth_clamp != to.depth_clamp || from.clip_depth != to.clip_depth ||
                      from.clamp_pixel_depth != to.clamp_pixel_depth,
                  StateGroup::DepthClamp);
    changes.AddIf(from.discard != to.discard, StateGroup::Discard);
    changes.AddIf(from.primitive_restart != to.primitive_restart, StateGroup::PrimitiveRestart);
    changes.AddIf(from.restart_index != to.restart_index, StateGroup::RestartIndex);
    changes.AddIf(from.count_samples != to.count_samples, StateGroup::SampleCounter);
    changes.AddIf(from.coverage_modulation != to.coverage_modulation,
                  StateGroup::CoverageModulation);
    changes.AddIf(Differ(from.point_size, to.point_size) ||
                      from.polygon_mode != to.polygon_mode ||
                      from.smooth_lines != to.smooth_lines ||
                      from.provoking_vertex_last != to.provoking_vertex_last ||
                      from.conservative != to.conservative ||
                      from.negative_one_to_one != to.negative_one_to_one ||
                      from.lower_left_origin != to.lower_left_origin ||
                      from.samples != to.samples || from.resolve_color != to.resolve_color ||
                      from.alpha_to_coverage != to.alpha_to_coverage ||
                      from.alpha_to_coverage_dither != to.alpha_to_coverage_dither ||
                      from.alpha_to_one != to.alpha_to_one ||
                      from.tess_primitive != to.tess_primitive ||
                      from.tess_spacing != to.tess_spacing ||
                      from.tess_clockwise != to.tess_clockwise ||
                      from.patch_vertices != to.patch_vertices,
                  StateGroup::RasterPipeline);
    return changes;
}

StateChanges ChangesBetween(const DepthStencilBlock& from, const DepthStencilBlock& to) {
    StateChanges changes{};
    const auto compare_face = [&changes](const DepthStencilBlock::Face& old_face,
                                         const DepthStencilBlock::Face& face) {
        changes.AddIf(old_face.reference != face.reference ||
                          old_face.write_mask != face.write_mask ||
                          old_face.compare_mask != face.compare_mask,
                      StateGroup::StencilValues);
        changes.AddIf(old_face.fail != face.fail || old_face.depth_fail != face.depth_fail ||
                          old_face.pass != face.pass || old_face.compare != face.compare,
                      StateGroup::StencilOps);
    };
    compare_face(from.front, to.front);
    compare_face(from.back, to.back);
    changes.AddIf(from.stencil_test != to.stencil_test, StateGroup::StencilTest);
    changes.AddIf(Differ(from.min_bounds, to.min_bounds) || Differ(from.max_bounds, to.max_bounds),
                  StateGroup::DepthBounds);
    changes.AddIf(from.bounds_test != to.bounds_test, StateGroup::DepthBoundsTest);
    changes.AddIf(from.depth_compare != to.depth_compare, StateGroup::DepthCompare);
    changes.AddIf(from.depth_test != to.depth_test, StateGroup::DepthTest);
    changes.AddIf(from.depth_write != to.depth_write, StateGroup::DepthWrite);
    changes.AddIf(from.early_tests != to.early_tests, StateGroup::EarlyTests);
    return changes;
}

StateChanges ChangesBetween(const BlendBlock& from, const BlendBlock& to) {
    StateChanges changes{};
    for (std::size_t i = 0; i < from.targets.size(); ++i) {
        const BlendBlock::Target& old_target = from.targets[i];
        const BlendBlock::Target& target = to.targets[i];
        changes.AddIf(old_target.write_mask != target.write_mask, StateGroup::ColorMasks);
        changes.AddIf(old_target.enable != target.enable, StateGroup::BlendEnables);
        changes.AddIf(old_target.color_op != target.color_op ||
                          old_target.src_color != target.src_color ||
                          old_target.dst_color != target.dst_color ||
                          old_target.alpha_op != target.alpha_op ||
                          old_target.src_alpha != target.src_alpha ||
                          old_target.dst_alpha != target.dst_alpha,
                      StateGroup::BlendEquations);
    }
    changes.AddIf(Differ(from.constants, to.constants), StateGroup::BlendConstants);
    changes.AddIf(Differ(from.alpha_reference, to.alpha_reference) ||
                      from.alpha_compare != to.alpha_compare,
                  StateGroup::AlphaTest);
    changes.AddIf(from.logic_op != to.logic_op, StateGroup::LogicOp);
    changes.AddIf(from.logic_op_enable != to.logic_op_enable, StateGroup::LogicOpEnable);
    return changes;
}

StateChanges ChangesBetween(const VertexInputBlock& from, const VertexInputBlock& to) {
    StateChanges changes{};
    changes.AddIf(Differ(from, to), StateGroup::VertexInput);
    for (std::size_t i = 0; i < VertexInputBlock::Count; ++i) {
        changes.AddIf(KindOfNumber(from.attributes[i].numeric) !=
                          KindOfNumber(to.attributes[i].numeric),
                      StateGroup::VertexNumbers);
    }
    return changes;
}

StateChanges ChangesBetween(const ResourceTablesBlock& from, const ResourceTablesBlock& to) {
    StateChanges changes{};
    changes.AddIf(Differ(from, to), StateGroup::ResourceTables);
    return changes;
}

StateChanges ChangesBetween(const TransformFeedbackBlock& from, const TransformFeedbackBlock& to) {
    StateChanges changes{};
    changes.AddIf(from.enable != to.enable || Differ(from.outputs, to.outputs),
                  StateGroup::CaptureLayout);
    for (std::size_t i = 0; i < TransformFeedbackBlock::Count; ++i) {
        const TransformFeedbackBlock::Buffer& old_buffer = from.buffers[i];
        const TransformFeedbackBlock::Buffer& buffer = to.buffers[i];
        changes.AddIf(old_buffer.address != buffer.address || old_buffer.size != buffer.size ||
                          old_buffer.enable != buffer.enable,
                      StateGroup::CaptureBuffers);
        changes.AddIf(old_buffer.stride != buffer.stride || old_buffer.stream != buffer.stream ||
                          old_buffer.output_count != buffer.output_count,
                      StateGroup::CaptureLayout);
    }
    return changes;
}

} // namespace VideoCommon::IR
