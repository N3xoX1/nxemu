// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "module_common/log.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "yuzu_shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/modifiers.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"

namespace Shader::Backend::SPIRV {
namespace {
template <class Func>
struct FuncTraits {};

template <class ReturnType_, class... Args>
struct FuncTraits<ReturnType_ (*)(Args...)> {
    using ReturnType = ReturnType_;

    static constexpr size_t NUM_ARGS = sizeof...(Args);

    template <size_t I>
    using ArgType = std::tuple_element_t<I, std::tuple<Args...>>;
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4702) // Ignore unreachable code warning
#endif

template <auto func, typename... Args>
void SetDefinition(EmitContext& ctx, IR::Inst* inst, Args... args) {
    inst->SetDefinition<Id>(func(ctx, std::forward<Args>(args)...));
}

#ifdef _MSC_VER
#pragma warning(pop)
#endif

template <typename ArgType>
ArgType Arg(EmitContext& ctx, const IR::Value& arg) {
    if constexpr (std::is_same_v<ArgType, Id>) {
        return ctx.Def(arg);
    } else if constexpr (std::is_same_v<ArgType, const IR::Value&>) {
        return arg;
    } else if constexpr (std::is_same_v<ArgType, uint32_t>) {
        return arg.U32();
    } else if constexpr (std::is_same_v<ArgType, IR::Attribute>) {
        return arg.Attribute();
    } else if constexpr (std::is_same_v<ArgType, IR::Patch>) {
        return arg.Patch();
    } else if constexpr (std::is_same_v<ArgType, IR::Reg>) {
        return arg.Reg();
    }
}

template <auto func, bool is_first_arg_inst, size_t... I>
void Invoke(EmitContext& ctx, IR::Inst* inst, std::index_sequence<I...>) {
    using Traits = FuncTraits<decltype(func)>;
    if constexpr (std::is_same_v<typename Traits::ReturnType, Id>) {
        if constexpr (is_first_arg_inst) {
            SetDefinition<func>(
                ctx, inst, inst,
                Arg<typename Traits::template ArgType<I + 2>>(ctx, inst->Arg(I))...);
        } else {
            SetDefinition<func>(
                ctx, inst, Arg<typename Traits::template ArgType<I + 1>>(ctx, inst->Arg(I))...);
        }
    } else {
        if constexpr (is_first_arg_inst) {
            func(ctx, inst, Arg<typename Traits::template ArgType<I + 2>>(ctx, inst->Arg(I))...);
        } else {
            func(ctx, Arg<typename Traits::template ArgType<I + 1>>(ctx, inst->Arg(I))...);
        }
    }
}

template <auto func>
void Invoke(EmitContext& ctx, IR::Inst* inst) {
    using Traits = FuncTraits<decltype(func)>;
    static_assert(Traits::NUM_ARGS >= 1, "Insufficient arguments");
    if constexpr (Traits::NUM_ARGS == 1) {
        Invoke<func, false>(ctx, inst, std::make_index_sequence<0>{});
    } else {
        using FirstArgType = typename Traits::template ArgType<1>;
        static constexpr bool is_first_arg_inst = std::is_same_v<FirstArgType, IR::Inst*>;
        using Indices = std::make_index_sequence<Traits::NUM_ARGS - (is_first_arg_inst ? 2 : 1)>;
        Invoke<func, is_first_arg_inst>(ctx, inst, Indices{});
    }
}

/// Bytes a storage buffer instruction writes, or zero when it writes none
uint32_t StorageWriteSize(IR::Opcode opcode) {
    const std::string_view name{IR::NameOf(opcode)};
    if (!name.starts_with("WriteStorage") && !name.starts_with("StorageAtomic")) {
        return 0;
    }
    if (name.ends_with("128")) {
        return 16;
    }
    if (name.ends_with("64") || name.ends_with("32x2")) {
        return 8;
    }
    if (name.ends_with("U16") || name.ends_with("S16")) {
        return 2;
    }
    if (name.ends_with("U8") || name.ends_with("S8")) {
        return 1;
    }
    return 4;
}

bool IsImageWrite(IR::Opcode opcode) {
    const std::string_view name{IR::NameOf(opcode)};
    return name.starts_with("ImageWrite") || name.starts_with("ImageAtomic");
}

/// Stores whose destination is not a written storage or image buffer of the shader
bool IsUntrackedWrite(IR::Opcode opcode) {
    const std::string_view name{IR::NameOf(opcode)};
    return name.starts_with("WriteGlobal") || name.starts_with("GlobalAtomic") ||
           name.starts_with("BindlessImageWrite") || name.starts_with("BindlessImageAtomic") ||
           name.starts_with("BoundImageWrite") || name.starts_with("BoundImageAtomic");
}

/// Slots of written buffers in descriptor order, or zero when a store cannot be attributed
uint32_t WriteTrackingSlots(const Profile& profile, const IR::Program& program) {
    const Info& info{program.info};
    if (!profile.track_storage_writes || program.stage != Stage::Compute) {
        return 0;
    }
    // One slot per written descriptor: the host binds the elements of an array one by one
    uint32_t slots{};
    for (const StorageBufferDescriptor& desc : info.storage_buffers_descriptors) {
        if (desc.is_written && desc.count != 1) {
            return 0;
        }
        slots += desc.is_written ? 1U : 0U;
    }
    for (const ImageBufferDescriptor& desc : info.image_buffer_descriptors) {
        if (desc.is_written && desc.count != 1) {
            return 0;
        }
        slots += desc.is_written ? 1U : 0U;
    }
    if (slots == 0 || slots > MAX_WRITE_TRACK_SLOTS) {
        return 0;
    }
    for (IR::Block* const block : program.post_order_blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            const IR::Opcode opcode{inst.GetOpcode()};
            if (IsUntrackedWrite(opcode)) {
                return 0;
            }
            if (StorageWriteSize(opcode) != 0) {
                const IR::Value binding{inst.Arg(0)};
                if (!binding.IsImmediate() ||
                    binding.U32() >= info.storage_buffers_descriptors.size() ||
                    !info.storage_buffers_descriptors[binding.U32()].is_written) {
                    return 0;
                }
            } else if (IsImageWrite(opcode)) {
                const IR::TextureInstInfo flags{inst.Flags<IR::TextureInstInfo>()};
                if (flags.type == TextureType::Buffer &&
                    (flags.descriptor_index >= info.image_buffer_descriptors.size() ||
                     !info.image_buffer_descriptors[flags.descriptor_index].is_written)) {
                    return 0;
                }
            }
        }
    }
    return slots;
}

void TrackWrite(EmitContext& ctx, IR::Inst* inst) {
    const IR::Opcode opcode{inst->GetOpcode()};
    if (const uint32_t size{StorageWriteSize(opcode)}; size != 0) {
        const uint32_t slot{ctx.ssbo_write_slots[inst->Arg(0).U32()]};
        ctx.OpFunctionCall(ctx.void_id, ctx.track_write_func, ctx.Const(slot),
                           ctx.Def(inst->Arg(1)), ctx.Const(size));
    } else if (IsImageWrite(opcode)) {
        const IR::TextureInstInfo flags{inst->Flags<IR::TextureInstInfo>()};
        if (flags.type != TextureType::Buffer) {
            return;
        }
        // Texel coordinates, relative to the range the guest bound
        const uint32_t slot{ctx.image_buffer_write_slots[flags.descriptor_index]};
        ctx.OpFunctionCall(ctx.void_id, ctx.track_write_func, ctx.Const(slot),
                           ctx.Def(inst->Arg(1)), ctx.Const(1U));
    }
}

void EmitInst(EmitContext& ctx, IR::Inst* inst) try {
    if (Sirit::ValidId(ctx.track_write_func)) {
        TrackWrite(ctx, inst);
    }
    switch (inst->GetOpcode()) {
#define OPCODE(name, result_type, ...)                                                             \
    case IR::Opcode::name:                                                                         \
        return Invoke<&Emit##name>(ctx, inst);
#include "yuzu_shader_recompiler/frontend/ir/opcodes.inc"
#undef OPCODE
    }
    throw LogicError("Invalid opcode {}", inst->GetOpcode());
} catch (Exception& exception) {
    exception.Prepend(fmt::format("SPIR-V opcode {}: ", inst->GetOpcode()));
    throw;
}

Id TypeId(const EmitContext& ctx, IR::Type type) {
    Id id{};
    switch (type) {
    case IR::Type::U1:
        id = ctx.U1;
        break;
    case IR::Type::U8:
        id = ctx.U8;
        break;
    case IR::Type::U16:
        id = ctx.U16;
        break;
    case IR::Type::U32:
        id = ctx.U32[1];
        break;
    case IR::Type::U64:
        id = ctx.U64;
        break;
    case IR::Type::F16:
        id = ctx.F16[1];
        break;
    case IR::Type::F32:
        id = ctx.F32[1];
        break;
    case IR::Type::F64:
        id = ctx.F64[1];
        break;
    case IR::Type::U32x2:
        id = ctx.U32[2];
        break;
    case IR::Type::U32x3:
        id = ctx.U32[3];
        break;
    case IR::Type::U32x4:
        id = ctx.U32[4];
        break;
    case IR::Type::F16x2:
        id = ctx.F16[2];
        break;
    case IR::Type::F16x3:
        id = ctx.F16[3];
        break;
    case IR::Type::F16x4:
        id = ctx.F16[4];
        break;
    case IR::Type::F32x2:
        id = ctx.F32[2];
        break;
    case IR::Type::F32x3:
        id = ctx.F32[3];
        break;
    case IR::Type::F32x4:
        id = ctx.F32[4];
        break;
    case IR::Type::F64x2:
        id = ctx.F64[2];
        break;
    case IR::Type::F64x3:
        id = ctx.F64[3];
        break;
    case IR::Type::F64x4:
        id = ctx.F64[4];
        break;
    default:
        throw NotImplementedException("Phi node type {}", type);
    }
    // Int8/16/64 and floating-point capabilities are conditional. An absent
    // SPIR-V type id must not silently emit a malformed OpPhi instruction.
    if (!Sirit::ValidId(id)) {
        throw NotImplementedException("Phi node type {} is unavailable on this device", type);
    }
    return id;
}

void Traverse(EmitContext& ctx, IR::Program& program) {
    IR::Block* current_block{};
    for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
        switch (node.type) {
        case IR::AbstractSyntaxNode::Type::Block: {
            const Id label{node.data.block->Definition<Id>()};
            if (current_block) {
                ctx.OpBranch(label);
            }
            current_block = node.data.block;
            ctx.AddLabel(label);
            for (IR::Inst& inst : node.data.block->Instructions()) {
                EmitInst(ctx, &inst);
            }
            break;
        }
        case IR::AbstractSyntaxNode::Type::If: {
            const Id if_label{node.data.if_node.body->Definition<Id>()};
            const Id endif_label{node.data.if_node.merge->Definition<Id>()};
            ctx.OpSelectionMerge(endif_label, spv::SelectionControlMask::MaskNone);
            ctx.OpBranchConditional(ctx.Def(node.data.if_node.cond), if_label, endif_label);
            break;
        }
        case IR::AbstractSyntaxNode::Type::Loop: {
            const Id body_label{node.data.loop.body->Definition<Id>()};
            const Id continue_label{node.data.loop.continue_block->Definition<Id>()};
            const Id endloop_label{node.data.loop.merge->Definition<Id>()};

            ctx.OpLoopMerge(endloop_label, continue_label, spv::LoopControlMask::MaskNone);
            ctx.OpBranch(body_label);
            break;
        }
        case IR::AbstractSyntaxNode::Type::Break: {
            const Id break_label{node.data.break_node.merge->Definition<Id>()};
            const Id skip_label{node.data.break_node.skip->Definition<Id>()};
            ctx.OpBranchConditional(ctx.Def(node.data.break_node.cond), break_label, skip_label);
            break;
        }
        case IR::AbstractSyntaxNode::Type::EndIf:
            if (current_block) {
                ctx.OpBranch(node.data.end_if.merge->Definition<Id>());
            }
            break;
        case IR::AbstractSyntaxNode::Type::Repeat: {
            Id cond{ctx.Def(node.data.repeat.cond)};
            if (!videoSettings.disable_shader_loop_safety_checks) {
                const Id pointer_type{ctx.TypePointer(spv::StorageClass::Private, ctx.U32[1])};
                const Id safety_counter{ctx.AddGlobalVariable(
                    pointer_type, spv::StorageClass::Private, ctx.Const(0x2000u))};
                const Id old_counter{ctx.OpLoad(ctx.U32[1], safety_counter)};
                const Id new_counter{ctx.OpISub(ctx.U32[1], old_counter, ctx.Const(1u))};
                ctx.OpStore(safety_counter, new_counter);

                const Id safety_cond{
                    ctx.OpSGreaterThanEqual(ctx.U1, new_counter, ctx.u32_zero_value)};
                cond = ctx.OpLogicalAnd(ctx.U1, cond, safety_cond);
            }
            const Id loop_header_label{node.data.repeat.loop_header->Definition<Id>()};
            const Id merge_label{node.data.repeat.merge->Definition<Id>()};
            ctx.OpBranchConditional(cond, loop_header_label, merge_label);
            break;
        }
        case IR::AbstractSyntaxNode::Type::Return:
            ctx.OpReturn();
            break;
        case IR::AbstractSyntaxNode::Type::Unreachable:
            ctx.OpUnreachable();
            break;
        }
        if (node.type != IR::AbstractSyntaxNode::Type::Block) {
            current_block = nullptr;
        }
    }
}

Id DefineMain(EmitContext& ctx, IR::Program& program) {
    const Id void_function{ctx.TypeFunction(ctx.void_id)};
    const Id main{ctx.OpFunction(ctx.void_id, spv::FunctionControlMask::MaskNone, void_function)};
    for (IR::Block* const block : program.blocks) {
        block->SetDefinition(ctx.OpLabel());
    }
    Traverse(ctx, program);
    ctx.OpFunctionEnd();
    return main;
}

spv::ExecutionMode ExecutionMode(TessPrimitive primitive) {
    switch (primitive) {
    case TessPrimitive::Isolines:
        return spv::ExecutionMode::Isolines;
    case TessPrimitive::Triangles:
        return spv::ExecutionMode::Triangles;
    case TessPrimitive::Quads:
        return spv::ExecutionMode::Quads;
    }
    throw InvalidArgument("Tessellation primitive {}", primitive);
}

spv::ExecutionMode ExecutionMode(TessSpacing spacing) {
    switch (spacing) {
    case TessSpacing::Equal:
        return spv::ExecutionMode::SpacingEqual;
    case TessSpacing::FractionalOdd:
        return spv::ExecutionMode::SpacingFractionalOdd;
    case TessSpacing::FractionalEven:
        return spv::ExecutionMode::SpacingFractionalEven;
    }
    throw InvalidArgument("Tessellation spacing {}", spacing);
}

void DefineEntryPoint(const IR::Program& program, EmitContext& ctx, Id main) {
    const std::span<const Id> interfaces{ctx.Interfaces()};
    spv::ExecutionModel execution_model{};
    switch (program.stage) {
    case Stage::Compute: {
        const std::array<uint32_t, 3> workgroup_size{program.workgroup_size};
        execution_model = spv::ExecutionModel::GLCompute;
        ctx.AddExecutionMode(main, spv::ExecutionMode::LocalSize, workgroup_size[0],
                             workgroup_size[1], workgroup_size[2]);
        break;
    }
    case Stage::VertexB:
        execution_model = spv::ExecutionModel::Vertex;
        break;
    case Stage::TessellationControl:
        execution_model = spv::ExecutionModel::TessellationControl;
        ctx.AddCapability(spv::Capability::Tessellation);
        ctx.AddExecutionMode(main, spv::ExecutionMode::OutputVertices, program.invocations);
        break;
    case Stage::TessellationEval:
        execution_model = spv::ExecutionModel::TessellationEvaluation;
        ctx.AddCapability(spv::Capability::Tessellation);
        ctx.AddExecutionMode(main, ExecutionMode(ctx.runtime_info.tess_primitive));
        ctx.AddExecutionMode(main, ExecutionMode(ctx.runtime_info.tess_spacing));
        ctx.AddExecutionMode(main, ctx.runtime_info.tess_clockwise
                                       ? spv::ExecutionMode::VertexOrderCw
                                       : spv::ExecutionMode::VertexOrderCcw);
        break;
    case Stage::Geometry:
        execution_model = spv::ExecutionModel::Geometry;
        ctx.AddCapability(spv::Capability::Geometry);
        if (ctx.profile.support_geometry_streams) {
            ctx.AddCapability(spv::Capability::GeometryStreams);
        }
        switch (ctx.runtime_info.input_topology) {
        case InputTopology::Points:
            ctx.AddExecutionMode(main, spv::ExecutionMode::InputPoints);
            break;
        case InputTopology::Lines:
            ctx.AddExecutionMode(main, spv::ExecutionMode::InputLines);
            break;
        case InputTopology::LinesAdjacency:
            ctx.AddExecutionMode(main, spv::ExecutionMode::InputLinesAdjacency);
            break;
        case InputTopology::Triangles:
            ctx.AddExecutionMode(main, spv::ExecutionMode::Triangles);
            break;
        case InputTopology::TrianglesAdjacency:
            ctx.AddExecutionMode(main, spv::ExecutionMode::InputTrianglesAdjacency);
            break;
        }
        switch (program.output_topology) {
        case OutputTopology::PointList:
            ctx.AddExecutionMode(main, spv::ExecutionMode::OutputPoints);
            break;
        case OutputTopology::LineStrip:
            ctx.AddExecutionMode(main, spv::ExecutionMode::OutputLineStrip);
            break;
        case OutputTopology::TriangleStrip:
            ctx.AddExecutionMode(main, spv::ExecutionMode::OutputTriangleStrip);
            break;
        }
        if (program.info.stores[IR::Attribute::PointSize]) {
            ctx.AddCapability(spv::Capability::GeometryPointSize);
        }
        ctx.AddExecutionMode(main, spv::ExecutionMode::OutputVertices, program.output_vertices);
        ctx.AddExecutionMode(main, spv::ExecutionMode::Invocations, program.invocations);
        if (program.is_geometry_passthrough) {
            if (ctx.profile.support_geometry_shader_passthrough) {
                ctx.AddExtension("SPV_NV_geometry_shader_passthrough");
                ctx.AddCapability(spv::Capability::GeometryShaderPassthroughNV);
            } else {
                LOG_WARNING(Shader_SPIRV, "Geometry shader passthrough used with no support");
            }
        }
        break;
    case Stage::Fragment:
        execution_model = spv::ExecutionModel::Fragment;
        if (ctx.profile.lower_left_origin_mode) {
            ctx.AddExecutionMode(main, spv::ExecutionMode::OriginLowerLeft);
        } else {
            ctx.AddExecutionMode(main, spv::ExecutionMode::OriginUpperLeft);
        }
        if (program.info.stores_frag_depth) {
            ctx.AddExecutionMode(main, spv::ExecutionMode::DepthReplacing);
        }
        if (ctx.runtime_info.force_early_z) {
            ctx.AddExecutionMode(main, spv::ExecutionMode::EarlyFragmentTests);
        }
        break;
    default:
        throw NotImplementedException("Stage {}", program.stage);
    }
    ctx.AddEntryPoint(execution_model, main, "main", interfaces);
}

enum class Fp16DenormMode { Default, Flush, Preserve };

struct Fp16DenormPlan {
    Fp16DenormMode mode{Fp16DenormMode::Default};
    bool emulate_conversions{};
};

// Choose the fp16 denorm execution mode, and whether fp16 <-> fp32 conversions must rebuild
// denormals themselves because that mode cannot keep them.
Fp16DenormPlan PlanFp16Denorms(const Profile& profile, const Info& info) {
    Fp16DenormPlan plan{};
    const bool modes_usable{profile.support_float_controls &&
                            profile.support_separate_denorm_behavior &&
                            !profile.has_broken_fp16_float_controls};
    if (modes_usable) {
        const bool wants_preserve{info.uses_fp16_denorms_preserve ||
                                  info.uses_fp16_denorm_conversions};
        if (info.uses_fp16_denorms_flush && info.uses_fp16_denorms_preserve) {
            LOG_DEBUG(Shader_SPIRV, "Fp16 denorm flush and preserve on the same shader");
        } else if (info.uses_fp16_denorms_flush) {
            if (profile.support_fp16_denorm_flush) {
                plan.mode = Fp16DenormMode::Flush;
            }
        } else if (wants_preserve) {
            if (profile.support_fp16_denorm_preserve) {
                plan.mode = Fp16DenormMode::Preserve;
            } else if (info.uses_fp16_denorms_preserve) {
                LOG_DEBUG(Shader_SPIRV, "Fp16 denorm preserve used in shader without host support");
            }
        }
    }
    // NVIDIA cannot use fp16 float controls, but its hardware always keeps fp16 denormals.
    plan.emulate_conversions = info.uses_fp16_denorm_conversions &&
                               plan.mode != Fp16DenormMode::Preserve &&
                               !profile.has_broken_fp16_float_controls;
    return plan;
}

void SetupDenormControl(const Profile& profile, const IR::Program& program, EmitContext& ctx,
                        Id main_func) {
    const Info& info{program.info};
    if (info.uses_fp32_denorms_flush && info.uses_fp32_denorms_preserve) {
        LOG_DEBUG(Shader_SPIRV, "Fp32 denorm flush and preserve on the same shader");
    } else if (info.uses_fp32_denorms_flush) {
        if (profile.support_fp32_denorm_flush) {
            ctx.AddCapability(spv::Capability::DenormFlushToZero);
            ctx.AddExecutionMode(main_func, spv::ExecutionMode::DenormFlushToZero, 32U);
        } else {
            // Drivers will most likely flush denorms by default, no need to warn
        }
    } else if (info.uses_fp32_denorms_preserve) {
        if (profile.support_fp32_denorm_preserve) {
            ctx.AddCapability(spv::Capability::DenormPreserve);
            ctx.AddExecutionMode(main_func, spv::ExecutionMode::DenormPreserve, 32U);
        } else {
            LOG_DEBUG(Shader_SPIRV, "Fp32 denorm preserve used in shader without host support");
        }
    }
    switch (PlanFp16Denorms(profile, info).mode) {
    case Fp16DenormMode::Default:
        break;
    case Fp16DenormMode::Flush:
        ctx.AddCapability(spv::Capability::DenormFlushToZero);
        ctx.AddExecutionMode(main_func, spv::ExecutionMode::DenormFlushToZero, 16U);
        break;
    case Fp16DenormMode::Preserve:
        ctx.AddCapability(spv::Capability::DenormPreserve);
        ctx.AddExecutionMode(main_func, spv::ExecutionMode::DenormPreserve, 16U);
        break;
    }
}

void SetupSignedNanCapabilities(const Profile& profile, const IR::Program& program,
                                EmitContext& ctx, Id main_func) {
    if (profile.has_broken_fp16_float_controls && program.info.uses_fp16) {
        return;
    }
    if (program.info.uses_fp16 && profile.support_fp16_signed_zero_nan_preserve) {
        ctx.AddCapability(spv::Capability::SignedZeroInfNanPreserve);
        ctx.AddExecutionMode(main_func, spv::ExecutionMode::SignedZeroInfNanPreserve, 16U);
    }
    if (profile.support_fp32_signed_zero_nan_preserve) {
        ctx.AddCapability(spv::Capability::SignedZeroInfNanPreserve);
        ctx.AddExecutionMode(main_func, spv::ExecutionMode::SignedZeroInfNanPreserve, 32U);
    }
    if (program.info.uses_fp64 && profile.support_fp64_signed_zero_nan_preserve) {
        ctx.AddCapability(spv::Capability::SignedZeroInfNanPreserve);
        ctx.AddExecutionMode(main_func, spv::ExecutionMode::SignedZeroInfNanPreserve, 64U);
    }
}

void SetupTransformFeedbackCapabilities(EmitContext& ctx, Id main_func) {
    if (ctx.runtime_info.xfb_count == 0) {
        return;
    }
    ctx.AddCapability(spv::Capability::TransformFeedback);
    ctx.AddExecutionMode(main_func, spv::ExecutionMode::Xfb);
}

void SetupCapabilities(const Profile& profile, const Info& info, EmitContext& ctx) {
    if (ctx.uses_nonuniform_storage_image) {
        if (profile.supported_spirv < 0x00010500) {
            ctx.AddExtension("SPV_EXT_descriptor_indexing");
        }
        ctx.AddCapability(spv::Capability::ShaderNonUniform);
        ctx.AddCapability(spv::Capability::StorageImageArrayNonUniformIndexing);
    }
    if (ctx.uses_nonuniform_sampled_image) {
        if (profile.supported_spirv < 0x00010500) {
            ctx.AddExtension("SPV_EXT_descriptor_indexing");
        }
        ctx.AddCapability(spv::Capability::ShaderNonUniform);
        ctx.AddCapability(spv::Capability::SampledImageArrayNonUniformIndexing);
    }
    if (ctx.uses_runtime_descriptor_array) {
        if (profile.supported_spirv < 0x00010500) {
            ctx.AddExtension("SPV_EXT_descriptor_indexing");
        }
        ctx.AddCapability(spv::Capability::RuntimeDescriptorArray);
    }
    if (ctx.uses_nonuniform_uniform_texel_buffer) {
        if (profile.supported_spirv < 0x00010500) {
            ctx.AddExtension("SPV_EXT_descriptor_indexing");
        }
        ctx.AddCapability(spv::Capability::ShaderNonUniform);
        ctx.AddCapability(spv::Capability::UniformTexelBufferArrayNonUniformIndexing);
    }
    if (info.storage_buffer_array) {
        if (profile.supported_spirv < 0x00010500) {
            ctx.AddExtension("SPV_EXT_descriptor_indexing");
        }
        ctx.AddCapability(spv::Capability::ShaderNonUniform);
        ctx.AddCapability(spv::Capability::StorageBufferArrayNonUniformIndexing);
    }
    if (info.uses_sampled_1d) {
        ctx.AddCapability(spv::Capability::Sampled1D);
    }
    if (info.uses_sparse_residency) {
        ctx.AddCapability(spv::Capability::SparseResidency);
    }
    if (ctx.stage == Stage::Fragment && info.uses_demote_to_helper_invocation &&
        profile.support_demote_to_helper_invocation) {
        if (profile.supported_spirv < 0x00010600) {
            ctx.AddExtension("SPV_EXT_demote_to_helper_invocation");
        }
        ctx.AddCapability(spv::Capability::DemoteToHelperInvocation);
    }
    if (info.stores[IR::Attribute::ViewportIndex] && profile.support_multi_viewport) {
        ctx.AddCapability(spv::Capability::MultiViewport);
    }
    if (info.stores[IR::Attribute::ViewportMask] && profile.support_viewport_mask) {
        ctx.AddExtension("SPV_NV_viewport_array2");
        ctx.AddCapability(spv::Capability::ShaderViewportMaskNV);
    }
    if (info.stores[IR::Attribute::Layer] || info.stores[IR::Attribute::ViewportIndex]) {
        if (profile.support_viewport_index_layer_non_geometry && ctx.stage != Stage::Geometry) {
            ctx.AddExtension("SPV_EXT_shader_viewport_index_layer");
            ctx.AddCapability(spv::Capability::ShaderViewportIndexLayerEXT);
        }
    }
    if (!profile.support_vertex_instance_id &&
        (info.loads[IR::Attribute::InstanceId] || info.loads[IR::Attribute::VertexId])) {
        ctx.AddExtension("SPV_KHR_shader_draw_parameters");
        ctx.AddCapability(spv::Capability::DrawParameters);
    }
    if ((info.uses_subgroup_vote || info.uses_subgroup_invocation_id ||
         info.uses_subgroup_shuffles) &&
        profile.support_vote && !ctx.single_lane_subgroup) {
        ctx.AddCapability(spv::Capability::GroupNonUniformBallot);
        ctx.AddCapability(spv::Capability::GroupNonUniformShuffle);
        if (!profile.warp_size_potentially_larger_than_guest) {
            // vote ops are only used when not taking the long path
            ctx.AddCapability(spv::Capability::GroupNonUniformVote);
        }
    }
    if (info.uses_int64_bit_atomics && profile.support_int64_atomics) {
        ctx.AddCapability(spv::Capability::Int64Atomics);
    }
    if (info.uses_typeless_image_reads && profile.support_typeless_image_loads) {
        ctx.AddCapability(spv::Capability::StorageImageReadWithoutFormat);
    }
    if (info.uses_typeless_image_writes) {
        ctx.AddCapability(spv::Capability::StorageImageWriteWithoutFormat);
    }
    if (info.uses_image_buffers) {
        ctx.AddCapability(spv::Capability::ImageBuffer);
    }
    if (info.uses_sample_id) {
        ctx.AddCapability(spv::Capability::SampleRateShading);
    }
    if (info.uses_derivatives) {
        ctx.AddCapability(spv::Capability::DerivativeControl);
    }
    // TODO: Track this usage
    ctx.AddCapability(spv::Capability::ImageGatherExtended);
    ctx.AddCapability(spv::Capability::ImageQuery);
    ctx.AddCapability(spv::Capability::SampledBuffer);
}

/// When an if starts where another one on the same condition ended, and both leave registers the
/// guest never set undefined, gives zero to those of the second one.
void ReplaceChainedUndefs(IR::Program& program, EmitContext& ctx) {
    const auto undefined_type = [](const IR::Value& value) {
        const IR::Inst* const inst{value.TryInstRecursive()};
        const IR::Opcode op{inst ? inst->GetOpcode() : IR::Opcode::Void};
        return op == IR::Opcode::UndefU1    ? IR::Type::U1
               : op == IR::Opcode::UndefU32 ? IR::Type::U32
                                            : IR::Type::Void;
    };
    // Where the ifs that leave an undefined value end, with their condition
    std::unordered_map<const IR::Block*, uint32_t> ends;
    const IR::Block* header{};
    for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
        if (node.type == IR::AbstractSyntaxNode::Type::Block) {
            header = node.data.block;
        }
        if (node.type != IR::AbstractSyntaxNode::Type::If) {
            continue;
        }
        const uint32_t condition{ctx.Def(node.data.if_node.cond).value};
        const std::unordered_map<const IR::Block*, uint32_t>::const_iterator end{ends.find(header)};
        const bool is_chained{end != ends.end() && end->second == condition};
        bool leaves_undefined{};
        for (IR::Inst& phi : *node.data.if_node.merge) {
            if (phi.GetOpcode() != IR::Opcode::Phi) {
                break;
            }
            for (size_t arg = 0; arg < phi.NumArgs(); ++arg) {
                const IR::Type type{undefined_type(phi.Arg(arg))};
                if (type == IR::Type::Void || phi.PhiBlock(arg) != header) {
                    continue;
                }
                leaves_undefined = true;
                if (is_chained) {
                    phi.SetArg(arg, type == IR::Type::U1 ? IR::Value{false} : IR::Value{0U});
                }
            }
        }
        if (leaves_undefined) {
            ends[node.data.if_node.merge] = condition;
        }
    }
}

void PatchPhiNodes(IR::Program& program, EmitContext& ctx) {
    IR::Block::iterator inst{program.blocks.front()->begin()};
    size_t block_index{0};
    ctx.PatchDeferredPhi([&](size_t phi_arg) {
        if (phi_arg == 0) {
            if (inst != program.blocks[block_index]->end()) {
                ++inst;
            }
            // Phi nodes come first in their block, and a block can be empty
            while (inst == program.blocks[block_index]->end() ||
                   inst->GetOpcode() != IR::Opcode::Phi) {
                ++block_index;
                inst = program.blocks[block_index]->begin();
            }
        }
        const Id value{ctx.Def(inst->Arg(phi_arg))};
        if (!Sirit::ValidId(value)) {
            throw LogicError("Phi operand {} has no definition", phi_arg);
        }
        return value;
    });
}
} // Anonymous namespace

std::vector<uint32_t> EmitSPIRV(const Profile& profile, const RuntimeInfo& runtime_info,
                           IR::Program& program, Bindings& bindings) {
    program.info.write_tracking_slots = WriteTrackingSlots(profile, program);
    // The functions of the compare-exchange loops take a buffer, and an element of an array would
    // need variable pointers there
    program.info.storage_buffer_array =
        profile.index_storage_buffer_array && profile.support_int64 &&
        program.stage == Stage::Compute &&
        program.info.uses_global_memory && program.info.storage_buffers_descriptors.size() > 1 &&
        !UsesStorageCasLoops(program.info);
    EmitContext ctx{profile, runtime_info, program, bindings};
    ctx.emulate_fp16_denormals = PlanFp16Denorms(profile, program.info).emulate_conversions;
    const Id main{DefineMain(ctx, program)};
    DefineEntryPoint(program, ctx, main);
    if (profile.support_float_controls) {
        ctx.AddExtension("SPV_KHR_float_controls");
        SetupDenormControl(profile, program, ctx, main);
        SetupSignedNanCapabilities(profile, program, ctx, main);
    }
    SetupCapabilities(profile, program.info, ctx);
    SetupTransformFeedbackCapabilities(ctx, main);
    if (profile.has_broken_chained_undef) {
        ReplaceChainedUndefs(program, ctx);
    }
    PatchPhiNodes(program, ctx);
    std::vector<uint32_t> words = ctx.Assemble();
    // OpCompositeExtract and OpArrayLength have identical operand layouts for member 0.
    // Replace only our recorded result IDs, in emission order, before exposing the module.
    if (!ctx.array_lengths.empty()) {
        size_t next = 0;
        for (size_t i = 5; i < words.size(); i += words[i] >> 16) {
            if (words[i] == ((5U << 16) | static_cast<uint32_t>(spv::Op::OpCompositeExtract)) &&
                words[i + 2] == ctx.array_lengths[next].value) {
                words[i] = (5U << 16) | static_cast<uint32_t>(spv::Op::OpArrayLength);
                if (++next == ctx.array_lengths.size()) {
                    break;
                }
            }
        }
        if (next != ctx.array_lengths.size()) {
            throw LogicError("Missing storage buffer length instruction");
        }
    }
    return words;
}

Id EmitPhi(EmitContext& ctx, IR::Inst* inst) {
    const size_t num_args{inst->NumArgs()};
    boost::container::small_vector<Id, 32> blocks;
    blocks.reserve(num_args);
    for (size_t index = 0; index < num_args; ++index) {
        blocks.push_back(inst->PhiBlock(index)->Definition<Id>());
    }
    // The type of a phi instruction is stored in its flags
    const Id result_type{TypeId(ctx, inst->Flags<IR::Type>())};
    return ctx.DeferredOpPhi(result_type, std::span(blocks.data(), blocks.size()));
}

void EmitVoid(EmitContext&) {}

Id EmitIdentity(EmitContext& ctx, const IR::Value& value) {
    const Id id{ctx.Def(value)};
    if (!Sirit::ValidId(id)) {
        throw NotImplementedException("Forward identity declaration");
    }
    return id;
}

Id EmitConditionRef(EmitContext& ctx, const IR::Value& value) {
    const Id id{ctx.Def(value)};
    if (!Sirit::ValidId(id)) {
        throw NotImplementedException("Forward identity declaration");
    }
    return id;
}

void EmitReference(EmitContext&) {}

void EmitPhiMove(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

void EmitGetZeroFromOp(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

void EmitGetSignFromOp(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

void EmitGetCarryFromOp(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

void EmitGetOverflowFromOp(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

void EmitGetSparseFromOp(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

void EmitGetInBoundsFromOp(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

} // namespace Shader::Backend::SPIRV
