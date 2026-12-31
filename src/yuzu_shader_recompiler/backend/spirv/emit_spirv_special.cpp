// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "yuzu_shader_recompiler/alpha_to_coverage_dither.h"
#include "yuzu_shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "yuzu_common/logging/log.h"

namespace Shader::Backend::SPIRV {
namespace {
void ConvertDepthMode(EmitContext& ctx) {
    const Id type{ctx.F32[1]};
    const Id position{ctx.OpLoad(ctx.F32[4], ctx.output_position)};
    const Id z{ctx.OpCompositeExtract(type, position, 2u)};
    const Id w{ctx.OpCompositeExtract(type, position, 3u)};
    const Id screen_depth{ctx.OpFMul(type, ctx.OpFAdd(type, z, w), ctx.Constant(type, 0.5f))};
    const Id vector{ctx.OpCompositeInsert(ctx.F32[4], screen_depth, position, 2u)};
    ctx.OpStore(ctx.output_position, vector);
}

void SetFixedPipelinePointSize(EmitContext& ctx) {
    if (ctx.runtime_info.fixed_state_point_size) {
        const float point_size{*ctx.runtime_info.fixed_state_point_size};
        ctx.OpStore(ctx.output_point_size, ctx.Const(point_size));
    }
}

Id DefaultVarying(EmitContext& ctx, uint32_t num_components, uint32_t element, Id zero, Id one,
                  Id default_vector) {
    switch (num_components) {
    case 1:
        return element == 3 ? one : zero;
    case 2:
        return ctx.ConstantComposite(ctx.F32[2], zero, element + 1 == 3 ? one : zero);
    case 3:
        return ctx.ConstantComposite(ctx.F32[3], zero, zero, element + 2 == 3 ? one : zero);
    case 4:
        return default_vector;
    }
    throw InvalidArgument("Bad element");
}

Id ComparisonFunction(EmitContext& ctx, CompareFunction comparison, Id operand_1, Id operand_2) {
    switch (comparison) {
    case CompareFunction::Never:
        return ctx.false_value;
    case CompareFunction::Less:
        return ctx.OpFOrdLessThan(ctx.U1, operand_1, operand_2);
    case CompareFunction::Equal:
        return ctx.OpFOrdEqual(ctx.U1, operand_1, operand_2);
    case CompareFunction::LessThanEqual:
        return ctx.OpFOrdLessThanEqual(ctx.U1, operand_1, operand_2);
    case CompareFunction::Greater:
        return ctx.OpFOrdGreaterThan(ctx.U1, operand_1, operand_2);
    case CompareFunction::NotEqual:
        return ctx.OpFOrdNotEqual(ctx.U1, operand_1, operand_2);
    case CompareFunction::GreaterThanEqual:
        return ctx.OpFOrdGreaterThanEqual(ctx.U1, operand_1, operand_2);
    case CompareFunction::Always:
        return ctx.true_value;
    }
    throw InvalidArgument("Comparison function {}", comparison);
}

void AlphaTest(EmitContext& ctx) {
    if (!ctx.runtime_info.alpha_test_func) {
        return;
    }
    const CompareFunction comparison{*ctx.runtime_info.alpha_test_func};
    if (comparison == CompareFunction::Always) {
        return;
    }
    if (!Sirit::ValidId(ctx.frag_color[0])) {
        return;
    }
    // The alpha test does not apply to integer color outputs.
    const AttributeType output_type{ctx.runtime_info.color_output_types[0]};
    if (output_type == AttributeType::SignedInt || output_type == AttributeType::UnsignedInt) {
        return;
    }

    const Id type{ctx.F32[1]};
    const Id rt0_color{ctx.OpLoad(ctx.F32[4], ctx.frag_color[0])};
    const Id alpha{ctx.OpCompositeExtract(type, rt0_color, 3u)};

    const Id true_label{ctx.OpLabel()};
    const Id discard_label{ctx.OpLabel()};
    const Id alpha_reference{ctx.Const(ctx.runtime_info.alpha_test_reference)};
    const Id condition{ComparisonFunction(ctx, comparison, alpha, alpha_reference)};

    ctx.OpSelectionMerge(true_label, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(condition, true_label, discard_label);
    ctx.AddLabel(discard_label);
    ctx.OpKill();
    ctx.AddLabel(true_label);
}

void AlphaToCoverageDither(EmitContext& ctx) {
    if (!ctx.alpha_to_coverage_dither || !Sirit::ValidId(ctx.frag_color[0]) ||
        !Sirit::ValidId(ctx.input_position)) {
        return;
    }
    const AttributeType output_type{ctx.runtime_info.color_output_types[0]};
    if (output_type == AttributeType::SignedInt || output_type == AttributeType::UnsignedInt) {
        return;
    }
    const Id float_id{ctx.F32[1]};
    const Id rt0_color{ctx.OpLoad(ctx.F32[4], ctx.frag_color[0])};
    const Id raw_alpha{ctx.OpCompositeExtract(float_id, rt0_color, 3u)};
    // Raw host FragCoord stays at single-pixel granularity at every resolution scale.
    // Do not use the guest-scaled Position attributes or a temporal/jitter seed.
    const Id frag_coord{ctx.OpLoad(ctx.F32[4], ctx.input_position)};
    const Id x{ctx.OpCompositeExtract(float_id, frag_coord, 0u)};
    const Id y{ctx.OpCompositeExtract(float_id, frag_coord, 1u)};
    const Id nx{ctx.OpFMul(float_id, x, ctx.Const(IGN_X))};
    const Id ny{ctx.OpFMul(float_id, y, ctx.Const(IGN_Y))};
    const Id gradient{ctx.OpFAdd(float_id, nx, ny)};
    const Id value{ctx.OpFMul(float_id, ctx.OpFract(float_id, gradient), ctx.Const(IGN_MULTIPLIER))};
    // Keep the threshold deterministic across compiler contraction choices.
    for (const Id id : {nx, ny, gradient, value}) {
        ctx.Decorate(id, spv::Decoration::NoContraction);
    }
    const Id noise{ctx.OpFract(float_id, value)};
    const Id keep{ctx.OpFOrdGreaterThan(ctx.U1, raw_alpha, noise)};

    const Id keep_label{ctx.OpLabel()};
    const Id discard_label{ctx.OpLabel()};
    ctx.OpSelectionMerge(keep_label, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(keep, keep_label, discard_label);
    ctx.AddLabel(discard_label);
    ctx.OpKill();
    ctx.AddLabel(keep_label);
}

void CorrectUnorm8AlphaRounding(EmitContext& ctx) {
    if (!ctx.defer_frag_alpha_rounding) {
        return;
    }
    // Biasing zero alpha before the tests makes it negative, incorrectly passing
    // NotEqual-zero. Only defer RT0 alpha; all other components retain scalar write-time
    // correction. The flag requires stores_frag_alpha[0], so RGB-only shaders skip this.
    const Id pointer{ctx.OpAccessChain(ctx.output_f32, ctx.frag_color[0], ctx.Const(3u))};
    const Id alpha{ctx.OpLoad(ctx.F32[1], pointer)};
    ctx.OpStore(pointer, ctx.OpFSub(ctx.F32[1], alpha, ctx.Const(1.0f / (255.0f * 512.0f))));
}
} // Anonymous namespace

void EmitPrologue(EmitContext& ctx) {
    if (ctx.stage == Stage::Fragment && ctx.runtime_info.dual_source_blend &&
        Sirit::ValidId(ctx.frag_color[1])) {
        // Vulkan leaves the secondary blend source undefined when it is not written.
        Id type{ctx.F32[4]};
        switch (ctx.runtime_info.color_output_types[0]) {
        case AttributeType::SignedInt:
            type = ctx.S32[4];
            break;
        case AttributeType::UnsignedInt:
            type = ctx.U32[4];
            break;
        default:
            break;
        }
        ctx.OpStore(ctx.frag_color[1], ctx.ConstantNull(type));
    }
    if (ctx.stage == Stage::VertexB) {
        const Id zero{ctx.Const(0.0f)};
        const Id one{ctx.Const(1.0f)};
        const Id default_vector{ctx.ConstantComposite(ctx.F32[4], zero, zero, zero, one)};
        ctx.OpStore(ctx.output_position, default_vector);
        for (const std::array<GenericElementInfo, 4>& info : ctx.output_generics) {
            if (info[0].num_components == 0) {
                continue;
            }
            uint32_t element{0};
            while (element < 4) {
                const GenericElementInfo& element_info{info[element]};
                const uint32_t num{element_info.num_components};
                const Id value{DefaultVarying(ctx, num, element, zero, one, default_vector)};
                ctx.OpStore(element_info.id, value);
                element += num;
            }
        }
    }
    if (ctx.stage == Stage::VertexB || ctx.stage == Stage::Geometry) {
        SetFixedPipelinePointSize(ctx);
    }
    if (ctx.stage == Stage::Task || ctx.stage == Stage::Mesh) {
        EmitMeshPrologue(ctx);
    }
}

void EmitEpilogue(EmitContext& ctx) {
    if (ctx.stage == Stage::Task || ctx.stage == Stage::Mesh) {
        EmitMeshEpilogue(ctx);
        return;
    }
    if (ctx.stage == Stage::VertexB && ctx.runtime_info.convert_depth_mode &&
        !ctx.profile.support_native_ndc) {
        ConvertDepthMode(ctx);
    }
    if (ctx.stage == Stage::VertexB && ctx.runtime_info.forwarded_layer_attribute) {
        EmitForwardLayer(ctx, *ctx.runtime_info.forwarded_layer_attribute);
    }
    if (ctx.stage == Stage::Fragment) {
        AlphaTest(ctx);
        AlphaToCoverageDither(ctx);
        CorrectUnorm8AlphaRounding(ctx);
    }
}

void EmitEmitVertex(EmitContext& ctx, const IR::Value& stream) {
    if (ctx.runtime_info.convert_depth_mode && !ctx.profile.support_native_ndc) {
        ConvertDepthMode(ctx);
    }
    if (!ctx.profile.support_geometry_streams) {
        // The non-stream instructions are exactly stream 0 and need no GeometryStreams capability
        if (!stream.IsImmediate() || stream.U32() != 0) {
            throw NotImplementedException("Geometry streams");
        }
        ctx.OpEmitVertex();
    } else if (stream.IsImmediate()) {
        ctx.OpEmitStreamVertex(ctx.Def(stream));
    } else {
        LOG_WARNING(Shader_SPIRV, "Stream is not immediate");
        ctx.OpEmitStreamVertex(ctx.u32_zero_value);
    }
    // Restore fixed pipeline point size after emitting the vertex
    SetFixedPipelinePointSize(ctx);
}

void EmitEndPrimitive(EmitContext& ctx, const IR::Value& stream) {
    if (!ctx.profile.support_geometry_streams) {
        if (!stream.IsImmediate() || stream.U32() != 0) {
            throw NotImplementedException("Geometry streams");
        }
        ctx.OpEndPrimitive();
    } else if (stream.IsImmediate()) {
        ctx.OpEndStreamPrimitive(ctx.Def(stream));
    } else {
        LOG_WARNING(Shader_SPIRV, "Stream is not immediate");
        ctx.OpEndStreamPrimitive(ctx.u32_zero_value);
    }
}

} // namespace Shader::Backend::SPIRV
