// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib> // TEMP
#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <limits>
#include <numeric>
#include <span>
#include <unordered_map>
#include <vector>

#include <boost/container/static_vector.hpp>

#include <fmt/format.h>

#include <cstdint>
#include "common/div_ceil.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "yuzu_shader_recompiler/backend/spirv/spirv_emit_context.h"

namespace Shader::Backend::SPIRV {
namespace {
enum class Operation {
    Increment,
    Decrement,
    FPAdd,
    FPMin,
    FPMax,
};

Id TexelComponentType(EmitContext& ctx, TextureNumericType type) {
    switch (type) {
    case TextureNumericType::Float:
        return ctx.F32[1];
    case TextureNumericType::SignedInt:
        return ctx.S32[1];
    case TextureNumericType::UnsignedInt:
        return ctx.U32[1];
    }
    throw InvalidArgument("Invalid texture numeric type {}", static_cast<uint32_t>(type));
}

Id ImageType(EmitContext& ctx, const TextureDescriptor& desc) {
    const spv::ImageFormat format{spv::ImageFormat::Unknown};
    const Id type{TexelComponentType(ctx, desc.numeric_type)};
    const bool depth{desc.is_depth};
    const bool ms{desc.is_multisample};
    // Capabilities go with the declared type: dead code elimination can remove every sample of
    // a descriptor, which stays declared
    switch (desc.type) {
    case TextureType::Color1D:
        ctx.AddCapability(spv::Capability::Sampled1D);
        return ctx.TypeImage(type, spv::Dim::Dim1D, depth, false, false, 1, format);
    case TextureType::ColorArray1D:
        ctx.AddCapability(spv::Capability::Sampled1D);
        return ctx.TypeImage(type, spv::Dim::Dim1D, depth, true, false, 1, format);
    case TextureType::Color2D:
    case TextureType::Color2DRect:
        return ctx.TypeImage(type, spv::Dim::Dim2D, depth, false, ms, 1, format);
    case TextureType::ColorArray2D:
        return ctx.TypeImage(type, spv::Dim::Dim2D, depth, true, ms, 1, format);
    case TextureType::Color3D:
        return ctx.TypeImage(type, spv::Dim::Dim3D, depth, false, false, 1, format);
    case TextureType::ColorCube:
        return ctx.TypeImage(type, spv::Dim::Cube, depth, false, false, 1, format);
    case TextureType::ColorArrayCube:
        ctx.AddCapability(spv::Capability::SampledCubeArray);
        return ctx.TypeImage(type, spv::Dim::Cube, depth, true, false, 1, format);
    case TextureType::Buffer:
        break;
    }
    throw InvalidArgument("Invalid texture type {}", desc.type);
}

spv::ImageFormat GetImageFormat(ImageFormat format) {
    switch (format) {
    case ImageFormat::Typeless:
        return spv::ImageFormat::Unknown;
    case ImageFormat::R8_UINT:
        return spv::ImageFormat::R8ui;
    case ImageFormat::R8_SINT:
        return spv::ImageFormat::R8i;
    case ImageFormat::R16_UINT:
        return spv::ImageFormat::R16ui;
    case ImageFormat::R16_SINT:
        return spv::ImageFormat::R16i;
    case ImageFormat::R32_UINT:
        return spv::ImageFormat::R32ui;
    case ImageFormat::R32G32_UINT:
        return spv::ImageFormat::Rg32ui;
    case ImageFormat::R32G32B32A32_UINT:
        return spv::ImageFormat::Rgba32ui;
    }
    throw InvalidArgument("Invalid image format {}", format);
}

/// A declared storage format needs StorageImageExtendedFormats unless the Shader capability
/// covers it: of ours, R32ui and Rgba32ui are the only ones it covers
bool IsExtendedStorageFormat(ImageFormat format) {
    switch (format) {
    case ImageFormat::R8_UINT:
    case ImageFormat::R8_SINT:
    case ImageFormat::R16_UINT:
    case ImageFormat::R16_SINT:
    case ImageFormat::R32G32_UINT:
        return true;
    default:
        return false;
    }
}

struct StorageSampledType {
    bool is_integer;
    bool is_signed;
};

/// The sampled type of a storage image or texel buffer. A declared format fixes it to the
/// format's own type (VUID-StandaloneSpirv-Image-04965): the host binds a view in that format.
/// A typeless one follows the bound view.
StorageSampledType SampledTypeOf(ImageFormat format, bool is_integer, bool is_signed) {
    if (format == ImageFormat::Typeless) {
        return {is_integer, is_integer && is_signed};
    }
    return {true, format == ImageFormat::R8_SINT || format == ImageFormat::R16_SINT};
}

Id ImageType(EmitContext& ctx, const ImageDescriptor& desc, Id sampled_type) {
    const spv::ImageFormat format{GetImageFormat(desc.format)};
    switch (desc.type) {
    case TextureType::Color1D:
        return ctx.TypeImage(sampled_type, spv::Dim::Dim1D, false, false, false, 2, format);
    case TextureType::ColorArray1D:
        return ctx.TypeImage(sampled_type, spv::Dim::Dim1D, false, true, false, 2, format);
    case TextureType::Color2D:
        return ctx.TypeImage(sampled_type, spv::Dim::Dim2D, false, false, false, 2, format);
    case TextureType::ColorArray2D:
        return ctx.TypeImage(sampled_type, spv::Dim::Dim2D, false, true, false, 2, format);
    case TextureType::Color3D:
        return ctx.TypeImage(sampled_type, spv::Dim::Dim3D, false, false, false, 2, format);
    case TextureType::Buffer:
        throw NotImplementedException("Image buffer");
    default:
        break;
    }
    throw InvalidArgument("Invalid texture type {}", desc.type);
}

Id DefineVariable(EmitContext& ctx, Id type, std::optional<spv::BuiltIn> builtin,
                  spv::StorageClass storage_class, std::optional<Id> initializer = std::nullopt) {
    const Id pointer_type{ctx.TypePointer(storage_class, type)};
    const Id id{ctx.AddGlobalVariable(pointer_type, storage_class, initializer)};
    if (builtin) {
        ctx.Decorate(id, spv::Decoration::BuiltIn, *builtin);
    }
    return id;
}

uint32_t NumVertices(InputTopology input_topology) {
    switch (input_topology) {
    case InputTopology::Points:
        return 1;
    case InputTopology::Lines:
        return 2;
    case InputTopology::LinesAdjacency:
        return 4;
    case InputTopology::Triangles:
        return 3;
    case InputTopology::TrianglesAdjacency:
        return 6;
    }
    throw InvalidArgument("Invalid input topology {}", input_topology);
}

Id DefineInput(EmitContext& ctx, Id type, bool per_invocation,
               std::optional<spv::BuiltIn> builtin = std::nullopt) {
    switch (ctx.stage) {
    case Stage::TessellationControl:
    case Stage::TessellationEval:
        if (per_invocation) {
            type = ctx.TypeArray(type, ctx.Const(32u));
        }
        break;
    case Stage::Geometry:
        if (per_invocation) {
            const uint32_t num_vertices{NumVertices(ctx.runtime_info.input_topology)};
            type = ctx.TypeArray(type, ctx.Const(num_vertices));
        }
        break;
    default:
        break;
    }
    return DefineVariable(ctx, type, builtin, spv::StorageClass::Input);
}

Id DefineIntegerInput(EmitContext& ctx, Id type, spv::BuiltIn builtin) {
    const Id id{DefineInput(ctx, type, false, builtin)};
    // Vulkan requires Flat on integer fragment inputs (including built-ins) and forbids it on
    // other stages (VUID-StandaloneSpirv-Flat-04744 / -06202).
    if (ctx.stage == Stage::Fragment) {
        ctx.Decorate(id, spv::Decoration::Flat);
    }
    return id;
}

Id DefineOutput(EmitContext& ctx, Id type, std::optional<uint32_t> invocations,
                std::optional<spv::BuiltIn> builtin = std::nullopt,
                std::optional<Id> initializer = std::nullopt) {
    if (invocations && ctx.stage == Stage::TessellationControl) {
        type = ctx.TypeArray(type, ctx.Const(*invocations));
    }
    return DefineVariable(ctx, type, builtin, spv::StorageClass::Output, initializer);
}

void DefineGenericOutput(EmitContext& ctx, size_t index, std::optional<uint32_t> invocations) {
    static constexpr std::string_view swizzle{"xyzw"};
    const size_t base_attr_index{static_cast<size_t>(IR::Attribute::Generic0X) + index * 4};
    uint32_t element{0};
    while (element < 4) {
        const uint32_t remainder{4 - element};
        const TransformFeedbackVarying* xfb_varying{};
        const size_t xfb_varying_index{base_attr_index + element};
        if (xfb_varying_index < ctx.runtime_info.xfb_count) {
            xfb_varying = &ctx.runtime_info.xfb_varyings[xfb_varying_index];
            xfb_varying = xfb_varying->components > 0 ? xfb_varying : nullptr;
        }
        const uint32_t num_components{xfb_varying ? xfb_varying->components : remainder};

        const Id id{DefineOutput(ctx, ctx.F32[num_components], invocations)};
        ctx.Decorate(id, spv::Decoration::Location, static_cast<uint32_t>(index));
        if (element > 0) {
            ctx.Decorate(id, spv::Decoration::Component, element);
        }
        if (xfb_varying) {
            ctx.Decorate(id, spv::Decoration::XfbBuffer, xfb_varying->buffer);
            ctx.Decorate(id, spv::Decoration::XfbStride, xfb_varying->stride);
            ctx.Decorate(id, spv::Decoration::Offset, xfb_varying->offset);
        }
        if (num_components < 4 || element > 0) {
            const std::string_view subswizzle{swizzle.substr(element, num_components)};
            ctx.Name(id, fmt::format("out_attr{}_{}", index, subswizzle));
        } else {
            ctx.Name(id, fmt::format("out_attr{}", index));
        }
        const GenericElementInfo info{
            .id = id,
            .first_element = element,
            .num_components = num_components,
        };
        std::fill_n(ctx.output_generics[index].begin() + element, num_components, info);
        element += num_components;
    }
}

Id GetAttributeType(EmitContext& ctx, AttributeType type) {
    switch (type) {
    case AttributeType::Float:
        return ctx.F32[4];
    case AttributeType::SignedInt:
        return ctx.TypeVector(ctx.TypeInt(32, true), 4);
    case AttributeType::UnsignedInt:
        return ctx.U32[4];
    case AttributeType::SignedScaled:
        return ctx.profile.support_scaled_attributes ? ctx.F32[4]
                                                     : ctx.TypeVector(ctx.TypeInt(32, true), 4);
    case AttributeType::UnsignedScaled:
        return ctx.profile.support_scaled_attributes ? ctx.F32[4] : ctx.U32[4];
    case AttributeType::Disabled:
        break;
    }
    throw InvalidArgument("Invalid attribute type {}", type);
}

InputGenericInfo GetAttributeInfo(EmitContext& ctx, AttributeType type, Id id) {
    switch (type) {
    case AttributeType::Float:
        return InputGenericInfo{id, ctx.input_f32, ctx.F32[1], InputGenericLoadOp::None};
    case AttributeType::UnsignedInt:
        return InputGenericInfo{id, ctx.input_u32, ctx.U32[1], InputGenericLoadOp::Bitcast};
    case AttributeType::SignedInt:
        return InputGenericInfo{id, ctx.input_s32, ctx.TypeInt(32, true),
                                InputGenericLoadOp::Bitcast};
    case AttributeType::SignedScaled:
        return ctx.profile.support_scaled_attributes
                   ? InputGenericInfo{id, ctx.input_f32, ctx.F32[1], InputGenericLoadOp::None}
                   : InputGenericInfo{id, ctx.input_s32, ctx.TypeInt(32, true),
                                      InputGenericLoadOp::SToF};
    case AttributeType::UnsignedScaled:
        return ctx.profile.support_scaled_attributes
                   ? InputGenericInfo{id, ctx.input_f32, ctx.F32[1], InputGenericLoadOp::None}
                   : InputGenericInfo{id, ctx.input_u32, ctx.U32[1], InputGenericLoadOp::UToF};
    case AttributeType::Disabled:
        return InputGenericInfo{};
    }
    throw InvalidArgument("Invalid attribute type {}", type);
}

std::string_view StageName(Stage stage) {
    switch (stage) {
    case Stage::VertexA:
        return "vs_a";
    case Stage::VertexB:
        return "vs";
    case Stage::TessellationControl:
        return "tcs";
    case Stage::TessellationEval:
        return "tes";
    case Stage::Geometry:
        return "gs";
    case Stage::Fragment:
        return "fs";
    case Stage::Compute:
        return "cs";
    case Stage::Task:
        return "ts";
    case Stage::Mesh:
        return "ms";
    }
    throw InvalidArgument("Invalid stage {}", stage);
}

template <typename... Args>
void Name(EmitContext& ctx, Id object, std::string_view format_str, Args&&... args) {
    ctx.Name(object, fmt::format(fmt::runtime(format_str), StageName(ctx.stage),
                                 std::forward<Args>(args)...)
                         .c_str());
}

void DefineConstBuffers(EmitContext& ctx, const Info& info, Id UniformDefinitions::*member_type,
                        uint32_t binding, Id type, char type_char, uint32_t element_size) {
    const Id uniform_type{ctx.TypePointer(spv::StorageClass::Uniform, type)};
    ctx.uniform_types.*member_type = uniform_type;
    std::unordered_map<uint32_t, Id> buffer_pointer_types;

    for (const ConstantBufferDescriptor& desc : info.constant_buffer_descriptors) {
        // Metal validates the entire declared array against the backing buffer,
        // even when a draw only reads a small constant range near its end.
        // Indirect accesses already report 64 KiB; global-memory helpers also
        // need the full range because they add accesses after info collection.
        uint32_t size = 65536U;
        if (ctx.profile.disable_uniform_buffer_descriptor_aliasing && !info.uses_global_memory) {
            size = 16U;
            for (uint32_t i = 0; i < desc.count; ++i) {
                size = std::max(size, info.constant_buffer_used_sizes[desc.index + i]);
            }
        }
        const uint32_t element_count = Common::DivCeil(size, element_size);
        auto [pointer, inserted] = buffer_pointer_types.try_emplace(element_count);
        if (inserted) {
            // Several buffers can have the same declared size: name the shared type once
            const Id array_type{ctx.TypeStridedArray(type, element_count, element_size)};
            const Id struct_type{ctx.TypeBlock(array_type)};
            Name(ctx, struct_type, "{}_cbuf_block_{}{}_{}", ctx.stage, type_char,
                 element_size * CHAR_BIT, element_count);
            ctx.MemberName(struct_type, 0, "data");
            pointer->second = ctx.TypePointer(spv::StorageClass::Uniform, struct_type);
        }
        const Id struct_pointer_type = pointer->second;
        const Id id{ctx.AddGlobalVariable(struct_pointer_type, spv::StorageClass::Uniform)};
        ctx.Decorate(id, spv::Decoration::Binding, binding);
        ctx.Decorate(id, spv::Decoration::DescriptorSet, ctx.descriptor_set);
        ctx.Name(id, fmt::format("c{}", desc.index));
        for (size_t i = 0; i < desc.count; ++i) {
            ctx.cbufs[desc.index + i].*member_type = id;
        }
        binding += desc.count;
    }
}

bool IsStorageWrite(IR::Opcode opcode) {
    switch (opcode) {
    case IR::Opcode::WriteStorageU8:
    case IR::Opcode::WriteStorageS8:
    case IR::Opcode::WriteStorageU16:
    case IR::Opcode::WriteStorageS16:
    case IR::Opcode::WriteStorage32:
    case IR::Opcode::WriteStorage64:
    case IR::Opcode::WriteStorage128:
    case IR::Opcode::StorageAtomicIAdd32:
    case IR::Opcode::StorageAtomicSMin32:
    case IR::Opcode::StorageAtomicUMin32:
    case IR::Opcode::StorageAtomicSMax32:
    case IR::Opcode::StorageAtomicUMax32:
    case IR::Opcode::StorageAtomicInc32:
    case IR::Opcode::StorageAtomicDec32:
    case IR::Opcode::StorageAtomicAnd32:
    case IR::Opcode::StorageAtomicOr32:
    case IR::Opcode::StorageAtomicXor32:
    case IR::Opcode::StorageAtomicExchange32:
    case IR::Opcode::StorageAtomicCompareExchange32:
    case IR::Opcode::StorageAtomicIAdd64:
    case IR::Opcode::StorageAtomicSMin64:
    case IR::Opcode::StorageAtomicUMin64:
    case IR::Opcode::StorageAtomicSMax64:
    case IR::Opcode::StorageAtomicUMax64:
    case IR::Opcode::StorageAtomicAnd64:
    case IR::Opcode::StorageAtomicOr64:
    case IR::Opcode::StorageAtomicXor64:
    case IR::Opcode::StorageAtomicExchange64:
    case IR::Opcode::StorageAtomicCompareExchange64:
    case IR::Opcode::StorageAtomicIAdd32x2:
    case IR::Opcode::StorageAtomicSMin32x2:
    case IR::Opcode::StorageAtomicUMin32x2:
    case IR::Opcode::StorageAtomicSMax32x2:
    case IR::Opcode::StorageAtomicUMax32x2:
    case IR::Opcode::StorageAtomicAnd32x2:
    case IR::Opcode::StorageAtomicOr32x2:
    case IR::Opcode::StorageAtomicXor32x2:
    case IR::Opcode::StorageAtomicExchange32x2:
    case IR::Opcode::StorageAtomicCompareExchange32x2:
    case IR::Opcode::StorageAtomicAddF32:
    case IR::Opcode::StorageAtomicAddF16x2:
    case IR::Opcode::StorageAtomicAddF32x2:
    case IR::Opcode::StorageAtomicMinF16x2:
    case IR::Opcode::StorageAtomicMinF32x2:
    case IR::Opcode::StorageAtomicMaxF16x2:
    case IR::Opcode::StorageAtomicMaxF32x2:
        return true;
    default:
        return false;
    }
}

void DefineSsbos(EmitContext& ctx, StorageTypeDefinition& type_def,
                 Id StorageDefinitions::*member_type, const Info& info, uint32_t binding, Id type,
                 uint32_t stride) {
    const Id array_type{ctx.TypeStridedRuntimeArray(type, stride)};
    const Id struct_type{ctx.TypeBlock(array_type)};

    const Id struct_pointer{ctx.TypePointer(spv::StorageClass::StorageBuffer, struct_type)};
    type_def.array = struct_pointer;
    type_def.element = ctx.TypePointer(spv::StorageClass::StorageBuffer, type);

    uint32_t index{};
    for (const StorageBufferDescriptor& desc : info.storage_buffers_descriptors) {
        const Id id{ctx.AddGlobalVariable(struct_pointer, spv::StorageClass::StorageBuffer)};
        ctx.Decorate(id, spv::Decoration::Binding, binding);
        ctx.Decorate(id, spv::Decoration::DescriptorSet, ctx.descriptor_set);
        ctx.Name(id, fmt::format("ssbo{}", index));
        if (ctx.ssbo_read_only[index]) {
            // Lets the driver read it through its read-only caches
            ctx.Decorate(id, spv::Decoration::NonWritable);
        }
        for (size_t i = 0; i < desc.count; ++i) {
            ctx.ssbos[index + i].*member_type = id;
        }
        index += desc.count;
        binding += desc.count;
    }
}

Id CasFunction(EmitContext& ctx, Operation operation, Id value_type) {
    const Id func_type{ctx.TypeFunction(value_type, value_type, value_type)};
    const Id func{ctx.OpFunction(value_type, spv::FunctionControlMask::MaskNone, func_type)};
    const Id op_a{ctx.OpFunctionParameter(value_type)};
    const Id op_b{ctx.OpFunctionParameter(value_type)};
    ctx.AddLabel();
    Id result{};
    switch (operation) {
    case Operation::Increment: {
        const Id pred{ctx.OpUGreaterThanEqual(ctx.U1, op_a, op_b)};
        const Id incr{ctx.OpIAdd(value_type, op_a, ctx.Constant(value_type, 1))};
        result = ctx.OpSelect(value_type, pred, ctx.u32_zero_value, incr);
        break;
    }
    case Operation::Decrement: {
        const Id lhs{ctx.OpIEqual(ctx.U1, op_a, ctx.Constant(value_type, 0u))};
        const Id rhs{ctx.OpUGreaterThan(ctx.U1, op_a, op_b)};
        const Id pred{ctx.OpLogicalOr(ctx.U1, lhs, rhs)};
        const Id decr{ctx.OpISub(value_type, op_a, ctx.Constant(value_type, 1))};
        result = ctx.OpSelect(value_type, pred, op_b, decr);
        break;
    }
    case Operation::FPAdd:
        result = ctx.OpFAdd(value_type, op_a, op_b);
        break;
    case Operation::FPMin:
        result = ctx.OpFMin(value_type, op_a, op_b);
        break;
    case Operation::FPMax:
        result = ctx.OpFMax(value_type, op_a, op_b);
        break;
    default:
        break;
    }
    ctx.OpReturnValue(result);
    ctx.OpFunctionEnd();
    return func;
}

Id CasLoop(EmitContext& ctx, Operation operation, Id array_pointer, Id element_pointer,
           Id value_type, Id memory_type, spv::Scope scope) {
    const bool is_shared{scope == spv::Scope::Workgroup};
    const bool is_struct{!is_shared || ctx.profile.SupportsExplicitWorkgroupLayout()};
    const Id cas_func{CasFunction(ctx, operation, value_type)};
    const Id zero{ctx.u32_zero_value};
    const Id scope_id{ctx.Const(static_cast<uint32_t>(scope))};

    const Id loop_header{ctx.OpLabel()};
    const Id continue_block{ctx.OpLabel()};
    const Id merge_block{ctx.OpLabel()};
    const Id func_type{is_shared
                           ? ctx.TypeFunction(value_type, ctx.U32[1], value_type)
                           : ctx.TypeFunction(value_type, ctx.U32[1], value_type, array_pointer)};

    const Id func{ctx.OpFunction(value_type, spv::FunctionControlMask::MaskNone, func_type)};
    const Id index{ctx.OpFunctionParameter(ctx.U32[1])};
    const Id op_b{ctx.OpFunctionParameter(value_type)};
    const Id base{is_shared ? ctx.shared_memory_u32 : ctx.OpFunctionParameter(array_pointer)};
    ctx.AddLabel();
    ctx.OpBranch(loop_header);
    ctx.AddLabel(loop_header);

    ctx.OpLoopMerge(merge_block, continue_block, spv::LoopControlMask::MaskNone);
    ctx.OpBranch(continue_block);

    ctx.AddLabel(continue_block);
    const Id word_pointer{is_struct ? ctx.OpAccessChain(element_pointer, base, zero, index)
                                    : ctx.OpAccessChain(element_pointer, base, index)};
    if (value_type.value == ctx.F32[2].value) {
        const Id u32_value{ctx.OpAtomicLoad(ctx.U32[1], word_pointer, scope_id, zero)};
        const Id value{ctx.OpUnpackHalf2x16(ctx.F32[2], u32_value)};
        const Id new_value{ctx.OpFunctionCall(value_type, cas_func, value, op_b)};
        const Id u32_new_value{ctx.OpPackHalf2x16(ctx.U32[1], new_value)};
        const Id atomic_res{ctx.OpAtomicCompareExchange(ctx.U32[1], word_pointer, scope_id, zero,
                                                        zero, u32_new_value, u32_value)};
        const Id success{ctx.OpIEqual(ctx.U1, atomic_res, u32_value)};
        ctx.OpBranchConditional(success, merge_block, loop_header);

        ctx.AddLabel(merge_block);
        ctx.OpReturnValue(ctx.OpUnpackHalf2x16(ctx.F32[2], atomic_res));
    } else {
        const Id value{ctx.OpAtomicLoad(memory_type, word_pointer, scope_id, zero)};
        const bool matching_type{value_type.value == memory_type.value};
        const Id bitcast_value{matching_type ? value : ctx.OpBitcast(value_type, value)};
        const Id cal_res{ctx.OpFunctionCall(value_type, cas_func, bitcast_value, op_b)};
        const Id new_value{matching_type ? cal_res : ctx.OpBitcast(memory_type, cal_res)};
        const Id atomic_res{ctx.OpAtomicCompareExchange(ctx.U32[1], word_pointer, scope_id, zero,
                                                        zero, new_value, value)};
        const Id success{ctx.OpIEqual(ctx.U1, atomic_res, value)};
        ctx.OpBranchConditional(success, merge_block, loop_header);

        ctx.AddLabel(merge_block);
        ctx.OpReturnValue(ctx.OpBitcast(value_type, atomic_res));
    }
    ctx.OpFunctionEnd();
    return func;
}

template <typename Desc>
std::string NameOf(Stage stage, const Desc& desc, std::string_view prefix) {
    if (desc.count > 1) {
        return fmt::format("{}_{}{}_{:02x}x{}", StageName(stage), prefix, desc.cbuf_index,
                           desc.cbuf_offset, desc.count);
    } else {
        return fmt::format("{}_{}{}_{:02x}", StageName(stage), prefix, desc.cbuf_index,
                           desc.cbuf_offset);
    }
}

Id DescType(EmitContext& ctx, Id sampled_type, Id pointer_type, uint32_t count) {
    if (count > 1) {
        const Id array_type{ctx.TypeArray(sampled_type, ctx.Const(count))};
        return ctx.TypePointer(spv::StorageClass::UniformConstant, array_type);
    } else {
        return pointer_type;
    }
}
} // Anonymous namespace

void VectorTypes::Define(Sirit::Module& sirit_ctx, Id base_type, std::string_view name) {
    defs[0] = sirit_ctx.Name(base_type, name);

    std::array<char, 6> def_name;
    for (int i = 1; i < 4; ++i) {
        const std::string_view def_name_view(
            def_name.data(),
            fmt::format_to_n(def_name.data(), def_name.size(), "{}x{}", name, i + 1).size);
        defs[static_cast<size_t>(i)] =
            sirit_ctx.Name(sirit_ctx.TypeVector(base_type, i + 1), def_name_view);
    }
}

EmitContext::EmitContext(const Profile& profile_, const RuntimeInfo& runtime_info_,
                         IR::Program& program, Bindings& bindings)
    : Sirit::Module(profile_.supported_spirv), profile{profile_}, runtime_info{runtime_info_},
      stage{program.stage}, texture_rescaling_index{bindings.texture_scaling_index},
      image_rescaling_index{bindings.image_scaling_index} {
    descriptor_set = bindings.descriptor_set;
    // Restrict this to a dedicated counter buffer. Multiple descriptors could alias the same
    // allocation, making a read through another binding observe a partially updated value.
    if (!profile.support_int64_atomics && !program.info.uses_global_memory &&
        program.info.storage_buffers_descriptors.size() == 1 &&
        program.info.storage_buffers_descriptors.front().count == 1) {
        std::bitset<Info::MAX_SSBOS> incompatible_buffers;
        for (const IR::Block* block : program.blocks) {
            for (const IR::Inst& inst : block->Instructions()) {
                const std::string_view name = IR::NameOf(inst.GetOpcode());
                if (!name.starts_with("LoadStorage") && !name.starts_with("WriteStorage") &&
                    !name.starts_with("StorageAtomic")) {
                    continue;
                }
                const IR::Value binding = inst.Arg(0);
                if (!binding.IsImmediate()) {
                    incompatible_buffers.set();
                    break;
                }
                if ((inst.GetOpcode() != IR::Opcode::StorageAtomicIAdd64 &&
                     inst.GetOpcode() != IR::Opcode::StorageAtomicIAdd32x2) || inst.HasUses()) {
                    incompatible_buffers.set(binding.U32());
                } else {
                    atomic64_add_reduction_buffers.set(binding.U32());
                }
            }
        }
        atomic64_add_reduction_buffers &= ~incompatible_buffers;
    }
    shared_memory_16_to_12_packing = program.shared_memory_16_to_12_packing;
    single_lane_subgroup =
        (stage == Stage::Geometry && !profile.support_subgroup_in_geometry_stage) ||
        (!profile.support_subgroup_in_vertex_stages && stage != Stage::Fragment &&
         stage != Stage::Compute);
    // Buffers, textures and images share one binding range
    uint32_t& binding{bindings.unified};
    AddCapability(spv::Capability::Shader);
    DefineCommonTypes(program.info);
    DefineCommonConstants();
    DefineInterfaces(program);
    if (profile.has_slow_fragment_no_contraction && stage == Stage::Fragment &&
        Sirit::ValidId(frag_depth)) {
        std::vector<const IR::Inst*> worklist;
        for (const IR::Block* const block : program.blocks) {
            for (const IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() == IR::Opcode::SetFragDepth) {
                    worklist.push_back(&inst);
                }
            }
        }
        while (!worklist.empty()) {
            const IR::Inst* const current = worklist.back();
            worklist.pop_back();
            const size_t num_args = current->NumArgs();
            for (size_t i = 0; i < num_args; ++i) {
                const IR::Value arg = current->Arg(i);
                if (arg.IsImmediate()) {
                    continue;
                }
                const IR::Inst* const producer = arg.InstRecursive();
                if (producer != nullptr && frag_depth_ops.insert(producer).second) {
                    worklist.push_back(producer);
                }
            }
        }
    }
    DefineLocalMemory(program);
    DefineSharedMemory(program);
    DefineSharedMemoryFunctions(program);
    DefineConstantBuffers(program.info, binding);
    DefineConstantBufferIndirectFunctions(program.info);
    DefineHalfMatrixFunction(program.info);
    FindReadOnlyStorageBuffers(program);
    DefineStorageBuffers(program.info, binding);
    DefineTextureBuffers(program.info, binding);
    DefineImageBuffers(program.info, binding);
    if (bindings.bindless_textures) {
        DefineBindlessTextures(program.info, bindings.texture_scaling_index, bindings.bindless_index);
    } else {
        DefineTextures(program.info, binding, bindings.texture_scaling_index,
                       bindings.texture_table);
    }
    DefineImages(program.info, binding, bindings.image_scaling_index);
    DefineRuntimeSamplers(program.info, bindings.texture_table);
    if (program.info.runtime_image_write_mask_words != 0) {
        const spv::StorageClass storage = spv::StorageClass::StorageBuffer;
        const Id array =
            TypeStridedArray(U32[1], program.info.runtime_image_write_mask_words, 4U);
        const Id block = TypeBlock(array);
        runtime_image_write_mask = AddGlobalVariable(TypePointer(storage, block), storage);
        runtime_image_write_mask_element = TypePointer(storage, U32[1]);
        Decorate(runtime_image_write_mask, spv::Decoration::DescriptorSet, descriptor_set);
        Decorate(runtime_image_write_mask, spv::Decoration::Binding, binding++);
        Name(runtime_image_write_mask, "runtime_image_write_mask");
    }
    DefineWriteTrackingBitmap(program.info, binding);
    DefineInputAttachments(program.info, binding);
    DefineAttributeMemAccess(program.info);
    DefineWriteStorageCasLoopFunction(program);
    // The global memory functions read the pointer windows from the rescaling push constants
    DefineRescalingInput(program.info);
    DefineGlobalMemoryFunctions(program);
    DefineWriteTrackingFunction(program.info);
    DefineRenderArea(program.info);
}

EmitContext::~EmitContext() = default;

Id EmitContext::AddGlobalVariable(Id result_type, spv::StorageClass storage_class,
                                  std::optional<Id> initializer) {
    const Id id{Sirit::Module::AddGlobalVariable(result_type, storage_class, initializer)};
    if (profile.supported_spirv >= 0x00010400 || storage_class == spv::StorageClass::Input ||
        storage_class == spv::StorageClass::Output) {
        interfaces.push_back(id);
    }
    return id;
}

Id EmitContext::TypeStridedArray(Id element_type, uint32_t length, uint32_t stride) {
    return DecorateArrayStride(TypeArray(element_type, Const(length)), stride);
}

Id EmitContext::TypePlainArray(Id element_type, uint32_t length) {
    if (length > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
        throw LogicError("Array of {} elements has no signed length", length);
    }
    return TypeArray(element_type, SConst(static_cast<int32_t>(length)));
}

Id EmitContext::TypeStridedRuntimeArray(Id element_type, uint32_t stride) {
    return DecorateArrayStride(TypeRuntimeArray(element_type), stride);
}

Id EmitContext::DecorateArrayStride(Id array_type, uint32_t stride) {
    const auto [it, inserted]{array_strides.try_emplace(array_type.value, stride)};
    if (inserted) {
        Decorate(array_type, spv::Decoration::ArrayStride, stride);
    } else if (it->second != stride) {
        // One type cannot have two layouts
        throw LogicError("Array type %{} is laid out with strides {} and {}", array_type.value,
                         it->second, stride);
    }
    return array_type;
}

Id EmitContext::TypeBlock(Id member_type) {
    const Id struct_type{TypeStruct(member_type)};
    if (block_types.insert(struct_type.value).second) {
        Decorate(struct_type, spv::Decoration::Block);
        MemberDecorate(struct_type, 0U, spv::Decoration::Offset, 0U);
    }
    return struct_type;
}

Id EmitContext::Def(const IR::Value& value) {
    if (!value.IsImmediate()) {
        return value.InstRecursive()->Definition<Id>();
    }
    switch (value.Type()) {
    case IR::Type::Void:
        // Void instructions are used for optional arguments (e.g. texture offsets)
        // They are not meant to be used in the SPIR-V module
        return Id{};
    case IR::Type::U1:
        return value.U1() ? true_value : false_value;
    case IR::Type::U32:
        return Const(value.U32());
    case IR::Type::U64:
        return Constant(U64, value.U64());
    case IR::Type::F32:
        return Const(value.F32());
    case IR::Type::F64:
        return Constant(F64[1], value.F64());
    default:
        throw NotImplementedException("Immediate type {}", value.Type());
    }
}

Id EmitContext::BitOffset8(const IR::Value& offset) {
    if (offset.IsImmediate()) {
        return Const((offset.U32() % 4) * 8);
    }
    return OpBitwiseAnd(U32[1], OpShiftLeftLogical(U32[1], Def(offset), Const(3u)), Const(24u));
}

Id EmitContext::BitOffset16(const IR::Value& offset) {
    if (offset.IsImmediate()) {
        return Const(((offset.U32() / 2) % 2) * 16);
    }
    return OpBitwiseAnd(U32[1], OpShiftLeftLogical(U32[1], Def(offset), Const(3u)), Const(16u));
}

Id EmitContext::RemapSharedMemoryOffset(Id offset) {
    if (!shared_memory_16_to_12_packing) {
        return offset;
    }
    // Compact each 16-byte guest lane to the 12 bytes proven live by
    // TryPackSharedMemory16To12(). offset - (offset / 16) * 4 is injective for
    // offsets 0..11 within every source lane.
    const Id lane{OpShiftRightLogical(U32[1], offset, Const(4U))};
    const Id removed_padding{OpShiftLeftLogical(U32[1], lane, Const(2U))};
    return OpISub(U32[1], offset, removed_padding);
}

void EmitContext::DefineCommonTypes(const Info& info) {
    void_id = TypeVoid();

    U1 = Name(TypeBool(), "u1");

    F32.Define(*this, TypeFloat(32), "f32");
    U32.Define(*this, TypeInt(32, false), "u32");
    S32.Define(*this, TypeInt(32, true), "s32");

    private_u32 = Name(TypePointer(spv::StorageClass::Private, U32[1]), "private_u32");

    input_f32 = Name(TypePointer(spv::StorageClass::Input, F32[1]), "input_f32");
    input_u32 = Name(TypePointer(spv::StorageClass::Input, U32[1]), "input_u32");
    input_s32 = Name(TypePointer(spv::StorageClass::Input, TypeInt(32, true)), "input_s32");

    output_f32 = Name(TypePointer(spv::StorageClass::Output, F32[1]), "output_f32");
    output_u32 = Name(TypePointer(spv::StorageClass::Output, U32[1]), "output_u32");

    if (info.uses_int8 && profile.support_int8) {
        AddCapability(spv::Capability::Int8);
        U8 = Name(TypeInt(8, false), "u8");
        S8 = Name(TypeInt(8, true), "s8");
    }
    if (info.uses_int16 && profile.support_int16) {
        AddCapability(spv::Capability::Int16);
        U16 = Name(TypeInt(16, false), "u16");
        S16 = Name(TypeInt(16, true), "s16");
    }
    if (info.uses_int64 && profile.support_int64) {
        AddCapability(spv::Capability::Int64);
        U64 = Name(TypeInt(64, false), "u64");
    }
    if (info.uses_fp16) {
        AddCapability(spv::Capability::Float16);
        F16.Define(*this, TypeFloat(16), "f16");
    }
    if (info.uses_fp64) {
        AddCapability(spv::Capability::Float64);
        F64.Define(*this, TypeFloat(64), "f64");
    }
}

void EmitContext::DefineCommonConstants() {
    true_value = ConstantTrue(U1);
    false_value = ConstantFalse(U1);
    u32_zero_value = Const(0U);
    f32_zero_value = Const(0.0f);
}

void EmitContext::DefineInterfaces(const IR::Program& program) {
    DefineInputs(program);
    DefineOutputs(program);
}

void EmitContext::DefineLocalMemory(const IR::Program& program) {
    // Only shaders that access local memory get the array: a header can declare a size that
    // is never used, and a large private array costs registers or spills on every thread.
    if (!program.info.uses_local_memory) {
        return;
    }
    // An access with a declared size of zero still needs a valid array to index
    const uint32_t num_elements{std::max(Common::DivCeil(program.local_memory_size, 4U), 1U)};
    const Id type{TypePlainArray(U32[1], num_elements)};
    const Id pointer{TypePointer(spv::StorageClass::Private, type)};
    local_memory = AddGlobalVariable(pointer, spv::StorageClass::Private);
}

void EmitContext::DefineSharedMemory(const IR::Program& program) {
    if (program.shared_memory_size == 0) {
        return;
    }
    uint32_t shared_memory_size{program.shared_memory_size};
    const uint32_t max_size{profile.max_compute_shared_memory_size};
    if (max_size != 0 && shared_memory_size > max_size) {
        LOG_WARNING(Shader_SPIRV, "Requested shared memory size ({}) exceeds device limit ({})",
                    shared_memory_size, max_size);
        shared_memory_size = max_size;
    }
    const auto make{[&](Id element_type, uint32_t element_size) {
        const uint32_t num_elements{Common::DivCeil(shared_memory_size, element_size)};
        const Id array_type{TypeStridedArray(element_type, num_elements, element_size)};
        const Id struct_type{TypeBlock(array_type)};

        const Id pointer{TypePointer(spv::StorageClass::Workgroup, struct_type)};
        const Id element_pointer{TypePointer(spv::StorageClass::Workgroup, element_type)};
        const Id variable{AddGlobalVariable(pointer, spv::StorageClass::Workgroup)};
        Decorate(variable, spv::Decoration::Aliased);

        return std::make_tuple(variable, element_pointer, pointer);
    }};
    if (profile.SupportsExplicitWorkgroupLayout()) {
        AddExtension("SPV_KHR_workgroup_memory_explicit_layout");
        AddCapability(spv::Capability::WorkgroupMemoryExplicitLayoutKHR);
        if (program.info.uses_int8) {
            AddCapability(spv::Capability::WorkgroupMemoryExplicitLayout8BitAccessKHR);
            std::tie(shared_memory_u8, shared_u8, std::ignore) = make(U8, 1);
        }
        if (program.info.uses_int16) {
            AddCapability(spv::Capability::WorkgroupMemoryExplicitLayout16BitAccessKHR);
            std::tie(shared_memory_u16, shared_u16, std::ignore) = make(U16, 2);
        }
        if (program.info.uses_int64) {
            std::tie(shared_memory_u64, shared_u64, std::ignore) = make(U64, 8);
        }
        std::tie(shared_memory_u32, shared_u32, shared_memory_u32_type) = make(U32[1], 4);
        std::tie(shared_memory_u32x2, shared_u32x2, std::ignore) = make(U32[2], 8);
        std::tie(shared_memory_u32x4, shared_u32x4, std::ignore) = make(U32[4], 16);
        return;
    }
    const uint32_t num_elements{Common::DivCeil(shared_memory_size, 4U)};
    const Id type{TypePlainArray(U32[1], num_elements)};
    shared_memory_u32_type = TypePointer(spv::StorageClass::Workgroup, type);

    shared_u32 = TypePointer(spv::StorageClass::Workgroup, U32[1]);
    shared_memory_u32 = AddGlobalVariable(shared_memory_u32_type, spv::StorageClass::Workgroup);

    const Id func_type{TypeFunction(void_id, U32[1], U32[1])};
    const auto make_function{[&](uint32_t mask, uint32_t size) {
        const Id loop_header{OpLabel()};
        const Id continue_block{OpLabel()};
        const Id merge_block{OpLabel()};

        const Id func{OpFunction(void_id, spv::FunctionControlMask::MaskNone, func_type)};
        const Id offset{OpFunctionParameter(U32[1])};
        const Id insert_value{OpFunctionParameter(U32[1])};
        AddLabel();
        OpBranch(loop_header);

        AddLabel(loop_header);
        const Id word_offset{OpShiftRightArithmetic(U32[1], offset, Const(2U))};
        const Id shift_offset{OpShiftLeftLogical(U32[1], offset, Const(3U))};
        const Id bit_offset{OpBitwiseAnd(U32[1], shift_offset, Const(mask))};
        const Id count{Const(size)};
        OpLoopMerge(merge_block, continue_block, spv::LoopControlMask::MaskNone);
        OpBranch(continue_block);

        AddLabel(continue_block);
        const Id word_pointer{OpAccessChain(shared_u32, shared_memory_u32, word_offset)};
        const Id old_value{OpAtomicLoad(U32[1], word_pointer, Const(1U), u32_zero_value)};
        const Id new_value{OpBitFieldInsert(U32[1], old_value, insert_value, bit_offset, count)};
        const Id atomic_res{OpAtomicCompareExchange(U32[1], word_pointer, Const(1U), u32_zero_value,
                                                    u32_zero_value, new_value, old_value)};
        const Id success{OpIEqual(U1, atomic_res, old_value)};
        OpBranchConditional(success, merge_block, loop_header);

        AddLabel(merge_block);
        OpReturn();
        OpFunctionEnd();
        return func;
    }};
    if (program.info.uses_int8) {
        shared_store_u8_func = make_function(24, 8);
    }
    if (program.info.uses_int16) {
        shared_store_u16_func = make_function(16, 16);
    }
}

void EmitContext::DefineSharedMemoryFunctions(const IR::Program& program) {
    if (program.info.uses_shared_increment) {
        increment_cas_shared = CasLoop(*this, Operation::Increment, shared_memory_u32_type,
                                       shared_u32, U32[1], U32[1], spv::Scope::Workgroup);
    }
    if (program.info.uses_shared_decrement) {
        decrement_cas_shared = CasLoop(*this, Operation::Decrement, shared_memory_u32_type,
                                       shared_u32, U32[1], U32[1], spv::Scope::Workgroup);
    }
}

void EmitContext::DefineAttributeMemAccess(const Info& info) {
    const auto make_load{[&] {
        const bool is_array{stage == Stage::Geometry};
        const Id end_block{OpLabel()};
        const Id default_label{OpLabel()};

        const Id func_type_load{is_array ? TypeFunction(F32[1], U32[1], U32[1])
                                         : TypeFunction(F32[1], U32[1])};
        const Id func{OpFunction(F32[1], spv::FunctionControlMask::MaskNone, func_type_load)};
        const Id offset{OpFunctionParameter(U32[1])};
        const Id vertex{is_array ? OpFunctionParameter(U32[1]) : Id{}};

        AddLabel();
        const Id base_index{OpShiftRightArithmetic(U32[1], offset, Const(2U))};
        const Id masked_index{OpBitwiseAnd(U32[1], base_index, Const(3U))};
        const Id compare_index{OpShiftRightArithmetic(U32[1], base_index, Const(2U))};
        std::vector<Sirit::Literal> literals;
        std::vector<Id> labels;
        if (info.loads.AnyComponent(IR::Attribute::PositionX)) {
            literals.push_back(static_cast<uint32_t>(IR::Attribute::PositionX) >> 2);
            labels.push_back(OpLabel());
        }
        const uint32_t base_attribute_value = static_cast<uint32_t>(IR::Attribute::Generic0X) >> 2;
        for (uint32_t index = 0; index < static_cast<uint32_t>(IR::NUM_GENERICS); ++index) {
            if (!info.loads.Generic(index)) {
                continue;
            }
            literals.push_back(base_attribute_value + index);
            labels.push_back(OpLabel());
        }
        OpSelectionMerge(end_block, spv::SelectionControlMask::MaskNone);
        OpSwitch(compare_index, default_label, literals, labels);
        AddLabel(default_label);
        OpReturnValue(Const(0.0f));
        size_t label_index{0};
        if (info.loads.AnyComponent(IR::Attribute::PositionX)) {
            AddLabel(labels[label_index]);
            const Id pointer{[&]() {
                if (need_input_position_indirect) {
                    if (is_array)
                        return OpAccessChain(input_f32, input_position, vertex, u32_zero_value,
                                             masked_index);
                    else
                        return OpAccessChain(input_f32, input_position, u32_zero_value,
                                             masked_index);
                } else {
                    if (is_array)
                        return OpAccessChain(input_f32, input_position, vertex, masked_index);
                    else
                        return OpAccessChain(input_f32, input_position, masked_index);
                }
            }()};
            const Id result{OpLoad(F32[1], pointer)};
            OpReturnValue(result);
            ++label_index;
        }
        for (size_t index = 0; index < IR::NUM_GENERICS; ++index) {
            if (!info.loads.Generic(index)) {
                continue;
            }
            AddLabel(labels[label_index]);
            const InputGenericInfo& generic{input_generics.at(index)};
            const Id generic_id{generic.id};
            if (!ValidId(generic_id)) {
                OpReturnValue(Const(0.0f));
                ++label_index;
                continue;
            }
            const Id pointer{
                is_array ? OpAccessChain(generic.pointer_type, generic_id, vertex, masked_index)
                         : OpAccessChain(generic.pointer_type, generic_id, masked_index)};
            const Id value{OpLoad(generic.component_type, pointer)};
            const Id result{[this, generic, value]() {
                switch (generic.load_op) {
                case InputGenericLoadOp::Bitcast:
                    return OpBitcast(F32[1], value);
                case InputGenericLoadOp::SToF:
                    return OpConvertSToF(F32[1], value);
                case InputGenericLoadOp::UToF:
                    return OpConvertUToF(F32[1], value);
                default:
                    return value;
                };
            }()};
            OpReturnValue(result);
            ++label_index;
        }
        AddLabel(end_block);
        OpUnreachable();
        OpFunctionEnd();
        return func;
    }};
    const auto make_store{[&] {
        const Id end_block{OpLabel()};
        const Id default_label{OpLabel()};

        const Id func_type_store{TypeFunction(void_id, U32[1], F32[1])};
        const Id func{OpFunction(void_id, spv::FunctionControlMask::MaskNone, func_type_store)};
        const Id offset{OpFunctionParameter(U32[1])};
        const Id store_value{OpFunctionParameter(F32[1])};
        AddLabel();
        const Id base_index{OpShiftRightArithmetic(U32[1], offset, Const(2U))};
        const Id masked_index{OpBitwiseAnd(U32[1], base_index, Const(3U))};
        const Id compare_index{OpShiftRightArithmetic(U32[1], base_index, Const(2U))};
        // An indexed store addresses only the outputs the header lists, and only those still
        // declared. Outputs stored directly are declared and stored as such.
        const bool indexed_position{info.indexed_stores.AnyComponent(IR::Attribute::PositionX) &&
                                    info.stores.AnyComponent(IR::Attribute::PositionX)};
        const auto indexed_generic{[&](size_t index) {
            return info.indexed_stores.Generic(index) && info.stores.Generic(index);
        }};
        const bool indexed_clip_distances{info.indexed_stores.ClipDistances() &&
                                          info.stores.ClipDistances()};
        std::vector<Sirit::Literal> literals;
        std::vector<Id> labels;
        if (indexed_position) {
            literals.push_back(static_cast<uint32_t>(IR::Attribute::PositionX) >> 2);
            labels.push_back(OpLabel());
        }
        const uint32_t base_attribute_value = static_cast<uint32_t>(IR::Attribute::Generic0X) >> 2;
        for (size_t index = 0; index < IR::NUM_GENERICS; ++index) {
            if (!indexed_generic(index)) {
                continue;
            }
            literals.push_back(base_attribute_value + static_cast<uint32_t>(index));
            labels.push_back(OpLabel());
        }
        if (indexed_clip_distances) {
            if (profile.max_user_clip_distances >= 4) {
                literals.push_back(static_cast<uint32_t>(IR::Attribute::ClipDistance0) >> 2);
                labels.push_back(OpLabel());
            }
            if (profile.max_user_clip_distances >= 8) {
                literals.push_back(static_cast<uint32_t>(IR::Attribute::ClipDistance4) >> 2);
                labels.push_back(OpLabel());
            }
        }
        OpSelectionMerge(end_block, spv::SelectionControlMask::MaskNone);
        OpSwitch(compare_index, default_label, literals, labels);
        AddLabel(default_label);
        OpReturn();
        size_t label_index{0};
        if (indexed_position) {
            AddLabel(labels[label_index]);
            const Id pointer{OpAccessChain(output_f32, output_position, masked_index)};
            OpStore(pointer, store_value);
            OpReturn();
            ++label_index;
        }
        for (size_t index = 0; index < IR::NUM_GENERICS; ++index) {
            if (!indexed_generic(index)) {
                continue;
            }
            if (output_generics[index][0].num_components != 4) {
                throw NotImplementedException("Physical stores and transform feedbacks");
            }
            AddLabel(labels[label_index]);
            const Id generic_id{output_generics[index][0].id};
            const Id pointer{OpAccessChain(output_f32, generic_id, masked_index)};
            OpStore(pointer, store_value);
            OpReturn();
            ++label_index;
        }
        if (indexed_clip_distances) {
            if (profile.max_user_clip_distances >= 4) {
                AddLabel(labels[label_index]);
                const Id pointer{OpAccessChain(output_f32, clip_distances, masked_index)};
                OpStore(pointer, store_value);
                OpReturn();
                ++label_index;
            }
            if (profile.max_user_clip_distances >= 8) {
                AddLabel(labels[label_index]);
                const Id fixed_index{OpIAdd(U32[1], masked_index, Const(4U))};
                const Id pointer{OpAccessChain(output_f32, clip_distances, fixed_index)};
                OpStore(pointer, store_value);
                OpReturn();
                ++label_index;
            }
        }
        AddLabel(end_block);
        OpUnreachable();
        OpFunctionEnd();
        return func;
    }};
    if (info.loads_indexed_attributes) {
        indexed_load_func = make_load();
    }
    if (info.stores_indexed_attributes) {
        indexed_store_func = make_store();
    }
}

void EmitContext::DefineWriteStorageCasLoopFunction(const IR::Program& program) {
    const Info& info{program.info};
    const bool native_8bit = profile.SupportsNativeStorage8Bit();
    const bool native_16bit = profile.SupportsNativeStorage16Bit();
    if ((native_8bit || !True(info.used_storage_buffer_types & IR::Type::U8)) &&
        (native_16bit || !True(info.used_storage_buffer_types & IR::Type::U16))) {
        return;
    }
    if (ssbos.empty() || !Sirit::ValidId(storage_types.U32.element)) {
        return;
    }

    // Collect the SSBO bindings that actually issue fallback narrow writes so each helper
    // accesses its OpVariable directly without passing a StorageBuffer pointer parameter
    // (avoiding VariablePointersStorageBuffer and SPIRV-Cross MSL element-pointer bugs).
    boost::container::small_vector<bool, 8> used_bindings(ssbos.size(), false);
    bool any_used = false;
    for (const IR::Block* const block : program.blocks) {
        for (const IR::Inst& inst : *block) {
            const IR::Opcode op{inst.GetOpcode()};
            const bool needs_cas =
                (!native_8bit &&
                 (op == IR::Opcode::WriteStorageU8 || op == IR::Opcode::WriteStorageS8)) ||
                (!native_16bit &&
                 (op == IR::Opcode::WriteStorageU16 || op == IR::Opcode::WriteStorageS16));
            if (!needs_cas) {
                continue;
            }
            const IR::Value binding{inst.Arg(0)};
            if (binding.IsImmediate() && binding.U32() < ssbos.size()) {
                used_bindings[binding.U32()] = true;
                any_used = true;
            }
        }
    }
    if (!any_used) {
        return;
    }

    write_storage_cas_loop_funcs.resize(ssbos.size());
    const Id func_type{TypeFunction(void_id, U32[1], U32[1], U32[1], U32[1])};
    for (size_t binding_idx = 0; binding_idx < ssbos.size(); ++binding_idx) {
        if (!used_bindings[binding_idx] || !Sirit::ValidId(ssbos[binding_idx].U32)) {
            continue;
        }
        const Id func{OpFunction(void_id, spv::FunctionControlMask::MaskNone, func_type)};
        const Id index{OpFunctionParameter(U32[1])};
        const Id value{OpFunctionParameter(U32[1])};
        const Id bit_offset{OpFunctionParameter(U32[1])};
        const Id bit_count{OpFunctionParameter(U32[1])};

        AddLabel();
        const Id pointer{OpAccessChain(storage_types.U32.element, ssbos[binding_idx].U32,
                                       u32_zero_value, index)};
        const Id scope_device{Const(1u)};
        const Id ordering_relaxed{u32_zero_value};
        const Id body_label{OpLabel()};
        const Id continue_label{OpLabel()};
        const Id endloop_label{OpLabel()};
        const Id beginloop_label{OpLabel()};
        OpBranch(beginloop_label);

        AddLabel(beginloop_label);
        OpLoopMerge(endloop_label, continue_label, spv::LoopControlMask::MaskNone);
        OpBranch(body_label);

        AddLabel(body_label);
        const Id expected_value{OpAtomicLoad(U32[1], pointer, scope_device, ordering_relaxed)};
        const Id desired_value{
            OpBitFieldInsert(U32[1], expected_value, value, bit_offset, bit_count)};
        const Id actual_value{OpAtomicCompareExchange(U32[1], pointer, scope_device,
                                                      ordering_relaxed, ordering_relaxed,
                                                      desired_value, expected_value)};
        const Id store_successful{OpIEqual(U1, expected_value, actual_value)};
        OpBranchConditional(store_successful, endloop_label, continue_label);

        AddLabel(endloop_label);
        OpReturn();

        AddLabel(continue_label);
        OpBranch(beginloop_label);

        OpFunctionEnd();

        write_storage_cas_loop_funcs[binding_idx] = func;
    }
}

const GlobalMemoryFunctions& EmitContext::GlobalMemoryFunctionsOf(const IR::Inst* inst) const {
    const std::unordered_map<const IR::Inst*, uint32_t>::const_iterator it{
        global_memory_route.find(inst)};
    return global_memory_functions[it == global_memory_route.end() ? 0 : it->second + 1];
}

void EmitContext::DefineGlobalMemoryFunctions(const IR::Program& program) {
    const Info& info{program.info};
    if (!info.uses_global_memory) {
        return;
    }
    // Only compute shaders have shown pathological Metal builds when these helpers are inlined.
    const spv::FunctionControlMask function_control = profile.avoid_global_memory_helper_inlining &&
                                          stage == Stage::Compute
                                      ? spv::FunctionControlMask::DontInline
                                      : spv::FunctionControlMask::MaskNone;
    using DefPtr = Id StorageDefinitions::*;
    const Id zero{u32_zero_value};
    const bool supports_uniform_aliasing{profile.SupportsUniformBufferDescriptorAliasing()};
    // Without 64-bit integers, LowerInt64ToInt32 has made every address a pair of 32-bit words
    const Id address_type{profile.support_int64 ? U64 : U32[2]};
    const auto low_word{[&](Id pair) { return OpCompositeExtract(U32[1], pair, 0U); }};
    const auto high_word{[&](Id pair) { return OpCompositeExtract(U32[1], pair, 1U); }};
    const auto subtract_pairs{[&](Id lhs, Id rhs) {
        const Id borrow{
            OpSelect(U32[1], OpULessThan(U1, low_word(lhs), low_word(rhs)), Const(1u), zero)};
        return OpCompositeConstruct(
            U32[2], OpISub(U32[1], low_word(lhs), low_word(rhs)),
            OpISub(U32[1], OpISub(U32[1], high_word(lhs), high_word(rhs)), borrow));
    }};
    const auto pair_at_least{[&](Id lhs, Id rhs) {
        const Id high_greater{OpUGreaterThan(U1, high_word(lhs), high_word(rhs))};
        const Id high_equal{OpIEqual(U1, high_word(lhs), high_word(rhs))};
        return OpLogicalOr(U1, high_greater,
                           OpLogicalAnd(U1, high_equal,
                                        OpUGreaterThanEqual(U1, low_word(lhs), low_word(rhs))));
    }};
    std::vector<uint32_t> every_buffer(info.storage_buffers_descriptors.size());
    std::iota(every_buffer.begin(), every_buffer.end(), 0U);
    const std::span<const uint32_t> all_buffers{every_buffer};
    // The storage buffers the functions being defined can reach
    std::span<const uint32_t> buffers;
    const bool native{info.native_global_bounds && profile.support_int64};
    if (native) {
        global_memory_route = program.global_memory_route;
        global_memory_functions.resize(program.global_memory_routes.size() + 1);
    }
    // Reads the aligned base of a native program's storage buffer
    const auto native_base{[&](const StorageBufferDescriptor& ssbo) {
        const Id align_mask{
            Constant(U64, ~(static_cast<uint64_t>(profile.min_ssbo_alignment) - uint64_t{1}))};
        const Id pointer{EmitGetCbufU32x2(*this, IR::Value{ssbo.cbuf_index},
                                          IR::Value{ssbo.cbuf_offset})};
        if (ssbo.indirect_offset == ~0U) {
            return OpBitwiseAnd(U64, OpBitcast(U64, pointer), align_mask);
        }
        // The pointer is in the buffer the constant buffer points to
        StorageBufferDescriptor holder{ssbo};
        holder.indirect_offset = ~0U;
        const auto it{std::ranges::find_if(
            info.storage_buffers_descriptors, [&holder](const StorageBufferDescriptor& desc) {
                return desc.cbuf_index == holder.cbuf_index &&
                       desc.cbuf_offset == holder.cbuf_offset && desc.indirect_offset == ~0U;
            })};
        if (it == info.storage_buffers_descriptors.end()) {
            return Constant(U64, ~uint64_t{0});
        }
        const Id holder_ssbo{
            ssbos[std::distance(info.storage_buffers_descriptors.begin(), it)].U32};
        const Id padding{OpBitwiseAnd(U32[1], low_word(pointer),
                                      Const(static_cast<uint32_t>(profile.min_ssbo_alignment) - 1U))};
        const Id word{OpShiftRightLogical(
            U32[1], OpIAdd(U32[1], padding, Const(ssbo.indirect_offset)), Const(2U))};
        const auto load_word{[&](Id index) {
            return OpLoad(U32[1],
                          OpAccessChain(storage_types.U32.element, holder_ssbo, zero, index));
        }};
        const Id low{load_word(word)};
        const Id high{load_word(OpIAdd(U32[1], word, Const(1U)))};
        return OpBitwiseAnd(U64, OpBitcast(U64, OpCompositeConstruct(U32[2], low, high)),
                            align_mask);
    }};
    // Returns the index of the buffer with the closest base at or below an address, and the
    // address's offset in it.
    const auto search{[&](Id addr) {
        Id best_index{Const(~0U)};
        Id best_offset{Constant(U64, uint64_t{0xffff'ffff})};
        for (const uint32_t index : buffers) {
            const Id base{native_base(info.storage_buffers_descriptors[index])};
            const Id offset{OpISub(U64, addr, base)};
            const Id better{OpLogicalAnd(U1, OpUGreaterThanEqual(U1, addr, base),
                                         OpULessThan(U1, offset, best_offset))};
            best_index = OpSelect(U32[1], better, Const(index), best_index);
            best_offset = OpSelect(U64, better, offset, best_offset);
        }
        return OpCompositeConstruct(U32[2], best_index, OpUConvert(U32[1], best_offset));
    }};
    // Drivers inline the accesses; the search is kept out of them. Task and mesh programs search
    // inline: as a call, NVIDIA returns zero for the first of two consecutive loads.
    const bool calls_search{stage != Stage::Task && stage != Stage::Mesh};
    Id search_function{};
    const auto define_search{[&] {
        search_function = OpFunction(U32[2], spv::FunctionControlMask::DontInline,
                                     TypeFunction(U32[2], U64));
        const Id addr{OpFunctionParameter(U64)};
        AddLabel();
        OpReturnValue(search(addr));
        OpFunctionEnd();
    }};
    const auto define_native_body{[&](DefPtr ssbo_member, Id addr, Id element_pointer, uint32_t shift,
                                      uint32_t scalar_components, bool is_write, auto&& callback) {
        const Id found{calls_search ? OpFunctionCall(U32[2], search_function, addr) : search(addr)};
        const Id found_buffer{OpCompositeExtract(U32[1], found, 0U)};
        Id ssbo_index{OpShiftRightLogical(U32[1], OpCompositeExtract(U32[1], found, 1U),
                                          Const(shift))};
        if (scalar_components > 1) {
            ssbo_index =
                OpShiftLeftLogical(U32[1], ssbo_index,
                                   Const(static_cast<uint32_t>(std::countr_zero(scalar_components))));
        }
        std::vector<Sirit::Literal> literals;
        std::vector<Id> labels;
        for (const uint32_t index : buffers) {
            if (!is_write || info.storage_buffers_descriptors[index].is_written) {
                literals.push_back(index);
                labels.push_back(OpLabel());
            }
        }
        const Id merge_label{OpLabel()};
        if (labels.empty()) {
            OpBranch(merge_label);
        } else {
            OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
            OpSwitch(found_buffer, merge_label, literals, labels);
        }
        for (size_t i = 0; i < labels.size(); ++i) {
            AddLabel(labels[i]);
            const Id ssbo_id{ssbos[std::get<uint32_t>(literals[i])].*ssbo_member};
            callback(OpAccessChain(element_pointer, ssbo_id, zero, ssbo_index), ssbo_id,
                     ssbo_index);
        }
        AddLabel(merge_label);
    }};
    const auto define_body{[&](DefPtr ssbo_member, Id addr, Id element_pointer, uint32_t shift,
                               uint32_t scalar_components, bool is_write, auto&& callback) {
        AddLabel();
        if (native) {
            define_native_body(ssbo_member, addr, element_pointer, shift, scalar_components,
                               is_write, callback);
            return;
        }
        const size_t num_buffers{info.storage_buffers_descriptors.size()};
        for (size_t index = 0; index < num_buffers; ++index) {
            // Indirect reads can also reference explicitly tracked buffers outside
            // the NVN descriptor table. Test every bound guest range at runtime.
            // Writes only reach buffers already known to be written.
            const StorageBufferDescriptor& ssbo{info.storage_buffers_descriptors[index]};
            if (is_write && !ssbo.is_written) {
                continue;
            }
            Id unaligned_pair{};
            Id ssbo_size_word{};
            if (ssbo.is_pointer_window) {
                // The window's base, aligned by the host, and size are in the push constants
                const Id window{OpLoad(
                    U32[NUM_POINTER_WINDOW_WORDS],
                    OpAccessChain(TypePointer(spv::StorageClass::PushConstant,
                                              U32[NUM_POINTER_WINDOW_WORDS]),
                                  rescaling_push_constants, Const(pointer_windows_member_index),
                                  Const(ssbo.cbuf_offset)))};
                unaligned_pair = OpVectorShuffle(U32[2], window, window, 0U, 1U);
                ssbo_size_word = OpCompositeExtract(U32[1], window, 2U);
            } else if (!supports_uniform_aliasing) {
                // The canonical uniform view has no U32/U32x2 descriptor aliases.
                const IR::Value cbuf_index{ssbo.cbuf_index};
                unaligned_pair = EmitGetCbufU32x2(*this, cbuf_index, IR::Value{ssbo.cbuf_offset});
                ssbo_size_word =
                    EmitGetCbufU32(*this, cbuf_index, IR::Value{ssbo.cbuf_offset + 8});
            } else {
                const Id ssbo_addr_cbuf_offset{Const(ssbo.cbuf_offset / 8)};
                const Id ssbo_size_cbuf_offset{Const(ssbo.cbuf_offset / 4 + 2)};
                const Id ssbo_addr_pointer{OpAccessChain(
                    uniform_types.U32x2, cbufs[ssbo.cbuf_index].U32x2, zero, ssbo_addr_cbuf_offset)};
                const Id ssbo_size_pointer{OpAccessChain(
                    uniform_types.U32, cbufs[ssbo.cbuf_index].U32, zero, ssbo_size_cbuf_offset)};
                unaligned_pair = OpLoad(U32[2], ssbo_addr_pointer);
                ssbo_size_word = OpLoad(U32[1], ssbo_size_pointer);
            }
            const uint64_t ssbo_align_mask{~(profile.min_ssbo_alignment - 1U)};
            Id cond{};
            Id ssbo_offset{};
            if (profile.support_int64) {
                const Id unaligned_addr{OpBitcast(U64, unaligned_pair)};
                const Id ssbo_addr{
                    OpBitwiseAnd(U64, unaligned_addr, Constant(U64, ssbo_align_mask))};
                const Id ssbo_size{OpUConvert(U64, ssbo_size_word)};
                // Validate the complete access against the guest range, not the host
                // binding's alignment padding. Subtraction avoids overflowing its end.
                const Id guest_offset{OpISub(U64, addr, unaligned_addr)};
                const Id offset_in_range{
                    OpLogicalAnd(U1, OpUGreaterThanEqual(U1, addr, unaligned_addr),
                                 OpULessThanEqual(U1, guest_offset, ssbo_size))};
                const Id access_size{Constant(U64, uint64_t{1} << shift)};
                const Id host_offset{OpISub(U64, addr, ssbo_addr)};
                // Storage buffer byte offsets are 32-bit; do not truncate a large offset.
                const Id max_host_offset{Constant(U64, uint64_t{0x1'0000'0000} - (uint64_t{1} << shift))};
                cond = OpLogicalAnd(
                    U1, offset_in_range,
                    OpLogicalAnd(U1, OpULessThanEqual(U1, host_offset, max_host_offset),
                                 OpULessThanEqual(U1, access_size,
                                                  OpISub(U64, ssbo_size, guest_offset))));
                ssbo_offset = OpUConvert(U32[1], host_offset);
            } else {
                // The alignment mask clears only low bits, so the aligned base keeps the high word
                const Id ssbo_addr{OpCompositeConstruct(
                    U32[2],
                    OpBitwiseAnd(U32[1], low_word(unaligned_pair),
                                 Const(static_cast<uint32_t>(ssbo_align_mask))),
                    high_word(unaligned_pair))};
                const Id guest_offset{subtract_pairs(addr, unaligned_pair)};
                const Id offset_in_range{OpLogicalAnd(
                    U1, pair_at_least(addr, unaligned_pair),
                    OpLogicalAnd(U1, OpIEqual(U1, high_word(guest_offset), zero),
                                 OpULessThanEqual(U1, low_word(guest_offset), ssbo_size_word)))};
                const Id access_size{Const(1u << shift)};
                const Id host_offset{subtract_pairs(addr, ssbo_addr)};
                const Id max_host_offset{Const(0u - (1u << shift))};
                cond = OpLogicalAnd(
                    U1, offset_in_range,
                    OpLogicalAnd(
                        U1,
                        OpLogicalAnd(U1, OpIEqual(U1, high_word(host_offset), zero),
                                     OpULessThanEqual(U1, low_word(host_offset), max_host_offset)),
                        OpULessThanEqual(U1, access_size,
                                         OpISub(U32[1], ssbo_size_word, low_word(guest_offset)))));
                ssbo_offset = low_word(host_offset);
            }
            const Id then_label{OpLabel()};
            const Id else_label{OpLabel()};
            OpSelectionMerge(else_label, spv::SelectionControlMask::MaskNone);
            OpBranchConditional(cond, then_label, else_label);
            AddLabel(then_label);
            const Id ssbo_id{ssbos[index].*ssbo_member};
            Id ssbo_index{OpShiftRightLogical(U32[1], ssbo_offset, Const(shift))};
            if (scalar_components > 1) {
                // Keep the vector view's alignment when indexing the canonical U32 view.
                ssbo_index = OpShiftLeftLogical(
                    U32[1], ssbo_index,
                    Const(static_cast<uint32_t>(std::countr_zero(scalar_components))));
            }
            const Id ssbo_pointer{OpAccessChain(element_pointer, ssbo_id, zero, ssbo_index)};
            callback(ssbo_pointer, ssbo_id, ssbo_index);
            AddLabel(else_label);
        }
    }};
    const auto define_load{[&](DefPtr ssbo_member, Id element_pointer, Id type, uint32_t shift,
                               uint32_t scalar_components) {
        const Id function_type{TypeFunction(type, address_type)};
        const Id func_id{OpFunction(type, function_control, function_type)};
        const Id addr{OpFunctionParameter(address_type)};
        define_body(ssbo_member, addr, element_pointer, shift, scalar_components, false,
                    [&](Id ssbo_pointer, Id ssbo_id, Id ssbo_index) {
                        if (scalar_components == 1) {
                            OpReturnValue(OpLoad(type, ssbo_pointer));
                            return;
                        }
                        std::array<Id, 4> components;
                        components[0] = OpLoad(U32[1], ssbo_pointer);
                        for (uint32_t i = 1; i < scalar_components; ++i) {
                            const Id index{OpIAdd(U32[1], ssbo_index, Const(i))};
                            const Id pointer{OpAccessChain(element_pointer, ssbo_id, zero, index)};
                            components[i] = OpLoad(U32[1], pointer);
                        }
                        OpReturnValue(OpCompositeConstruct(
                            type, std::span{components.data(), scalar_components}));
                    });
        OpReturnValue(ConstantNull(type));
        OpFunctionEnd();
        return func_id;
    }};
    const auto define_write{[&](DefPtr ssbo_member, Id element_pointer, Id type, uint32_t shift,
                                uint32_t scalar_components) {
        const Id function_type{TypeFunction(void_id, address_type, type)};
        const Id func_id{OpFunction(void_id, function_control, function_type)};
        const Id addr{OpFunctionParameter(address_type)};
        const Id data{OpFunctionParameter(type)};
        define_body(ssbo_member, addr, element_pointer, shift, scalar_components, true,
                    [&](Id ssbo_pointer, Id ssbo_id, Id ssbo_index) {
                        if (scalar_components == 1) {
                            OpStore(ssbo_pointer, data);
                        } else {
                            OpStore(ssbo_pointer, OpCompositeExtract(U32[1], data, 0U));
                            for (uint32_t i = 1; i < scalar_components; ++i) {
                                const Id index{OpIAdd(U32[1], ssbo_index, Const(i))};
                                const Id pointer{
                                    OpAccessChain(element_pointer, ssbo_id, zero, index)};
                                OpStore(pointer, OpCompositeExtract(U32[1], data, i));
                            }
                        }
                        OpReturn();
                    });
        OpReturn();
        OpFunctionEnd();
        return func_id;
    }};
    const auto define{[&](DefPtr ssbo_member, const StorageTypeDefinition& type_def, Id type,
                          size_t size) {
        Id element_type{type_def.element};
        const uint32_t shift{static_cast<uint32_t>(std::countr_zero(size))};
        uint32_t scalar_components{1};
        if (!profile.support_descriptor_aliasing && size > sizeof(uint32_t)) {
            ssbo_member = &StorageDefinitions::U32;
            element_type = storage_types.U32.element;
            scalar_components = static_cast<uint32_t>(size / sizeof(uint32_t));
        }
        const Id load_func{define_load(ssbo_member, element_type, type, shift, scalar_components)};
        const Id write_func{
            define_write(ssbo_member, element_type, type, shift, scalar_components)};
        return std::make_pair(load_func, write_func);
    }};
    const auto is_routed{[&](const IR::Inst& inst, size_t route) {
        const std::unordered_map<const IR::Inst*, uint32_t>::const_iterator it{
            global_memory_route.find(&inst)};
        return (it == global_memory_route.end() ? 0 : it->second + 1) == route;
    }};
    const auto uses_any{[&](size_t route, IR::Opcode load, IR::Opcode write) {
        return std::ranges::any_of(program.blocks, [&](const IR::Block* block) {
            return std::ranges::any_of(block->Instructions(), [&](const IR::Inst& inst) {
                return (inst.GetOpcode() == load || inst.GetOpcode() == write) &&
                       is_routed(inst, route);
            });
        });
    }};
    for (size_t route = 0; route < global_memory_functions.size(); ++route) {
        GlobalMemoryFunctions& functions{global_memory_functions[route]};
        buffers = route == 0 ? all_buffers : std::span<const uint32_t>{program.global_memory_routes[route - 1]};
        if (native && calls_search) {
            define_search();
        }
        if (route == 0 || uses_any(route, IR::Opcode::LoadGlobal32, IR::Opcode::WriteGlobal32)) {
            std::tie(functions.load_global_func_u32, functions.write_global_func_u32) =
                define(&StorageDefinitions::U32, storage_types.U32, U32[1], sizeof(uint32_t));
        }
        if (route == 0 || uses_any(route, IR::Opcode::LoadGlobal64, IR::Opcode::WriteGlobal64)) {
            std::tie(functions.load_global_func_u32x2, functions.write_global_func_u32x2) =
                define(&StorageDefinitions::U32x2, storage_types.U32x2, U32[2], sizeof(uint32_t[2]));
        }
        if (route == 0 || uses_any(route, IR::Opcode::LoadGlobal128, IR::Opcode::WriteGlobal128)) {
            std::tie(functions.load_global_func_u32x4, functions.write_global_func_u32x4) =
                define(&StorageDefinitions::U32x4, storage_types.U32x4, U32[4], sizeof(uint32_t[4]));
        }

        // Atomics left on global memory had a pointer the optimizer could not track. Find their
        // buffer at runtime like loads and writes. Only define the helpers this shader uses.
        using AtomicFunc = Id (Sirit::Module::*)(Id, Id, Id, Id, Id);
        struct GlobalAtomic {
            IR::Opcode opcode;
            AtomicFunc atomic_func;
            Id GlobalMemoryFunctions::*func_id;
        };
        static constexpr std::array global_atomics{
            GlobalAtomic{IR::Opcode::GlobalAtomicIAdd32, &Sirit::Module::OpAtomicIAdd,
                         &GlobalMemoryFunctions::global_atomic_iadd_func_u32},
            GlobalAtomic{IR::Opcode::GlobalAtomicSMin32, &Sirit::Module::OpAtomicSMin,
                         &GlobalMemoryFunctions::global_atomic_smin_func_u32},
            GlobalAtomic{IR::Opcode::GlobalAtomicUMin32, &Sirit::Module::OpAtomicUMin,
                         &GlobalMemoryFunctions::global_atomic_umin_func_u32},
            GlobalAtomic{IR::Opcode::GlobalAtomicSMax32, &Sirit::Module::OpAtomicSMax,
                         &GlobalMemoryFunctions::global_atomic_smax_func_u32},
            GlobalAtomic{IR::Opcode::GlobalAtomicUMax32, &Sirit::Module::OpAtomicUMax,
                         &GlobalMemoryFunctions::global_atomic_umax_func_u32},
            GlobalAtomic{IR::Opcode::GlobalAtomicAnd32, &Sirit::Module::OpAtomicAnd,
                         &GlobalMemoryFunctions::global_atomic_and_func_u32},
            GlobalAtomic{IR::Opcode::GlobalAtomicOr32, &Sirit::Module::OpAtomicOr,
                         &GlobalMemoryFunctions::global_atomic_or_func_u32},
            GlobalAtomic{IR::Opcode::GlobalAtomicXor32, &Sirit::Module::OpAtomicXor,
                         &GlobalMemoryFunctions::global_atomic_xor_func_u32},
            GlobalAtomic{IR::Opcode::GlobalAtomicExchange32, &Sirit::Module::OpAtomicExchange,
                         &GlobalMemoryFunctions::global_atomic_exchange_func_u32},
        };
        std::bitset<global_atomics.size()> used_atomics;
        for (const IR::Block* const block : program.blocks) {
            for (const IR::Inst& inst : block->Instructions()) {
                for (size_t i = 0; i < global_atomics.size(); ++i) {
                    if (inst.GetOpcode() == global_atomics[i].opcode && is_routed(inst, route)) {
                        used_atomics.set(i);
                    }
                }
            }
        }
        const Id scope{Const(static_cast<uint32_t>(spv::Scope::Device))};
        for (size_t i = 0; i < global_atomics.size(); ++i) {
            if (!used_atomics[i]) {
                continue;
            }
            const Id function_type{TypeFunction(U32[1], address_type, U32[1])};
            const Id func_id{OpFunction(U32[1], function_control, function_type)};
            const Id addr{OpFunctionParameter(address_type)};
            const Id value{OpFunctionParameter(U32[1])};
            define_body(&StorageDefinitions::U32, addr, storage_types.U32.element, 2, 1, true,
                        [&](Id ssbo_pointer, Id, Id) {
                            OpReturnValue((this->*global_atomics[i].atomic_func)(
                                U32[1], ssbo_pointer, scope, zero, value));
                        });
            // No bound buffer holds the address: the access is dropped like a global write.
            OpReturnValue(zero);
            OpFunctionEnd();
            functions.*global_atomics[i].func_id = func_id;
        }
        bool uses_global_cas_u32{false};
        for (const IR::Block* const block : program.blocks) {
            for (const IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() == IR::Opcode::GlobalAtomicCompareExchange32 &&
                    is_routed(inst, route)) {
                    uses_global_cas_u32 = true;
                    break;
                }
            }
            if (uses_global_cas_u32) {
                break;
            }
        }
        if (uses_global_cas_u32) {
            const Id function_type{TypeFunction(U32[1], address_type, U32[1], U32[1])};
            const Id func_id{OpFunction(U32[1], function_control, function_type)};
            const Id addr{OpFunctionParameter(address_type)};
            const Id value{OpFunctionParameter(U32[1])};
            const Id compare{OpFunctionParameter(U32[1])};
            define_body(&StorageDefinitions::U32, addr, storage_types.U32.element, 2, 1, true,
                        [&](Id ssbo_pointer, Id, Id) {
                            OpReturnValue(OpAtomicCompareExchange(U32[1], ssbo_pointer, scope, zero,
                                                                  zero, value, compare));
                        });
            OpReturnValue(zero);
            OpFunctionEnd();
            functions.global_atomic_compare_exchange_func_u32 = func_id;
        }
    }
}

void EmitContext::DefineRescalingInput(const Info& info) {
    if (!info.uses_rescaling_uniform && info.input_attachment_mask == 0 &&
        info.write_tracking_slots == 0 && !info.uses_pointer_windows &&
        !Sirit::ValidId(bindless_index_pointer)) {
        return;
    }
    DefineRescalingInputPushConstant(info);
}

void EmitContext::DefineRescalingInputPushConstant(const Info& info) {
    boost::container::static_vector<Id, 7> members{};
    uint32_t member_index{0};

    rescaling_textures_type = TypeStridedArray(U32[1], NUM_TEXTURE_SCALING_WORDS, 4u);
    members.push_back(rescaling_textures_type);
    rescaling_textures_member_index = member_index++;

    rescaling_images_type = TypeStridedArray(U32[1], NUM_IMAGE_SCALING_WORDS, 4u);
    members.push_back(rescaling_images_type);
    rescaling_images_member_index = member_index++;

    if (stage != Stage::Compute) {
        members.push_back(F32[1]);
        rescaling_downfactor_member_index = member_index++;
    }
    const bool reads_attachments{stage == Stage::Fragment && Sirit::ValidId(input_attachment_type)};
    if (reads_attachments) {
        members.push_back(U32[1]);
        rescaling_attachment_reads_member_index = member_index++;
    }
    if (info.uses_render_area) {
        render_are_member_index = member_index++;
        members.push_back(F32[4]);
    }
    if (Sirit::ValidId(bindless_index_pointer)) {
        const Id slots_type{
            TypeStridedArray(U32[1], static_cast<uint32_t>(PointerWindowWords{}.size()), 4u)};
        bindless_member_index = member_index++;
        members.push_back(slots_type);
    }
    if (info.uses_pointer_windows) {
        const uint32_t window_stride{NUM_POINTER_WINDOW_WORDS * static_cast<uint32_t>(sizeof(uint32_t))};
        const Id windows_type{TypeStridedArray(U32[NUM_POINTER_WINDOW_WORDS],
                                               static_cast<uint32_t>(NUM_POINTER_WINDOWS),
                                               window_stride)};
        pointer_windows_member_index = member_index++;
        members.push_back(windows_type);
    }
    if (info.write_tracking_slots != 0) {
        // With one or two slots this is the type of the rescaling words
        const Id slots_type{TypeStridedArray(U32[1], info.write_tracking_slots * 2, 4u)};
        write_track_member_index = member_index++;
        members.push_back(slots_type);
    }
    const Id push_constant_struct{TypeStruct(std::span(members.data(), members.size()))};
    Decorate(push_constant_struct, spv::Decoration::Block);
    Name(push_constant_struct, "ResolutionInfo");

    MemberDecorate(push_constant_struct, rescaling_textures_member_index, spv::Decoration::Offset,
                   static_cast<uint32_t>(offsetof(RescalingLayout, rescaling_textures)));
    MemberName(push_constant_struct, rescaling_textures_member_index, "rescaling_textures");

    MemberDecorate(push_constant_struct, rescaling_images_member_index, spv::Decoration::Offset,
                   static_cast<uint32_t>(offsetof(RescalingLayout, rescaling_images)));
    MemberName(push_constant_struct, rescaling_images_member_index, "rescaling_images");

    if (stage != Stage::Compute) {
        MemberDecorate(push_constant_struct, rescaling_downfactor_member_index,
                       spv::Decoration::Offset,
                       static_cast<uint32_t>(offsetof(RescalingLayout, down_factor)));
        MemberName(push_constant_struct, rescaling_downfactor_member_index, "down_factor");
    }
    if (reads_attachments) {
        MemberDecorate(push_constant_struct, rescaling_attachment_reads_member_index,
                       spv::Decoration::Offset,
                       static_cast<uint32_t>(offsetof(RescalingLayout, attachment_reads)));
        MemberName(push_constant_struct, rescaling_attachment_reads_member_index,
                   "attachment_reads");
    }
    if (info.uses_render_area) {
        MemberDecorate(push_constant_struct, render_are_member_index, spv::Decoration::Offset,
                       RENDERAREA_LAYOUT_OFFSET);
        MemberName(push_constant_struct, render_are_member_index, "render_area");
    }
    if (Sirit::ValidId(bindless_index_pointer)) {
        MemberDecorate(push_constant_struct, bindless_member_index, spv::Decoration::Offset,
                       POINTER_WINDOWS_LAYOUT_OFFSET);
        MemberName(push_constant_struct, bindless_member_index, "texture_slots");
    }
    if (info.uses_pointer_windows) {
        MemberDecorate(push_constant_struct, pointer_windows_member_index, spv::Decoration::Offset,
                       POINTER_WINDOWS_LAYOUT_OFFSET);
        MemberName(push_constant_struct, pointer_windows_member_index, "pointer_windows");
    }
    if (info.write_tracking_slots != 0) {
        MemberDecorate(push_constant_struct, write_track_member_index, spv::Decoration::Offset,
                       WRITE_TRACK_OFFSET);
        MemberName(push_constant_struct, write_track_member_index, "write_track");
    }
    const Id pointer_type{TypePointer(spv::StorageClass::PushConstant, push_constant_struct)};
    rescaling_push_constants = AddGlobalVariable(pointer_type, spv::StorageClass::PushConstant);
    if (info.uses_render_area) {
        render_area_push_constant = rescaling_push_constants;
    }
    Name(rescaling_push_constants, "rescaling_push_constants");
}

void EmitContext::DefineWriteTrackingBitmap(const Info& info, uint32_t& binding) {
    if (info.write_tracking_slots == 0) {
        return;
    }
    // Slots follow the descriptor order of written buffers, as the host fills them
    uint32_t slot{};
    for (size_t index = 0; index < info.storage_buffers_descriptors.size(); ++index) {
        if (info.storage_buffers_descriptors[index].is_written) {
            ssbo_write_slots[index] = slot++;
        }
    }
    image_buffer_write_slots.resize(info.image_buffer_descriptors.size());
    for (size_t index = 0; index < info.image_buffer_descriptors.size(); ++index) {
        if (info.image_buffer_descriptors[index].is_written) {
            image_buffer_write_slots[index] = slot++;
        }
    }
    const spv::StorageClass storage = spv::StorageClass::StorageBuffer;
    const Id array = TypeStridedArray(U32[1], WRITE_TRACK_WORDS, 4U);
    const Id block = TypeBlock(array);
    write_track_bitmap = AddGlobalVariable(TypePointer(storage, block), storage);
    write_track_bitmap_element = TypePointer(storage, U32[1]);
    Decorate(write_track_bitmap, spv::Decoration::DescriptorSet, descriptor_set);
    Decorate(write_track_bitmap, spv::Decoration::Binding, binding++);
    Name(write_track_bitmap, "write_track_bitmap");
}

void EmitContext::DefineWriteTrackingFunction(const Info& info) {
    if (info.write_tracking_slots == 0) {
        return;
    }
    // (slot, offset in texels, size in texels): sets the bits of the first and last page written.
    // Called after every tracked write: inlined at each call site it multiplies the work of the
    // Metal compiler, and compute pipelines block the GPU queue while they compile.
    const spv::FunctionControlMask function_control = profile.avoid_global_memory_helper_inlining &&
                                          stage == Stage::Compute
                                      ? spv::FunctionControlMask::DontInline
                                      : spv::FunctionControlMask::MaskNone;
    const Id func_type{TypeFunction(void_id, U32[1], U32[1], U32[1])};
    const Id func{OpFunction(void_id, function_control, func_type)};
    const Id slot{OpFunctionParameter(U32[1])};
    const Id offset{OpFunctionParameter(U32[1])};
    const Id size{OpFunctionParameter(U32[1])};
    AddLabel();
    const Id push_u32{TypePointer(spv::StorageClass::PushConstant, U32[1])};
    const Id member{Const(write_track_member_index)};
    const Id first_word{OpShiftLeftLogical(U32[1], slot, Const(1U))};
    const Id second_word{OpIAdd(U32[1], first_word, Const(1U))};
    const Id first_page{
        OpLoad(U32[1], OpAccessChain(push_u32, rescaling_push_constants, member, first_word))};
    const Id packed{
        OpLoad(U32[1], OpAccessChain(push_u32, rescaling_push_constants, member, second_word))};
    // A selection merge must directly precede its branch: compute each condition before it
    const Id enabled{OpINotEqual(U1, first_page, Const(WRITE_TRACK_DISABLED))};
    const Id enabled_label{OpLabel()};
    const Id end_label{OpLabel()};
    OpSelectionMerge(end_label, spv::SelectionControlMask::MaskNone);
    OpBranchConditional(enabled, enabled_label, end_label);

    AddLabel(enabled_label);
    const Id shift{OpShiftRightLogical(U32[1], packed, Const(16U))};
    const Id begin{OpIAdd(U32[1], OpBitwiseAnd(U32[1], packed, Const(0xffffU)),
                          OpShiftLeftLogical(U32[1], offset, shift))};
    const Id last{OpIAdd(U32[1], begin,
                         OpISub(U32[1], OpShiftLeftLogical(U32[1], size, shift), Const(1U)))};
    const auto mark{[&](Id byte) {
        const Id page{OpIAdd(U32[1], first_page,
                             OpShiftRightLogical(U32[1], byte, Const(WRITE_TRACK_PAGE_BITS)))};
        const Id word{OpBitwiseAnd(U32[1], OpShiftRightLogical(U32[1], page, Const(5U)),
                                   Const(WRITE_TRACK_WORDS - 1))};
        const Id bit{OpShiftLeftLogical(U32[1], Const(1U), OpBitwiseAnd(U32[1], page, Const(31U)))};
        const Id pointer{
            OpAccessChain(write_track_bitmap_element, write_track_bitmap, u32_zero_value, word)};
        // Most stores find their page already marked: skip the atomic then
        const Id is_clear{
            OpIEqual(U1,
                     OpBitwiseAnd(U32[1],
                                  OpAtomicLoad(U32[1], pointer,
                                               Const(static_cast<uint32_t>(spv::Scope::Device)),
                                               u32_zero_value),
                                  bit),
                     u32_zero_value)};
        const Id set_label{OpLabel()};
        const Id merge_label{OpLabel()};
        static const bool temp_always_or = std::getenv("NXEMU_TRACK_ALWAYS_OR") != nullptr; // TEMP
        OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
        OpBranchConditional(temp_always_or ? true_value : is_clear, set_label, merge_label);
        AddLabel(set_label);
        OpAtomicOr(U32[1], pointer, Const(static_cast<uint32_t>(spv::Scope::Device)), u32_zero_value,
                   bit);
        OpBranch(merge_label);
        AddLabel(merge_label);
    }};
    mark(begin);
    // Most writes fit in one page
    const Id spans{
        OpINotEqual(U1, OpShiftRightLogical(U32[1], begin, Const(WRITE_TRACK_PAGE_BITS)),
                    OpShiftRightLogical(U32[1], last, Const(WRITE_TRACK_PAGE_BITS)))};
    const Id spans_label{OpLabel()};
    const Id spans_merge_label{OpLabel()};
    OpSelectionMerge(spans_merge_label, spv::SelectionControlMask::MaskNone);
    OpBranchConditional(spans, spans_label, spans_merge_label);
    AddLabel(spans_label);
    mark(last);
    OpBranch(spans_merge_label);
    AddLabel(spans_merge_label);
    OpBranch(end_label);

    AddLabel(end_label);
    OpReturn();
    OpFunctionEnd();
    track_write_func = func;
}

void EmitContext::DefineInputAttachments(const Info& info, uint32_t& binding) {
    if (stage != Stage::Fragment || info.input_attachment_mask == 0) {
        return;
    }
    AddCapability(spv::Capability::InputAttachment);
    input_attachment_type =
        TypeImage(F32[1], spv::Dim::SubpassData, 0, false, false, 2, spv::ImageFormat::Unknown);
    const Id pointer_type{TypePointer(spv::StorageClass::UniformConstant, input_attachment_type)};
    for (uint32_t index = 0; index < input_attachments.size(); ++index) {
        if (((info.input_attachment_mask >> index) & 1) == 0) {
            continue;
        }
        const Id id{AddGlobalVariable(pointer_type, spv::StorageClass::UniformConstant)};
        Decorate(id, spv::Decoration::Binding, binding++);
        Decorate(id, spv::Decoration::DescriptorSet, descriptor_set);
        Decorate(id, spv::Decoration::InputAttachmentIndex, index);
        Name(id, fmt::format("attachment{}", index));
        input_attachments[index] = id;
    }
    uint32_t slot{};
    for (size_t index = 0; index < info.texture_descriptors.size(); ++index) {
        if (info.texture_descriptors[index].pixel_local_read != PixelLocalRead::None) {
            textures[index].attachment_read_slot = slot++;
        }
    }
}

void EmitContext::DefineRenderArea(const Info& info) {
    if (!info.uses_render_area || Sirit::ValidId(render_area_push_constant)) {
        return;
    }

    boost::container::static_vector<Id, 1> members{};
    uint32_t member_index{0};

    members.push_back(F32[4]);
    render_are_member_index = member_index++;

    const Id push_constant_struct{TypeStruct(std::span(members.data(), members.size()))};
    Decorate(push_constant_struct, spv::Decoration::Block);
    Name(push_constant_struct, "RenderAreaInfo");

    MemberDecorate(push_constant_struct, render_are_member_index, spv::Decoration::Offset,
                   RENDERAREA_LAYOUT_OFFSET);
    MemberName(push_constant_struct, render_are_member_index, "render_area");

    const Id pointer_type{TypePointer(spv::StorageClass::PushConstant, push_constant_struct)};
    render_area_push_constant = AddGlobalVariable(pointer_type, spv::StorageClass::PushConstant);
    Name(render_area_push_constant, "render_area_push_constants");
}

void EmitContext::DefineConstantBuffers(const Info& info, uint32_t& binding) {
    if (info.constant_buffer_descriptors.empty()) {
        return;
    }
    if (!profile.SupportsUniformBufferDescriptorAliasing()) {
        DefineConstBuffers(*this, info, &UniformDefinitions::U32x4, binding, U32[4], 'u',
                           sizeof(uint32_t[4]));
        for (const ConstantBufferDescriptor& desc : info.constant_buffer_descriptors) {
            binding += desc.count;
        }
        return;
    }
    IR::Type types{info.used_constant_buffer_types | info.used_indirect_cbuf_types};
    if (True(types & IR::Type::U8)) {
        if (profile.support_int8) {
            DefineConstBuffers(*this, info, &UniformDefinitions::U8, binding, U8, 'u', sizeof(uint8_t));
            DefineConstBuffers(*this, info, &UniformDefinitions::S8, binding, S8, 's', sizeof(int8_t));
        } else {
            types |= IR::Type::U32;
        }
    }
    if (True(types & IR::Type::U16)) {
        if (profile.support_int16) {
            DefineConstBuffers(*this, info, &UniformDefinitions::U16, binding, U16, 'u',
                               sizeof(uint16_t));
            DefineConstBuffers(*this, info, &UniformDefinitions::S16, binding, S16, 's',
                               sizeof(int16_t));
        } else {
            types |= IR::Type::U32;
        }
    }
    if (True(types & IR::Type::U32)) {
        DefineConstBuffers(*this, info, &UniformDefinitions::U32, binding, U32[1], 'u',
                           sizeof(uint32_t));
    }
    if (True(types & IR::Type::F32)) {
        DefineConstBuffers(*this, info, &UniformDefinitions::F32, binding, F32[1], 'f',
                           sizeof(float));
    }
    if (True(types & IR::Type::U32x2)) {
        DefineConstBuffers(*this, info, &UniformDefinitions::U32x2, binding, U32[2], 'u',
                           sizeof(uint32_t[2]));
    }
    binding += static_cast<uint32_t>(info.constant_buffer_descriptors.size());
}

void EmitContext::DefineHalfMatrixFunction(const Info& info) {
    if (!info.uses_half_matrix) {
        return;
    }
    // A loop over the four column pairs of a K = 8 step, kept a loop (DontUnroll): unrolled, the
    // 192 steps of a network shader are too large for some drivers to compile (Turnip runs out of
    // memory). Each turn j adds, to each of the four sums, the products for k = 2 j and 2 j + 1
    // in that order, the order of the unrolled form.
    const Id func_type{TypeFunction(F32[4], U32[1], U32[1], U32[1], F32[4])};
    half_matrix_step_func = OpFunction(F32[4], spv::FunctionControlMask::MaskNone, func_type);
    const Id a_rows_low{OpFunctionParameter(U32[1])};
    const Id a_rows_high{OpFunctionParameter(U32[1])};
    const Id b_word{OpFunctionParameter(U32[1])};
    const Id initial_sums{OpFunctionParameter(F32[4])};
    AddLabel();
    const Id counter{AddLocalVariable(TypePointer(spv::StorageClass::Function, U32[1]),
                                      spv::StorageClass::Function)};
    const Id sums{AddLocalVariable(TypePointer(spv::StorageClass::Function, F32[4]),
                                   spv::StorageClass::Function)};
    const Id lane{EmitLaneId(*this)};
    const Id group_lane{OpBitwiseAnd(U32[1], lane, Const(~3u))};                        // 4 g
    const Id b_lane{OpShiftLeftLogical(U32[1], OpBitwiseAnd(U32[1], lane, Const(3u)), Const(3u))}; // 8 t
    OpStore(counter, u32_zero_value);
    OpStore(sums, initial_sums);
    const Id header{OpLabel()};
    const Id body{OpLabel()};
    const Id continue_block{OpLabel()};
    const Id merge{OpLabel()};
    OpBranch(header);
    AddLabel(header);
    const Id j{OpLoad(U32[1], counter)};
    const Id more{OpULessThan(U1, j, Const(4u))};
    OpLoopMerge(merge, continue_block, spv::LoopControlMask::DontUnroll);
    OpBranchConditional(more, body, merge);
    AddLabel(body);
    const auto halves = [&](Id value, Id source_lane) {
        return OpUnpackHalf2x16(F32[2], ShuffleGuestLane(*this, value, source_lane));
    };
    const Id a_lane{OpIAdd(U32[1], group_lane, j)};
    const std::array<Id, 2> rows{halves(a_rows_low, a_lane), halves(a_rows_high, a_lane)};
    const std::array<Id, 2> columns{halves(b_word, OpIAdd(U32[1], b_lane, j)),
                                    halves(b_word, OpIAdd(U32[1], b_lane, OpIAdd(U32[1], j, Const(4u))))};
    const Id old_sums{OpLoad(F32[4], sums)};
    std::array<Id, 4> new_sums;
    for (uint32_t i = 0; i < 4; ++i) {
        const Id row{rows[i / 2]};
        const Id column{columns[i % 2]};
        Id sum{OpCompositeExtract(F32[1], old_sums, i)};
        for (uint32_t k = 0; k < 2; ++k) {
            sum = OpFma(F32[1], OpCompositeExtract(F32[1], row, k), OpCompositeExtract(F32[1], column, k), sum);
        }
        new_sums[i] = sum;
    }
    OpStore(sums, OpCompositeConstruct(F32[4], new_sums[0], new_sums[1], new_sums[2], new_sums[3]));
    OpBranch(continue_block);
    AddLabel(continue_block);
    OpStore(counter, OpIAdd(U32[1], j, Const(1u)));
    OpBranch(header);
    AddLabel(merge);
    OpReturnValue(OpLoad(F32[4], sums));
    OpFunctionEnd();
}

void EmitContext::DefineConstantBufferIndirectFunctions(const Info& info) {
    if (!info.uses_cbuf_indirect) {
        return;
    }
    const auto make_accessor{[&](Id buffer_type, Id UniformDefinitions::*member_ptr) {
        const Id func_type{TypeFunction(buffer_type, U32[1], U32[1])};
        const Id func{OpFunction(buffer_type, spv::FunctionControlMask::MaskNone, func_type)};
        const Id binding{OpFunctionParameter(U32[1])};
        const Id offset{OpFunctionParameter(U32[1])};

        AddLabel();

        const Id merge_label{OpLabel()};
        const Id uniform_type{uniform_types.*member_ptr};

        std::array<Id, Info::MAX_INDIRECT_CBUFS> buf_labels;
        std::array<Sirit::Literal, Info::MAX_INDIRECT_CBUFS> buf_literals;
        for (uint32_t i = 0; i < Info::MAX_INDIRECT_CBUFS; i++) {
            buf_labels[i] = OpLabel();
            buf_literals[i] = Sirit::Literal{i};
        }
        OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
        OpSwitch(binding, buf_labels[0], buf_literals, buf_labels);
        for (uint32_t i = 0; i < Info::MAX_INDIRECT_CBUFS; i++) {
            AddLabel(buf_labels[i]);
            const Id cbuf{cbufs[i].*member_ptr};
            const Id access_chain{OpAccessChain(uniform_type, cbuf, u32_zero_value, offset)};
            const Id result{OpLoad(buffer_type, access_chain)};
            OpReturnValue(result);
        }
        AddLabel(merge_label);
        OpUnreachable();
        OpFunctionEnd();
        return func;
    }};
    IR::Type types{info.used_indirect_cbuf_types};
    bool supports_aliasing = profile.SupportsUniformBufferDescriptorAliasing();
    if (supports_aliasing && True(types & IR::Type::U8)) {
        load_const_func_u8 = make_accessor(U8, &UniformDefinitions::U8);
    }
    if (supports_aliasing && True(types & IR::Type::U16)) {
        load_const_func_u16 = make_accessor(U16, &UniformDefinitions::U16);
    }
    if (supports_aliasing && True(types & IR::Type::F32)) {
        load_const_func_f32 = make_accessor(F32[1], &UniformDefinitions::F32);
    }
    if (supports_aliasing && True(types & IR::Type::U32)) {
        load_const_func_u32 = make_accessor(U32[1], &UniformDefinitions::U32);
    }
    if (supports_aliasing && True(types & IR::Type::U32x2)) {
        load_const_func_u32x2 = make_accessor(U32[2], &UniformDefinitions::U32x2);
    }
    if (!supports_aliasing || True(types & IR::Type::U32x4)) {
        load_const_func_u32x4 = make_accessor(U32[4], &UniformDefinitions::U32x4);
    }
}

void EmitContext::FindReadOnlyStorageBuffers(const IR::Program& program) {
    ssbo_read_only.fill(false);
    // Flat SSBO index (as storage instructions name it) to its descriptor's first index
    std::array<uint32_t, Info::MAX_SSBOS> first_of{};
    uint32_t flat{};
    for (const StorageBufferDescriptor& desc : program.info.storage_buffers_descriptors) {
        for (uint32_t i = 0; i < desc.count && flat + i < Info::MAX_SSBOS; ++i) {
            first_of[flat + i] = flat;
        }
        if (!desc.is_written && flat < Info::MAX_SSBOS) {
            ssbo_read_only[flat] = true;
        }
        flat += desc.count;
    }
    // The descriptors already say which buffers are written. Check the program as well, so a
    // buffer some later pass writes is never declared read-only.
    for (const IR::Block* const block : program.blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            if (!IsStorageWrite(inst.GetOpcode())) {
                continue;
            }
            const IR::Value binding{inst.Arg(0)};
            if (!binding.IsImmediate()) {
                ssbo_read_only.fill(false);
                return;
            }
            const uint32_t index{binding.U32()};
            if (index < flat && index < Info::MAX_SSBOS) {
                ssbo_read_only[first_of[index]] = false;
            }
        }
    }
}

void EmitContext::DefineStorageBuffers(const Info& info, uint32_t& binding) {
    if (info.storage_buffers_descriptors.empty()) {
        return;
    }
    AddExtension("SPV_KHR_storage_buffer_storage_class");

    IR::Type used_types{profile.support_descriptor_aliasing ? info.used_storage_buffer_types
                                                            : IR::Type::U32};
    if (atomic64_add_reduction_buffers.any()) {
        used_types |= IR::Type::U32;
    }
    native_f32_add = info.uses_atomic_f32_add && profile.support_float32_atomic_add &&
                     profile.support_descriptor_aliasing;
    if (native_f32_add) {
        used_types |= IR::Type::F32;
    }
    // Narrow accesses emulated with 32-bit loads/CAS need a U32 descriptor alias.
    if ((!profile.SupportsNativeStorage8Bit() && True(used_types & IR::Type::U8)) ||
        (!profile.SupportsNativeStorage16Bit() && True(used_types & IR::Type::U16))) {
        used_types |= IR::Type::U32;
    }
    if (profile.SupportsNativeStorage8Bit() && True(used_types & IR::Type::U8)) {
        DefineSsbos(*this, storage_types.U8, &StorageDefinitions::U8, info, binding, U8,
                    sizeof(uint8_t));
        DefineSsbos(*this, storage_types.S8, &StorageDefinitions::S8, info, binding, S8,
                    sizeof(uint8_t));
    }
    if (profile.SupportsNativeStorage16Bit() && True(used_types & IR::Type::U16)) {
        DefineSsbos(*this, storage_types.U16, &StorageDefinitions::U16, info, binding, U16,
                    sizeof(uint16_t));
        DefineSsbos(*this, storage_types.S16, &StorageDefinitions::S16, info, binding, S16,
                    sizeof(uint16_t));
    }
    if (True(used_types & IR::Type::U32)) {
        DefineSsbos(*this, storage_types.U32, &StorageDefinitions::U32, info, binding, U32[1],
                    sizeof(uint32_t));
    }
    if (True(used_types & IR::Type::F32)) {
        DefineSsbos(*this, storage_types.F32, &StorageDefinitions::F32, info, binding, F32[1],
                    sizeof(float));
    }
    if (True(used_types & IR::Type::U64)) {
        DefineSsbos(*this, storage_types.U64, &StorageDefinitions::U64, info, binding, U64,
                    sizeof(uint64_t));
    }
    if (True(used_types & IR::Type::U32x2)) {
        DefineSsbos(*this, storage_types.U32x2, &StorageDefinitions::U32x2, info, binding, U32[2],
                    sizeof(uint32_t[2]));
    }
    if (True(used_types & IR::Type::U32x4)) {
        DefineSsbos(*this, storage_types.U32x4, &StorageDefinitions::U32x4, info, binding, U32[4],
                    sizeof(uint32_t[4]));
    }
    for (const StorageBufferDescriptor& desc : info.storage_buffers_descriptors) {
        binding += desc.count;
    }
    const bool needs_function{
        info.uses_global_increment || info.uses_global_decrement ||
        (info.uses_atomic_f32_add && !native_f32_add) ||
        info.uses_atomic_f16x2_add || info.uses_atomic_f16x2_min || info.uses_atomic_f16x2_max ||
        info.uses_atomic_f32x2_add || info.uses_atomic_f32x2_min || info.uses_atomic_f32x2_max};
    if (needs_function) {
        AddCapability(spv::Capability::VariablePointersStorageBuffer);
    }
    if (info.uses_global_increment) {
        increment_cas_ssbo = CasLoop(*this, Operation::Increment, storage_types.U32.array,
                                     storage_types.U32.element, U32[1], U32[1], spv::Scope::Device);
    }
    if (info.uses_global_decrement) {
        decrement_cas_ssbo = CasLoop(*this, Operation::Decrement, storage_types.U32.array,
                                     storage_types.U32.element, U32[1], U32[1], spv::Scope::Device);
    }
    if (info.uses_atomic_f32_add && !native_f32_add) {
        f32_add_cas = CasLoop(*this, Operation::FPAdd, storage_types.U32.array,
                              storage_types.U32.element, F32[1], U32[1], spv::Scope::Device);
    }
    if (info.uses_atomic_f16x2_add) {
        f16x2_add_cas = CasLoop(*this, Operation::FPAdd, storage_types.U32.array,
                                storage_types.U32.element, F16[2], F16[2], spv::Scope::Device);
    }
    if (info.uses_atomic_f16x2_min) {
        f16x2_min_cas = CasLoop(*this, Operation::FPMin, storage_types.U32.array,
                                storage_types.U32.element, F16[2], F16[2], spv::Scope::Device);
    }
    if (info.uses_atomic_f16x2_max) {
        f16x2_max_cas = CasLoop(*this, Operation::FPMax, storage_types.U32.array,
                                storage_types.U32.element, F16[2], F16[2], spv::Scope::Device);
    }
    if (info.uses_atomic_f32x2_add) {
        f32x2_add_cas = CasLoop(*this, Operation::FPAdd, storage_types.U32.array,
                                storage_types.U32.element, F32[2], F32[2], spv::Scope::Device);
    }
    if (info.uses_atomic_f32x2_min) {
        f32x2_min_cas = CasLoop(*this, Operation::FPMin, storage_types.U32.array,
                                storage_types.U32.element, F32[2], F32[2], spv::Scope::Device);
    }
    if (info.uses_atomic_f32x2_max) {
        f32x2_max_cas = CasLoop(*this, Operation::FPMax, storage_types.U32.array,
                                storage_types.U32.element, F32[2], F32[2], spv::Scope::Device);
    }
}

void EmitContext::DefineTextureBuffers(const Info& info, uint32_t& binding) {
    if (info.texture_buffer_descriptors.empty()) {
        return;
    }
    const spv::ImageFormat format{spv::ImageFormat::Unknown};
    texture_buffers.reserve(info.texture_buffer_descriptors.size());
    for (const TextureBufferDescriptor& desc : info.texture_buffer_descriptors) {
        const uint32_t views{profile.texel_buffer_size_view ? desc.count * 2 : desc.count};
        const Id image_type{TypeImage(TexelComponentType(*this, desc.numeric_type),
                                      spv::Dim::Buffer, 0U, false, false, 1, format)};
        const Id type{TypePointer(spv::StorageClass::UniformConstant, image_type)};
        const Id array_type{DescType(*this, image_type, type, views)};
        const Id id{AddGlobalVariable(array_type, spv::StorageClass::UniformConstant)};
        Decorate(id, spv::Decoration::Binding, binding);
        Decorate(id, spv::Decoration::DescriptorSet, descriptor_set);
        Name(id, NameOf(stage, desc, "texbuf"));
        texture_buffers.push_back({
            .id = id,
            .image_type = image_type,
            .count = desc.count,
            .numeric_type = desc.numeric_type,
        });
        ++binding;
    }
}

Id EmitContext::TexelBufferView(Id descriptor, Id image_type, Id element) {
    const Id pointer_type{TypePointer(spv::StorageClass::UniformConstant, image_type)};
    return OpAccessChain(pointer_type, descriptor, element);
}

Id EmitContext::TexelBufferCoord(Id coords, Id image, Id size_image) {
    // The view that is read starts with the elements before the range the guest bound: their
    // count is the difference of the sizes of both views
    const Id size{OpImageQuerySize(U32[1], image)};
    const Id guest_size{OpImageQuerySize(U32[1], size_image)};
    const Id shifted{OpIAdd(U32[1], coords, OpISub(U32[1], size, guest_size))};
    // A coordinate outside the guest range, negative ones included, would otherwise wrap into
    // those leading elements: send it past the end of the view, where the access is out of bounds
    return OpSelect(U32[1], OpULessThan(U1, coords, guest_size), shifted, size);
}

void EmitContext::DefineImageBuffers(const Info& info, uint32_t& binding) {
    image_buffers.reserve(info.image_buffer_descriptors.size());
    for (const ImageBufferDescriptor& desc : info.image_buffer_descriptors) {
        if (desc.count != 1) {
            throw NotImplementedException("Array of image buffers");
        }
        const spv::ImageFormat format{GetImageFormat(desc.format)};
        const StorageSampledType type{SampledTypeOf(desc.format, desc.is_integer, false)};
        const Id sampled_type{type.is_signed ? S32[1] : type.is_integer ? U32[1] : F32[1]};
        const Id image_type{
            TypeImage(sampled_type, spv::Dim::Buffer, false, false, false, 2, format)};
        // Added with the type: a texel buffer only read, or a typed one, needs them as well
        AddCapability(spv::Capability::ImageBuffer);
        if (IsExtendedStorageFormat(desc.format)) {
            AddCapability(spv::Capability::StorageImageExtendedFormats);
        }
        const Id pointer_type{TypePointer(spv::StorageClass::UniformConstant, image_type)};
        const Id variable_type{
            DescType(*this, image_type, pointer_type, profile.texel_buffer_size_view ? 2U : 1U)};
        const Id id{AddGlobalVariable(variable_type, spv::StorageClass::UniformConstant)};
        Decorate(id, spv::Decoration::Binding, binding);
        Decorate(id, spv::Decoration::DescriptorSet, descriptor_set);
        Name(id, NameOf(stage, desc, "imgbuf"));
        image_buffers.push_back({
            .id = id,
            .image_type = image_type,
            .count = desc.count,
            .is_integer = type.is_integer,
            .is_signed = type.is_signed,
        });
        ++binding;
    }
}

void EmitContext::DefineTextures(const Info& info, uint32_t& binding, uint32_t& scaling_index,
                                 uint32_t& table_binding) {
    textures.reserve(info.texture_descriptors.size());
    for (const TextureDescriptor& desc : info.texture_descriptors) {
        const Id image_type{ImageType(*this, desc)};
        const Id sampled_type{TypeSampledImage(image_type)};
        // Direct descriptors hold images that are combined with a runtime sampler when used.
        const Id element_type{desc.is_direct ? image_type : sampled_type};
        const Id pointer_type{TypePointer(spv::StorageClass::UniformConstant, element_type)};
        const Id desc_type{DescType(*this, element_type, pointer_type, desc.count)};
        const Id id{AddGlobalVariable(desc_type, spv::StorageClass::UniformConstant)};
        // Texture tables are kept in their own set, the host reuses it between draws.
        const bool in_table_set{desc.is_direct || desc.in_table_set};
        Decorate(id, spv::Decoration::Binding, in_table_set ? table_binding++ : binding++);
        Decorate(id, spv::Decoration::DescriptorSet, descriptor_set + uint32_t(in_table_set));
        Name(id, NameOf(stage, desc, "tex"));
        textures.push_back({
            .id = id,
            .sampled_type = sampled_type,
            .pointer_type = pointer_type,
            .image_type = image_type,
            .count = desc.count,
            .is_multisample = desc.is_multisample,
            .is_direct = desc.is_direct,
            .numeric_type = desc.numeric_type,
        });
        ++scaling_index;
    }
    if (info.uses_atomic_image_u32) {
        image_u32 = TypePointer(spv::StorageClass::Image, U32[1]);
    }
}

void EmitContext::DefineBindlessTextures(const Info& info, uint32_t& scaling_index, uint32_t& index) {
    if (info.texture_descriptors.empty()) {
        return;
    }
    textures.reserve(info.texture_descriptors.size());
    bindless_index_pointer = TypePointer(spv::StorageClass::PushConstant, U32[1]);
    bindless_sampler_type = TypeSampler();
    bindless_sampler_pointer = TypePointer(spv::StorageClass::UniformConstant, bindless_sampler_type);
    bindless_samplers = AddGlobalVariable(
        TypePointer(spv::StorageClass::UniformConstant, TypeRuntimeArray(bindless_sampler_type)),
        spv::StorageClass::UniformConstant);
    Decorate(bindless_samplers, spv::Decoration::DescriptorSet, 0U);
    Decorate(bindless_samplers, spv::Decoration::Binding, BINDLESS_SAMPLER_BINDING);
    Name(bindless_samplers, "bindless_samplers");
    // One variable per image type: a depth and a color type can view the same array
    std::vector<std::pair<uint32_t, Id>> arrays;
    for (const TextureDescriptor& desc : info.texture_descriptors) {
        const Id image_type{ImageType(*this, desc)};
        const Id sampled_type{TypeSampledImage(image_type)};
        const Id pointer_type{TypePointer(spv::StorageClass::UniformConstant, image_type)};
        Id images{};
        for (const std::pair<uint32_t, Id>& array : arrays) {
            if (array.first == image_type.value) {
                images = array.second;
            }
        }
        if (!Sirit::ValidId(images)) {
            images = AddGlobalVariable(
                TypePointer(spv::StorageClass::UniformConstant, TypeRuntimeArray(image_type)),
                spv::StorageClass::UniformConstant);
            Decorate(images, spv::Decoration::DescriptorSet, 0U);
            Decorate(images, spv::Decoration::Binding,
                     BindlessImageBinding(desc.type, desc.is_multisample));
            Name(images, fmt::format("bindless_images{}", arrays.size()));
            arrays.emplace_back(image_type.value, images);
        }
        textures.push_back({
            .id = Id{},
            .sampled_type = sampled_type,
            .pointer_type = pointer_type,
            .image_type = image_type,
            .count = desc.count,
            .is_multisample = desc.is_multisample,
            .is_direct = false,
            .is_bindless = true,
            .bindless_index = index,
            .bindless_images = images,
            .numeric_type = desc.numeric_type,
        });
        index += desc.count;
        ++scaling_index;
    }
    uses_runtime_descriptor_array = true;
    if (info.uses_atomic_image_u32) {
        image_u32 = TypePointer(spv::StorageClass::Image, U32[1]);
    }
}

void EmitContext::DefineRuntimeSamplers(const Info& info, uint32_t& table_binding) {
    if (info.runtime_sampler_count == 0) {
        return;
    }
    runtime_sampler_type = TypeSampler();
    runtime_sampler_pointer = TypePointer(spv::StorageClass::UniformConstant, runtime_sampler_type);
    runtime_samplers_linked = info.runtime_samplers_linked;
    const Id array_type{TypeArray(runtime_sampler_type, Const(info.runtime_sampler_count))};
    runtime_samplers = AddGlobalVariable(
        TypePointer(spv::StorageClass::UniformConstant, array_type),
        spv::StorageClass::UniformConstant);
    Decorate(runtime_samplers, spv::Decoration::Binding, table_binding++);
    Decorate(runtime_samplers, spv::Decoration::DescriptorSet, descriptor_set + 1U);
    Name(runtime_samplers, "runtime_samplers");
}

void EmitContext::DefineImages(const Info& info, uint32_t& binding, uint32_t& scaling_index) {
    images.reserve(info.image_descriptors.size());
    for (const ImageDescriptor& desc : info.image_descriptors) {
        const StorageSampledType type{SampledTypeOf(desc.format, desc.is_integer, desc.is_signed)};
        const Id sampled_type{type.is_signed ? S32[1] : type.is_integer ? U32[1] : F32[1]};
        const Id image_type{ImageType(*this, desc, sampled_type)};
        // Capabilities go with the declared type: dead code elimination can remove every
        // instruction that uses a descriptor, which stays declared
        if (desc.type == TextureType::Color1D || desc.type == TextureType::ColorArray1D) {
            AddCapability(spv::Capability::Image1D);
        }
        if (IsExtendedStorageFormat(desc.format)) {
            AddCapability(spv::Capability::StorageImageExtendedFormats);
        }
        const Id pointer_type{TypePointer(spv::StorageClass::UniformConstant, image_type)};
        const Id desc_type{DescType(*this, image_type, pointer_type, desc.count)};
        const Id id{AddGlobalVariable(desc_type, spv::StorageClass::UniformConstant)};
        Decorate(id, spv::Decoration::Binding, binding);
        Decorate(id, spv::Decoration::DescriptorSet, descriptor_set);
        Name(id, NameOf(stage, desc, "img"));
        images.push_back({
            .id = id,
            .image_type = image_type,
            .pointer_type = pointer_type,
            .count = desc.count,
            .is_integer = type.is_integer,
            .is_signed = type.is_signed,
            .is_direct = desc.is_direct,
        });
        ++binding;
        ++scaling_index;
    }
}

void EmitContext::DefineInputs(const IR::Program& program) {
    const Info& info{program.info};
    const VaryingState loads{info.loads.mask | info.passthrough.mask};

    if (info.uses_workgroup_id) {
        workgroup_id = DefineInput(*this, U32[3], false, spv::BuiltIn::WorkgroupId);
    }
    if (info.uses_local_invocation_id) {
        local_invocation_id = DefineInput(*this, U32[3], false, spv::BuiltIn::LocalInvocationId);
    }
    if (info.uses_invocation_id) {
        invocation_id = DefineInput(*this, U32[1], false, spv::BuiltIn::InvocationId);
    }
    if (info.uses_invocation_info &&
        (stage == Shader::Stage::TessellationControl || stage == Shader::Stage::TessellationEval)) {
        patch_vertices_in = DefineInput(*this, U32[1], false, spv::BuiltIn::PatchVertices);
    }
    if (info.uses_sample_id) {
        sample_id = DefineIntegerInput(*this, U32[1], spv::BuiltIn::SampleId);
    }
    if (info.uses_is_helper_invocation) {
        is_helper_invocation = DefineInput(*this, U1, false, spv::BuiltIn::HelperInvocation);
    }
    if (info.uses_subgroup_mask && !single_lane_subgroup) {
        subgroup_mask_eq = DefineIntegerInput(*this, U32[4], spv::BuiltIn::SubgroupEqMaskKHR);
        subgroup_mask_lt = DefineIntegerInput(*this, U32[4], spv::BuiltIn::SubgroupLtMaskKHR);
        subgroup_mask_le = DefineIntegerInput(*this, U32[4], spv::BuiltIn::SubgroupLeMaskKHR);
        subgroup_mask_gt = DefineIntegerInput(*this, U32[4], spv::BuiltIn::SubgroupGtMaskKHR);
        subgroup_mask_ge = DefineIntegerInput(*this, U32[4], spv::BuiltIn::SubgroupGeMaskKHR);
    }
    if (!single_lane_subgroup &&
        (info.uses_fswzadd || info.uses_subgroup_invocation_id || info.uses_subgroup_shuffles ||
         (profile.warp_size_potentially_larger_than_guest &&
          (info.uses_subgroup_vote || info.uses_subgroup_mask)))) {
        AddCapability(spv::Capability::GroupNonUniform);
        subgroup_local_invocation_id =
            DefineIntegerInput(*this, U32[1], spv::BuiltIn::SubgroupLocalInvocationId);
    }
    if (info.uses_fswzadd) {
        const Id f32_one{Const(1.0f)};
        const Id f32_minus_one{Const(-1.0f)};
        const Id f32_zero{Const(0.0f)};
        fswzadd_lut_a = ConstantComposite(F32[4], f32_minus_one, f32_one, f32_minus_one, f32_zero);
        fswzadd_lut_b =
            ConstantComposite(F32[4], f32_minus_one, f32_minus_one, f32_one, f32_minus_one);
    }
    if (loads[IR::Attribute::PrimitiveId]) {
        primitive_id = DefineIntegerInput(*this, U32[1], spv::BuiltIn::PrimitiveId);
    }
    if (loads[IR::Attribute::Layer]) {
        AddCapability(spv::Capability::Geometry);
        layer = DefineIntegerInput(*this, U32[1], spv::BuiltIn::Layer);
    }
    // The alpha-to-coverage dither reads the pixel position. Without an alpha output the coverage
    // is undefined and is left to the host.
    alpha_to_coverage_dither = stage == Stage::Fragment && runtime_info.alpha_to_coverage_dither &&
                               info.stores_frag_alpha[0];
    if (loads.AnyComponent(IR::Attribute::PositionX) || alpha_to_coverage_dither) {
        const bool is_fragment{stage == Stage::Fragment};
        if (!is_fragment && profile.has_broken_spirv_position_input) {
            need_input_position_indirect = true;

            const Id input_position_struct = TypeStruct(F32[4]);
            input_position = DefineInput(*this, input_position_struct, true);

            MemberDecorate(input_position_struct, 0, spv::Decoration::BuiltIn,
                           static_cast<unsigned>(spv::BuiltIn::Position));
            Decorate(input_position_struct, spv::Decoration::Block);
        } else {
            const spv::BuiltIn built_in{is_fragment ? spv::BuiltIn::FragCoord
                                                    : spv::BuiltIn::Position};
            input_position = DefineInput(*this, F32[4], true, built_in);

            if (profile.support_geometry_shader_passthrough) {
                if (info.passthrough.AnyComponent(IR::Attribute::PositionX)) {
                    Decorate(input_position, spv::Decoration::PassthroughNV);
                }
            }
        }
    }
    if (loads[IR::Attribute::InstanceId]) {
        if (profile.support_vertex_instance_id) {
            instance_id = DefineInput(*this, U32[1], true, spv::BuiltIn::InstanceId);
            if (loads[IR::Attribute::BaseInstance]) {
                base_instance = DefineInput(*this, U32[1], true, spv::BuiltIn::BaseInstance);
            }
        } else {
            instance_index = DefineInput(*this, U32[1], true, spv::BuiltIn::InstanceIndex);
            base_instance = DefineInput(*this, U32[1], true, spv::BuiltIn::BaseInstance);
        }
    } else if (loads[IR::Attribute::BaseInstance]) {
        base_instance = DefineInput(*this, U32[1], true, spv::BuiltIn::BaseInstance);
    }
    if (loads[IR::Attribute::VertexId]) {
        if (profile.support_vertex_instance_id) {
            vertex_id = DefineInput(*this, U32[1], true, spv::BuiltIn::VertexId);
            if (loads[IR::Attribute::BaseVertex]) {
                base_vertex = DefineInput(*this, U32[1], true, spv::BuiltIn::BaseVertex);
            }
        } else {
            vertex_index = DefineInput(*this, U32[1], true, spv::BuiltIn::VertexIndex);
            base_vertex = DefineInput(*this, U32[1], true, spv::BuiltIn::BaseVertex);
        }
    } else if (loads[IR::Attribute::BaseVertex]) {
        base_vertex = DefineInput(*this, U32[1], true, spv::BuiltIn::BaseVertex);
    }
    if (loads[IR::Attribute::DrawID]) {
        draw_index = DefineInput(*this, U32[1], true, spv::BuiltIn::DrawIndex);
    }
    if (loads[IR::Attribute::FrontFace]) {
        front_face = DefineInput(*this, U1, true, spv::BuiltIn::FrontFacing);
    }
    if (loads[IR::Attribute::PointSpriteS] || loads[IR::Attribute::PointSpriteT]) {
        point_coord = DefineInput(*this, F32[2], true, spv::BuiltIn::PointCoord);
    }
    if (loads[IR::Attribute::TessellationEvaluationPointU] ||
        loads[IR::Attribute::TessellationEvaluationPointV]) {
        tess_coord = DefineInput(*this, F32[3], false, spv::BuiltIn::TessCoord);
    }
    for (size_t index = 0; index < IR::NUM_GENERICS; ++index) {
        const AttributeType input_type{runtime_info.generic_input_types[index]};
        if (!runtime_info.previous_stage_stores.Generic(index)) {
            continue;
        }
        if (!loads.Generic(index)) {
            continue;
        }
        if (input_type == AttributeType::Disabled) {
            continue;
        }
        const Id type{GetAttributeType(*this, input_type)};
        const Id id{DefineInput(*this, type, true)};
        const uint32_t location = stage == Stage::VertexB && runtime_info.vertex_input_locations
                                 ? runtime_info.vertex_input_locations->at(index)
                                 : static_cast<uint32_t>(index);
        Decorate(id, spv::Decoration::Location, location);
        Name(id, fmt::format("in_attr{}", index));
        input_generics[index] = GetAttributeInfo(*this, input_type, id);

        if (info.passthrough.Generic(index) && profile.support_geometry_shader_passthrough) {
            Decorate(id, spv::Decoration::PassthroughNV);
        }
        if (stage != Stage::Fragment) {
            continue;
        }
        if (runtime_info.per_primitive_generics.test(index)) {
            // Written per primitive by a mesh program: constant over the primitive.
            AddExtension("SPV_EXT_mesh_shader");
            AddCapability(spv::Capability::MeshShadingEXT);
            Decorate(id, spv::Decoration::PerPrimitiveEXT);
            continue;
        }
        switch (info.interpolation[index]) {
        case Interpolation::Smooth:
            // Default
            // Decorate(id, spv::Decoration::Smooth);
            break;
        case Interpolation::NoPerspective:
            Decorate(id, spv::Decoration::NoPerspective);
            break;
        case Interpolation::Flat:
            Decorate(id, spv::Decoration::Flat);
            break;
        }
    }
    if (stage == Stage::TessellationEval) {
        for (size_t index = 0; index < info.uses_patches.size(); ++index) {
            if (!info.uses_patches[index]) {
                continue;
            }
            const Id id{DefineInput(*this, F32[4], false)};
            Decorate(id, spv::Decoration::Patch);
            Decorate(id, spv::Decoration::Location, static_cast<uint32_t>(index));
            patches[index] = id;
        }
    }
}

void EmitContext::DefineMesh(const IR::Program& program) {
    if (stage != Stage::Task && stage != Stage::Mesh) {
        return;
    }
    AddExtension("SPV_EXT_mesh_shader");
    AddCapability(spv::Capability::MeshShadingEXT);
    mesh_info = program.mesh;
    mesh_threads = program.workgroup_size[0];
    // The task's output region, which its mesh workgroups read as their input region.
    const spv::StorageClass payload_class{spv::StorageClass::TaskPayloadWorkgroupEXT};
    const Id payload_type{TypeArray(U32[1], Const(std::max(mesh_info.payload_words, 1U)))};
    mesh_payload = DefineVariable(*this, payload_type, std::nullopt, payload_class);
    Name(mesh_payload, "task_payload");
    mesh_payload_u32 = TypePointer(payload_class, U32[1]);
    if (stage == Stage::Task) {
        return;
    }
    // Output attribute region: groups of 32 vertices, then groups of 32 primitives, one 32-word
    // line per attribute. The map region keeps one map byte per word.
    const uint32_t vertex_lines{static_cast<uint32_t>(mesh_info.vertex_lines.size())};
    const uint32_t primitive_lines{static_cast<uint32_t>(mesh_info.primitive_lines.size())};
    mesh_primitive_base = Common::DivCeil(mesh_info.max_vertices, 32U) * vertex_lines * 32;
    mesh_attribute_words = std::max(
        mesh_primitive_base + Common::DivCeil(mesh_info.max_primitives, 32U) * primitive_lines * 32,
        1U);
    mesh_map_bytes = 4 + mesh_info.PrimitiveVertices() * mesh_info.max_primitives;
    mesh_shared_u32 = TypePointer(spv::StorageClass::Workgroup, U32[1]);
    mesh_attributes = DefineVariable(*this, TypeArray(U32[1], Const(mesh_attribute_words)),
                                     std::nullopt, spv::StorageClass::Workgroup);
    Name(mesh_attributes, "isbe_attributes");
    mesh_map = DefineVariable(*this, TypeArray(U32[1], Const(mesh_map_bytes)), std::nullopt,
                              spv::StorageClass::Workgroup);
    Name(mesh_map, "isbe_map");
    mesh_primitive_count =
        DefineVariable(*this, U32[1], std::nullopt, spv::StorageClass::Workgroup);
    Name(mesh_primitive_count, "isbe_primitive_count");

    const Id vertex_count{Const(mesh_info.max_vertices)};
    const Id primitive_count{Const(mesh_info.max_primitives)};
    const uint32_t primitive_vertices{mesh_info.PrimitiveVertices()};
    mesh_primitive_indices = DefineVariable(
        *this, TypeArray(U32[primitive_vertices], primitive_count),
        primitive_vertices == 1   ? spv::BuiltIn::PrimitivePointIndicesEXT
        : primitive_vertices == 2 ? spv::BuiltIn::PrimitiveLineIndicesEXT
                                  : spv::BuiltIn::PrimitiveTriangleIndicesEXT,
        spv::StorageClass::Output);
    mesh_cull_primitive =
        DefineVariable(*this, TypeArray(U1, primitive_count), spv::BuiltIn::CullPrimitiveEXT,
                       spv::StorageClass::Output);
    Decorate(mesh_cull_primitive, spv::Decoration::PerPrimitiveEXT);
    std::array<Id, IR::NUM_GENERICS> generics[2]{};
    Id& point_size{mesh_point_size};
    Id primitive_layer{}, primitive_viewport{}, primitive_id_output{};
    if (primitive_vertices == 1) {
        point_size = DefineVariable(*this, TypeArray(F32[1], vertex_count), spv::BuiltIn::PointSize,
                                    spv::StorageClass::Output);
    }
    const auto per_primitive_builtin = [&](Id& variable, spv::BuiltIn builtin) {
        if (!Sirit::ValidId(variable)) {
            variable = DefineVariable(*this, TypeArray(U32[1], primitive_count), builtin,
                                      spv::StorageClass::Output);
            Decorate(variable, spv::Decoration::PerPrimitiveEXT);
        }
        return MeshLineTarget{variable, ~0U, false};
    };
    const auto target = [&](uint32_t line, bool per_primitive) -> MeshLineTarget {
        const IR::Attribute attribute{line};
        if (IR::IsGeneric(attribute)) {
            const uint32_t index{IR::GenericAttributeIndex(attribute)};
            Id& variable{generics[per_primitive][index]};
            if (!Sirit::ValidId(variable)) {
                variable = DefineVariable(
                    *this, TypeArray(F32[4], per_primitive ? primitive_count : vertex_count),
                    std::nullopt, spv::StorageClass::Output);
                Decorate(variable, spv::Decoration::Location, index);
                if (per_primitive) {
                    Decorate(variable, spv::Decoration::PerPrimitiveEXT);
                }
            }
            return {variable, IR::GenericAttributeElement(attribute), true};
        }
        if (per_primitive) {
            switch (attribute) {
            case IR::Attribute::PrimitiveId:
                return per_primitive_builtin(primitive_id_output, spv::BuiltIn::PrimitiveId);
            case IR::Attribute::Layer:
                return per_primitive_builtin(primitive_layer, spv::BuiltIn::Layer);
            case IR::Attribute::ViewportIndex:
                return per_primitive_builtin(primitive_viewport, spv::BuiltIn::ViewportIndex);
            default:
                return {};
            }
        }
        switch (attribute) {
        case IR::Attribute::PositionX:
        case IR::Attribute::PositionY:
        case IR::Attribute::PositionZ:
        case IR::Attribute::PositionW:
            if (!Sirit::ValidId(output_position)) {
                output_position = DefineVariable(*this, TypeArray(F32[4], vertex_count),
                                                 spv::BuiltIn::Position, spv::StorageClass::Output);
            }
            return {output_position,
                    static_cast<uint32_t>(attribute) - static_cast<uint32_t>(IR::Attribute::PositionX), true};
        case IR::Attribute::PointSize:
            if (!Sirit::ValidId(point_size)) {
                point_size = DefineVariable(*this, TypeArray(F32[1], vertex_count),
                                            spv::BuiltIn::PointSize, spv::StorageClass::Output);
            }
            return {point_size, ~0U, true};
        default:
            return {}; // per-primitive values in vertex lines have no vertex output
        }
    };
    for (const uint32_t line : mesh_info.vertex_lines) {
        mesh_vertex_targets.push_back(target(line, false));
    }
    for (const uint32_t line : mesh_info.primitive_lines) {
        mesh_primitive_targets.push_back(target(line, true));
    }
}

void EmitContext::DefineOutputs(const IR::Program& program) {
    const Info& info{program.info};
    if (stage == Stage::Task || stage == Stage::Mesh) {
        DefineMesh(program);
        return;
    }
    const std::optional<uint32_t> invocations{program.invocations};
    if (stage != Stage::Fragment && stage != Stage::Compute &&
        (runtime_info.convert_depth_mode || info.stores.AnyComponent(IR::Attribute::PositionX) ||
         stage == Stage::VertexB)) {
        output_position = DefineOutput(*this, F32[4], invocations, spv::BuiltIn::Position);
    }
    if (info.stores[IR::Attribute::PointSize] || runtime_info.fixed_state_point_size) {
        if (stage == Stage::Fragment) {
            throw NotImplementedException("Storing PointSize in fragment stage");
        }
        output_point_size = DefineOutput(*this, F32[1], invocations, spv::BuiltIn::PointSize);
    }
    if (info.stores.ClipDistances()) {
        if (stage == Stage::Fragment) {
            throw NotImplementedException("Storing ClipDistance in fragment stage");
        }
        if (profile.max_user_clip_distances > 0) {
            const uint32_t used{std::min(profile.max_user_clip_distances, 8u)};
            const std::array<Id, 8> zero{f32_zero_value, f32_zero_value, f32_zero_value,
                                         f32_zero_value, f32_zero_value, f32_zero_value,
                                         f32_zero_value, f32_zero_value};
            const Id type{TypeArray(F32[1], Const(used))};
            const Id initializer{ConstantComposite(type, std::span(zero).subspan(0, used))};
            clip_distances =
                DefineOutput(*this, type, invocations, spv::BuiltIn::ClipDistance, initializer);
        }
    }
    if (info.stores[IR::Attribute::Layer] &&
        (profile.support_viewport_index_layer_non_geometry || stage == Stage::Geometry)) {
        if (stage == Stage::Fragment) {
            throw NotImplementedException("Storing Layer in fragment stage");
        }
        layer = DefineOutput(*this, U32[1], invocations, spv::BuiltIn::Layer);
    }
    if (info.stores[IR::Attribute::ViewportIndex] &&
        (profile.support_viewport_index_layer_non_geometry || stage == Stage::Geometry)) {
        if (stage == Stage::Fragment) {
            throw NotImplementedException("Storing ViewportIndex in fragment stage");
        }
        viewport_index = DefineOutput(*this, U32[1], invocations, spv::BuiltIn::ViewportIndex);
    }
    if (info.stores[IR::Attribute::ViewportMask] && profile.support_viewport_mask) {
        viewport_mask = DefineOutput(*this, TypeArray(U32[1], Const(1u)), std::nullopt,
                                     spv::BuiltIn::ViewportMaskNV);
    }
    for (size_t index = 0; index < IR::NUM_GENERICS; ++index) {
        if (info.stores.Generic(index)) {
            DefineGenericOutput(*this, index, invocations);
        }
    }
    switch (stage) {
    case Stage::TessellationControl:
        if (info.stores_tess_level_outer) {
            const Id type{TypeArray(F32[1], Const(4U))};
            output_tess_level_outer =
                DefineOutput(*this, type, std::nullopt, spv::BuiltIn::TessLevelOuter);
            Decorate(output_tess_level_outer, spv::Decoration::Patch);
        }
        if (info.stores_tess_level_inner) {
            const Id type{TypeArray(F32[1], Const(2U))};
            output_tess_level_inner =
                DefineOutput(*this, type, std::nullopt, spv::BuiltIn::TessLevelInner);
            Decorate(output_tess_level_inner, spv::Decoration::Patch);
        }
        for (size_t index = 0; index < info.uses_patches.size(); ++index) {
            if (!info.uses_patches[index]) {
                continue;
            }
            const Id id{DefineOutput(*this, F32[4], std::nullopt)};
            Decorate(id, spv::Decoration::Patch);
            Decorate(id, spv::Decoration::Location, static_cast<uint32_t>(index));
            patches[index] = id;
        }
        break;
    case Stage::Fragment:
        for (uint32_t index = 0; index < 8; ++index) {
            // In dual-source mode guest color output 1 is not render target 1: it is the
            // secondary source of attachment 0.
            const bool dual_source_output = runtime_info.dual_source_blend && index <= 1;
            if (!dual_source_output && !info.stores_frag_color[index] &&
                !profile.need_declared_frag_colors) {
                continue;
            }
            // Both outputs of a dual-source pair use the type of attachment 0.
            const uint32_t type_index = dual_source_output ? 0 : index;
            const Id type{GetAttributeType(*this, runtime_info.color_output_types[type_index])};
            frag_color[index] = DefineOutput(*this, type, std::nullopt);
            if (profile.has_unorm8_round_half_up && type.value == F32[4].value &&
                runtime_info.color_output_unorm8[type_index] && index == 0 &&
                info.stores_frag_alpha[0]) {
                defer_frag_alpha_rounding = true;
            }
            if (dual_source_output) {
                Decorate(frag_color[index], spv::Decoration::Location, 0u);
                Decorate(frag_color[index], spv::Decoration::Index, index);
                Name(frag_color[index], index == 0 ? "frag_color0" : "frag_color0_secondary");
            } else {
                Decorate(frag_color[index], spv::Decoration::Location, index);
                Name(frag_color[index], fmt::format("frag_color{}", index));
            }
        }
        if (info.stores_frag_depth) {
            frag_depth = DefineOutput(*this, F32[1], std::nullopt);
            Decorate(frag_depth, spv::Decoration::BuiltIn, spv::BuiltIn::FragDepth);
        }
        if (info.stores_sample_mask) {
            const Id array_type{TypeArray(U32[1], Const(1U))};
            sample_mask = DefineOutput(*this, array_type, std::nullopt);
            Decorate(sample_mask, spv::Decoration::BuiltIn, spv::BuiltIn::SampleMask);
        }
        break;
    default:
        break;
    }
}

} // namespace Shader::Backend::SPIRV
