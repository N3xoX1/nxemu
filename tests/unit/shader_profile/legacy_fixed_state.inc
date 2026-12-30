// Frozen pre-refactor renderer Refresh body, GPL-2.0-or-later; independent test oracle.
// The numbers of the registers, by the code of released versions
enum LegacyOffset : size_t { POINT, LINE, POLYGON };
constexpr std::array LEGACY_POLYGON_OFFSET_ENABLE_LUT = {
    POINT,   // Points
    LINE,    // Lines
    LINE,    // LineLoop
    LINE,    // LineStrip
    POLYGON, // Triangles
    POLYGON, // TriangleStrip
    POLYGON, // TriangleFan
    POLYGON, // Quads
    POLYGON, // QuadStrip
    POLYGON, // Polygon
    LINE,    // LinesAdjacency
    LINE,    // LineStripAdjacency
    POLYGON, // TrianglesAdjacency
    POLYGON, // TriangleStripAdjacency
    POLYGON, // Patches
};
struct LegacyAttachment : VideoCommon::FixedPipelineState::BlendingAttachment {
void Refresh(const Maxwell& regs, size_t index) {
    const Maxwell::ColorMask& mask = regs.color_mask[regs.color_mask_common ? 0 : index];

    raw = 0;
    mask_r.Assign(mask.R);
    mask_g.Assign(mask.G);
    mask_b.Assign(mask.B);
    mask_a.Assign(mask.A);

    if (!regs.blend.enable[index]) {
        return;
    }

    const auto setup_blend = [&]<typename T>(const T& src) {
        equation_rgb.Assign(VideoCommon::RegisterNumbers::PackBlendEquation(src.color_op));
        equation_a.Assign(VideoCommon::RegisterNumbers::PackBlendEquation(src.alpha_op));
        factor_source_rgb.Assign(VideoCommon::RegisterNumbers::PackBlendFactor(src.color_source));
        factor_dest_rgb.Assign(VideoCommon::RegisterNumbers::PackBlendFactor(src.color_dest));
        factor_source_a.Assign(VideoCommon::RegisterNumbers::PackBlendFactor(src.alpha_source));
        factor_dest_a.Assign(VideoCommon::RegisterNumbers::PackBlendFactor(src.alpha_dest));
        enable.Assign(1);
    };

    if (!regs.blend_per_target_enabled) {
        setup_blend(regs.blend);
        return;
    }
    setup_blend(regs.blend_per_target[index]);
}
};
struct LegacyDynamicState : VideoCommon::FixedPipelineState::DynamicState {
void Refresh(const Maxwell& regs) {
    uint32_t packed_front_face = VideoCommon::RegisterNumbers::PackFrontFace(regs.gl_front_face);
    if (regs.window_origin.flip_y != 0) {
        // Flip front face
        packed_front_face = 1 - packed_front_face;
    }

    front.action_stencil_fail.Assign(VideoCommon::RegisterNumbers::PackStencilOp(regs.stencil_front_op.fail));
    front.action_depth_fail.Assign(VideoCommon::RegisterNumbers::PackStencilOp(regs.stencil_front_op.zfail));
    front.action_depth_pass.Assign(VideoCommon::RegisterNumbers::PackStencilOp(regs.stencil_front_op.zpass));
    front.test_func.Assign(VideoCommon::RegisterNumbers::PackComparisonOp(regs.stencil_front_op.func));
    if (regs.stencil_two_side_enable) {
        back.action_stencil_fail.Assign(VideoCommon::RegisterNumbers::PackStencilOp(regs.stencil_back_op.fail));
        back.action_depth_fail.Assign(VideoCommon::RegisterNumbers::PackStencilOp(regs.stencil_back_op.zfail));
        back.action_depth_pass.Assign(VideoCommon::RegisterNumbers::PackStencilOp(regs.stencil_back_op.zpass));
        back.test_func.Assign(VideoCommon::RegisterNumbers::PackComparisonOp(regs.stencil_back_op.func));
    } else {
        back.action_stencil_fail.Assign(front.action_stencil_fail);
        back.action_depth_fail.Assign(front.action_depth_fail);
        back.action_depth_pass.Assign(front.action_depth_pass);
        back.test_func.Assign(front.test_func);
    }
    stencil_enable.Assign(regs.stencil_enable);
    depth_write_enable.Assign(regs.depth_write_enabled);
    depth_bounds_enable.Assign(regs.depth_bounds_enable);
    depth_test_enable.Assign(regs.depth_test_enable);
    front_face.Assign(packed_front_face);
    depth_test_func.Assign(VideoCommon::RegisterNumbers::PackComparisonOp(regs.depth_test_func));
    cull_face.Assign(VideoCommon::RegisterNumbers::PackCullFace(regs.gl_cull_face));
    cull_enable.Assign(regs.gl_cull_test_enabled != 0 ? 1 : 0);
}
void Refresh2(const Maxwell& regs,
                                                VideoCommon::IR::Topology topology_,
                                                bool base_features_supported) {
    logic_op.Assign(VideoCommon::RegisterNumbers::PackLogicOp(regs.logic_op.op));

    if (base_features_supported) {
        return;
    }

    const std::array enabled_lut{
        regs.polygon_offset_point_enable,
        regs.polygon_offset_line_enable,
        regs.polygon_offset_fill_enable,
    };
    const uint32_t topology_index = static_cast<uint32_t>(topology_);

    rasterize_enable.Assign(regs.rasterize_enable != 0 ? 1 : 0);
    primitive_restart_enable.Assign(regs.primitive_restart.enabled != 0 ? 1 : 0);
    depth_bias_enable.Assign(enabled_lut[LEGACY_POLYGON_OFFSET_ENABLE_LUT[topology_index]] != 0 ? 1 : 0);
}
void Refresh3(const Maxwell& regs) {
    logic_op_enable.Assign(regs.logic_op.enable != 0 ? 1 : 0);
    depth_clamp_disabled.Assign(regs.viewport_clip_control.geometry_clip ==
                                    Maxwell::ViewportClipControl::GeometryClip::Passthrough ||
                                regs.viewport_clip_control.geometry_clip ==
                                    Maxwell::ViewportClipControl::GeometryClip::FrustumXYZ ||
                                regs.viewport_clip_control.geometry_clip ==
                                    Maxwell::ViewportClipControl::GeometryClip::FrustumZ);
}
};
struct LegacyState : VideoCommon::FixedPipelineState {
void RefreshReference(const Maxwell& regs, VideoCommon::IR::Topology topology_, VideoCommon::IR::DrawParameterSource hint, const DynamicFeatures& features, FixedPipelineState::RefreshFlags& dirty) {

    raw1 = 0;
    extended_dynamic_state.Assign(features.has_extended_dynamic_state ? 1 : 0);
    extended_dynamic_state_2.Assign(features.has_extended_dynamic_state_2 ? 1 : 0);
    extended_dynamic_state_2_extra.Assign(features.has_extended_dynamic_state_2_extra ? 1 : 0);
    extended_dynamic_state_3_blend.Assign(features.has_extended_dynamic_state_3_blend ? 1 : 0);
    extended_dynamic_state_3_enables.Assign(features.has_extended_dynamic_state_3_enables ? 1 : 0);
    dynamic_vertex_input.Assign(features.has_dynamic_vertex_input ? 1 : 0);
    xfb_enabled.Assign(regs.transform_feedback_enabled != 0);
    ndc_minus_one_to_one.Assign(regs.depth_mode == Maxwell::DepthMode::MinusOneToOne ? 1 : 0);
    polygon_mode.Assign(VideoCommon::RegisterNumbers::PackPolygonMode(regs.polygon_mode_front));
    tessellation_primitive.Assign(static_cast<uint32_t>(regs.tessellation.params.domain_type.Value()));
    tessellation_spacing.Assign(static_cast<uint32_t>(regs.tessellation.params.spacing.Value()));
    tessellation_clockwise.Assign(regs.tessellation.params.output_primitives.Value() ==
                                  Maxwell::Tessellation::OutputPrimitives::Triangles_CW);
    patch_control_points_minus_one.Assign(regs.patch_vertices - 1);
    SetTopology(topology_);
    msaa_mode.Assign(regs.anti_alias_samples_mode);

    const bool cached_dual_source_blend = dual_source_blend != 0;
    raw2 = 0;
    dual_source_blend.Assign(cached_dual_source_blend);
    vertex_stride_workaround.Assign(features.has_vertex_stride_workaround &&
                                    !features.has_dynamic_vertex_input ? 1 : 0);

    const auto test_func =
        regs.alpha_test_enabled != 0 ? regs.alpha_test_func : Maxwell::ComparisonOp::Always_GL;
    alpha_test_func.Assign(VideoCommon::RegisterNumbers::PackComparisonOp(test_func));
    early_z.Assign(regs.mandated_early_z != 0 ? 1 : 0);
    depth_enabled.Assign(regs.zeta_enable != 0 ? 1 : 0);
    depth_format.Assign(static_cast<uint32_t>(regs.zeta.format));
    y_negate.Assign(regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft ? 1 : 0);
    provoking_vertex_last.Assign(regs.provoking_vertex == Maxwell::ProvokingVertex::Last ? 1 : 0);
    conservative_raster_enable.Assign(regs.conservative_raster_enable != 0 ? 1 : 0);
    smooth_lines.Assign(regs.line_anti_alias_enable != 0 ? 1 : 0);
    alpha_to_coverage_enabled.Assign(regs.anti_alias_alpha_control.alpha_to_coverage != 0 ? 1 : 0);
    alpha_to_one_enabled.Assign(regs.anti_alias_alpha_control.alpha_to_one != 0 ? 1 : 0);
    app_stage.Assign(hint);

    bool color_formats_changed = false;
    for (size_t i = 0; i < regs.rt.size(); ++i) {
        const uint8_t format = static_cast<uint8_t>(regs.rt[i].format);
        color_formats_changed |= color_formats[i] != format;
        color_formats[i] = format;
    }
    if (extended_dynamic_state_3_blend && color_formats_changed) {
        // The dynamic blend enable depends on the render target formats.
        dirty.blending = true;
        dirty.blend_enable = true;
    }
    alpha_test_ref = Common::BitCast<uint32_t>(regs.alpha_test_ref);
    point_size = Common::BitCast<uint32_t>(regs.point_size);

    if (dirty.vertex_input) {
        if (features.has_dynamic_vertex_input) {
            // Dirty flag will be reset by the command buffer update
            static constexpr std::array LUT{
                0u, // Invalid
                1u, // SignedNorm
                1u, // UnsignedNorm
                2u, // SignedInt
                3u, // UnsignedInt
                1u, // UnsignedScaled
                1u, // SignedScaled
                1u, // Float
            };
            const auto& attrs = regs.vertex_attrib_format;
            attribute_types = 0;
            for (size_t i = 0; i < Maxwell::NumVertexAttributes; ++i) {
                const uint32_t mask = attrs[i].constant != 0 ? 0 : 3;
                const uint32_t type = LUT[static_cast<size_t>(attrs[i].type.Value())];
                attribute_types |= static_cast<uint64_t>(type & mask) << (i * 2);
            }
        } else {
            dirty.vertex_input = false;
            uint32_t read_streams = 0;
            for (size_t index = 0; index < Maxwell::NumVertexAttributes; ++index) {
                const auto& input = regs.vertex_attrib_format[index];
                auto& attribute = attributes[index];
                attribute.raw = 0;
                attribute.enabled.Assign(input.constant ? 0 : 1);
                attribute.buffer.Assign(input.buffer);
                attribute.offset.Assign(input.offset);
                attribute.type.Assign(static_cast<uint32_t>(input.type.Value()));
                attribute.size.Assign(static_cast<uint32_t>(input.size.Value()));
                if (!input.constant) {
                    read_streams |= 1U << input.buffer;
                }
            }
            // The step rate of a stream no attribute reads does not change the draw, so it is
            // left out of the key instead of building another pipeline for it.
            enabled_divisors = 0;
            for (size_t index = 0; index < Maxwell::NumVertexArrays; ++index) {
                const bool is_enabled = ((read_streams >> index) & 1) != 0 &&
                                        regs.vertex_stream_instances.IsInstancingEnabled(index);
                binding_divisors[index] = is_enabled ? regs.vertex_streams[index].frequency : 0;
                enabled_divisors |= (is_enabled ? uint64_t{1} : 0) << index;
            }
        }
    }
    if (dirty.viewport_swizzles) {
        dirty.viewport_swizzles = false;
        const auto& transform = regs.viewport_transform;
        std::ranges::transform(transform, viewport_swizzles.begin(), [](const auto& viewport) {
            return static_cast<uint16_t>(viewport.swizzle.raw);
        });
    }
    dynamic_state.raw1 = 0;
    dynamic_state.raw2 = 0;
    if (!extended_dynamic_state) {
        static_cast<LegacyDynamicState&>(dynamic_state).Refresh(regs);
        std::ranges::transform(regs.vertex_streams, vertex_strides.begin(), [](const auto& array) {
            return static_cast<uint16_t>(array.stride.Value());
        });
    } else if (vertex_stride_workaround) {
        // Strides stay dynamic, but they select the vertex attribute formats. Disabled streams
        // are zeroed so their stale strides do not create redundant pipelines.
        std::ranges::transform(regs.vertex_streams, vertex_strides.begin(), [](const auto& array) {
            return static_cast<uint16_t>(array.enable != 0 ? array.stride.Value() : 0);
        });
    }
    if (!extended_dynamic_state_2_extra) {
        static_cast<LegacyDynamicState&>(dynamic_state).Refresh2(regs, topology_, extended_dynamic_state_2);
    }
    if (!extended_dynamic_state_3_blend) {
        if (dirty.blending) {
            dirty.blending = false;
            for (size_t index = 0; index < attachments.size(); ++index) {
                static_cast<LegacyAttachment&>(attachments[index]).Refresh(regs, index);
            }
        }
    }
    if (!extended_dynamic_state_3_enables) {
        static_cast<LegacyDynamicState&>(dynamic_state).Refresh3(regs);
    }
    // The shader output interface is static even when the blend equation is dynamic.
    // Only this mode belongs in the key; ordinary blend factors remain dynamic.
    if (!extended_dynamic_state_3_blend || color_formats_changed ||
        dirty.blending || dirty.blend_enable) {
        dual_source_blend.Assign(VideoCommon::RegisterNumbers::UsesDualSourceBlend(regs));
    }
    if (xfb_enabled) {
        for (size_t i=0;i<xfb_state.layouts.size();++i) { const Tegra::Engines::Maxwell3D::Regs::TransformFeedback::Control& c=regs.transform_feedback.controls[i]; xfb_state.layouts[i]={c.stream,c.varying_count,c.stride}; } static_assert(sizeof(xfb_state.varyings)==sizeof(regs.stream_out_layout)); std::memcpy(&xfb_state.varyings,&regs.stream_out_layout,sizeof(xfb_state.varyings));
    }
}

};
