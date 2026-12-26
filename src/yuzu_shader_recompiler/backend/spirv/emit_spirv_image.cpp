// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <initializer_list>
#include <optional>

#include <boost/container/static_vector.hpp>

#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "yuzu_shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "yuzu_shader_recompiler/frontend/ir/modifiers.h"
#include "yuzu_common/logging/log.h"

namespace Shader::Backend::SPIRV {
namespace {
class ImageOperands {
public:
    [[maybe_unused]] static constexpr bool ImageSampleOffsetAllowed = false;
    [[maybe_unused]] static constexpr bool ImageGatherOffsetAllowed = true;
    [[maybe_unused]] static constexpr bool ImageFetchOffsetAllowed = false;
    [[maybe_unused]] static constexpr bool ImageGradientOffsetAllowed = false;

    explicit ImageOperands(EmitContext& ctx, bool has_bias, bool has_lod, bool has_lod_clamp,
                           Id lod, const IR::Value& offset) {
        if (has_bias) {
            const Id bias{has_lod_clamp ? ctx.OpCompositeExtract(ctx.F32[1], lod, 0) : lod};
            Add(spv::ImageOperandsMask::Bias, bias);
        }
        if (has_lod) {
            const Id lod_value{has_lod_clamp ? ctx.OpCompositeExtract(ctx.F32[1], lod, 0) : lod};
            Add(spv::ImageOperandsMask::Lod, lod_value);
        }
        AddOffset(ctx, offset, ImageSampleOffsetAllowed);
        if (has_lod_clamp) {
            const Id lod_clamp{has_bias ? ctx.OpCompositeExtract(ctx.F32[1], lod, 1) : lod};
            Add(spv::ImageOperandsMask::MinLod, lod_clamp);
        }
    }

    explicit ImageOperands(EmitContext& ctx, const IR::Value& offset, const IR::Value& offset2) {
        if (offset2.IsEmpty()) {
            if (offset.IsEmpty()) {
                return;
            }
            Add(spv::ImageOperandsMask::Offset, SignedOffset(ctx, offset));
            return;
        }
        const std::array values{offset.InstRecursive(), offset2.InstRecursive()};
        if (!values[0]->AreAllArgsImmediates() || !values[1]->AreAllArgsImmediates()) {
            LOG_WARNING(Shader_SPIRV, "Not all arguments in PTP are immediate, ignoring");
            return;
        }
        const IR::Opcode opcode{values[0]->GetOpcode()};
        if (opcode != values[1]->GetOpcode() || opcode != IR::Opcode::CompositeConstructU32x4) {
            throw LogicError("Invalid PTP arguments");
        }
        auto read{[&](unsigned int a, unsigned int b) {
            return static_cast<int32_t>(values[a]->Arg(b).U32());
        }};

        const Id offsets{ctx.ConstantComposite(
            ctx.TypeArray(ctx.S32[2], ctx.Const(4U)), ctx.SConst(read(0, 0), read(0, 1)),
            ctx.SConst(read(0, 2), read(0, 3)), ctx.SConst(read(1, 0), read(1, 1)),
            ctx.SConst(read(1, 2), read(1, 3)))};
        Add(spv::ImageOperandsMask::ConstOffsets, offsets);
    }

    explicit ImageOperands(Id lod, Id ms) {
        if (Sirit::ValidId(lod)) {
            Add(spv::ImageOperandsMask::Lod, lod);
        }
        if (Sirit::ValidId(ms)) {
            Add(spv::ImageOperandsMask::Sample, ms);
        }
    }

    explicit ImageOperands(EmitContext& ctx, bool has_lod_clamp, Id derivatives,
                           uint32_t num_derivatives, const IR::Value& offset, Id lod_clamp) {
        if (!Sirit::ValidId(derivatives)) {
            throw LogicError("Derivatives must be present");
        }
        boost::container::static_vector<Id, 3> deriv_x_accum;
        boost::container::static_vector<Id, 3> deriv_y_accum;
        for (uint32_t i = 0; i < num_derivatives; ++i) {
            deriv_x_accum.push_back(ctx.OpCompositeExtract(ctx.F32[1], derivatives, i * 2));
            deriv_y_accum.push_back(ctx.OpCompositeExtract(ctx.F32[1], derivatives, i * 2 + 1));
        }
        if (num_derivatives == 1) {
            // A 1D image takes scalar derivatives; F32[1] is the scalar type, which can't be the
            // result of a composite construct.
            Add(spv::ImageOperandsMask::Grad, deriv_x_accum[0], deriv_y_accum[0]);
        } else {
            const Id derivatives_X{ctx.OpCompositeConstruct(
                ctx.F32[num_derivatives], std::span{deriv_x_accum.data(), deriv_x_accum.size()})};
            const Id derivatives_Y{ctx.OpCompositeConstruct(
                ctx.F32[num_derivatives], std::span{deriv_y_accum.data(), deriv_y_accum.size()})};
            Add(spv::ImageOperandsMask::Grad, derivatives_X, derivatives_Y);
        }
        AddOffset(ctx, offset, ImageGradientOffsetAllowed);
        if (has_lod_clamp) {
            Add(spv::ImageOperandsMask::MinLod, lod_clamp);
        }
    }

    explicit ImageOperands(EmitContext& ctx, bool has_lod_clamp, Id derivatives_1, Id derivatives_2,
                           const IR::Value& offset, Id lod_clamp) {
        if (!Sirit::ValidId(derivatives_1) || !Sirit::ValidId(derivatives_2)) {
            throw LogicError("Derivatives must be present");
        }
        boost::container::static_vector<Id, 3> deriv_1_accum{
            ctx.OpCompositeExtract(ctx.F32[1], derivatives_1, 0),
            ctx.OpCompositeExtract(ctx.F32[1], derivatives_1, 2),
            ctx.OpCompositeExtract(ctx.F32[1], derivatives_2, 0),
        };
        boost::container::static_vector<Id, 3> deriv_2_accum{
            ctx.OpCompositeExtract(ctx.F32[1], derivatives_1, 1),
            ctx.OpCompositeExtract(ctx.F32[1], derivatives_1, 3),
            ctx.OpCompositeExtract(ctx.F32[1], derivatives_2, 1),
        };
        const Id derivatives_id1{ctx.OpCompositeConstruct(
            ctx.F32[3], std::span{deriv_1_accum.data(), deriv_1_accum.size()})};
        const Id derivatives_id2{ctx.OpCompositeConstruct(
            ctx.F32[3], std::span{deriv_2_accum.data(), deriv_2_accum.size()})};
        Add(spv::ImageOperandsMask::Grad, derivatives_id1, derivatives_id2);
        AddOffset(ctx, offset, ImageGradientOffsetAllowed);
        if (has_lod_clamp) {
            Add(spv::ImageOperandsMask::MinLod, lod_clamp);
        }
    }

    std::span<const Id> Span() const noexcept {
        return std::span{operands.data(), operands.size()};
    }

    std::optional<spv::ImageOperandsMask> MaskOptional() const noexcept {
        return mask != spv::ImageOperandsMask{} ? std::make_optional(mask) : std::nullopt;
    }

    /// The mask followed by the operands, as plain words. Sirit's OpImageSparseGather and
    /// OpImageSparseDrefGather reserve one word less than they write when given a mask: the last
    /// operand lands past the stream's end and the next reservation zeroes it, which leaves an
    /// invalid module. Passed as the first operand, the mask is counted, and the words written are
    /// the same.
    boost::container::static_vector<Id, 5> MaskAndOperands() const {
        boost::container::static_vector<Id, 5> words;
        if (mask != spv::ImageOperandsMask{}) {
            words.push_back(Id{static_cast<uint32_t>(mask)});
        }
        words.insert(words.end(), operands.begin(), operands.end());
        return words;
    }

    spv::ImageOperandsMask Mask() const noexcept {
        return mask;
    }

private:
    // The IR carries offsets as unsigned vectors. Texel offsets are signed, and
    // Metal has no gather overload taking an unsigned one, so MoltenVK fails to
    // compile the shader.
    static Id SignedOffset(EmitContext& ctx, const IR::Value& offset) {
        if (offset.IsImmediate()) {
            return ctx.SConst(static_cast<int32_t>(offset.U32()));
        }
        IR::Inst* const inst{offset.InstRecursive()};
        if (inst->AreAllArgsImmediates()) {
            switch (inst->GetOpcode()) {
            case IR::Opcode::CompositeConstructU32x2:
                return ctx.SConst(static_cast<int32_t>(inst->Arg(0).U32()),
                                  static_cast<int32_t>(inst->Arg(1).U32()));
            case IR::Opcode::CompositeConstructU32x3:
                return ctx.SConst(static_cast<int32_t>(inst->Arg(0).U32()),
                                  static_cast<int32_t>(inst->Arg(1).U32()),
                                  static_cast<int32_t>(inst->Arg(2).U32()));
            case IR::Opcode::CompositeConstructU32x4:
                return ctx.SConst(static_cast<int32_t>(inst->Arg(0).U32()),
                                  static_cast<int32_t>(inst->Arg(1).U32()),
                                  static_cast<int32_t>(inst->Arg(2).U32()),
                                  static_cast<int32_t>(inst->Arg(3).U32()));
            default:
                break;
            }
        }
        switch (offset.Type()) {
        case IR::Type::U32:
            return ctx.OpBitcast(ctx.S32[1], ctx.Def(offset));
        case IR::Type::U32x2:
            return ctx.OpBitcast(ctx.S32[2], ctx.Def(offset));
        case IR::Type::U32x3:
            return ctx.OpBitcast(ctx.S32[3], ctx.Def(offset));
        case IR::Type::U32x4:
            return ctx.OpBitcast(ctx.S32[4], ctx.Def(offset));
        default:
            return ctx.Def(offset);
        }
    }

    void AddOffset(EmitContext& ctx, const IR::Value& offset, bool runtime_offset_allowed) {
        if (offset.IsEmpty()) {
            return;
        }
        if (offset.IsImmediate()) {
            Add(spv::ImageOperandsMask::ConstOffset, ctx.SConst(static_cast<int32_t>(offset.U32())));
            return;
        }
        IR::Inst* const inst{offset.InstRecursive()};
        if (inst->AreAllArgsImmediates()) {
            switch (inst->GetOpcode()) {
            case IR::Opcode::CompositeConstructU32x2:
                Add(spv::ImageOperandsMask::ConstOffset,
                    ctx.SConst(static_cast<int32_t>(inst->Arg(0).U32()),
                               static_cast<int32_t>(inst->Arg(1).U32())));
                return;
            case IR::Opcode::CompositeConstructU32x3:
                Add(spv::ImageOperandsMask::ConstOffset,
                    ctx.SConst(static_cast<int32_t>(inst->Arg(0).U32()),
                               static_cast<int32_t>(inst->Arg(1).U32()),
                               static_cast<int32_t>(inst->Arg(2).U32())));
                return;
            case IR::Opcode::CompositeConstructU32x4:
                Add(spv::ImageOperandsMask::ConstOffset,
                    ctx.SConst(static_cast<int32_t>(inst->Arg(0).U32()),
                               static_cast<int32_t>(inst->Arg(1).U32()),
                               static_cast<int32_t>(inst->Arg(2).U32()),
                               static_cast<int32_t>(inst->Arg(3).U32())));
                return;
            default:
                break;
            }
        }
        if (runtime_offset_allowed) {
            Add(spv::ImageOperandsMask::Offset, SignedOffset(ctx, offset));
        }
    }

    void Add(spv::ImageOperandsMask new_mask, Id value) {
        mask = static_cast<spv::ImageOperandsMask>(static_cast<unsigned>(mask) |
                                                   static_cast<unsigned>(new_mask));
        operands.push_back(value);
    }

    void Add(spv::ImageOperandsMask new_mask, Id value_1, Id value_2) {
        mask = static_cast<spv::ImageOperandsMask>(static_cast<unsigned>(mask) |
                                                   static_cast<unsigned>(new_mask));
        operands.push_back(value_1);
        operands.push_back(value_2);
    }

    boost::container::static_vector<Id, 4> operands;
    spv::ImageOperandsMask mask{};
};

// Combines the image and the sampler selected by a runtime handle. The index packs the
// texture index in its low 20 bits and the sampler index above them.
Id DirectTexture(EmitContext& ctx, const TextureDefinition& def, const IR::Value& index) {
    if (!ctx.profile.support_sampled_image_array_nonuniform_indexing) {
        throw NotImplementedException("Nonuniform sampled texture indexing is unsupported by the host");
    }
    const Id packed{ctx.Def(index)};
    const Id image_index{ctx.OpBitwiseAnd(ctx.U32[1], packed, ctx.Const(0xfffffU))};
    const Id sampler_index{ctx.runtime_samplers_linked
                               ? image_index
                               : ctx.OpShiftRightLogical(ctx.U32[1], packed, ctx.Const(20U))};
    const Id image_pointer{ctx.OpAccessChain(def.pointer_type, def.id, image_index)};
    const Id image{ctx.OpLoad(def.image_type, image_pointer)};
    const Id sampler_pointer{
        ctx.OpAccessChain(ctx.runtime_sampler_pointer, ctx.runtime_samplers, sampler_index)};
    const Id sampler{ctx.OpLoad(ctx.runtime_sampler_type, sampler_pointer)};
    const Id sampled_image{ctx.OpSampledImage(def.sampled_type, image, sampler)};
    ctx.uses_nonuniform_sampled_image = true;
    for (const Id object : {image_index, sampler_index, image_pointer, image, sampler_pointer,
                            sampler, sampled_image}) {
        if (ctx.nonuniform_sampled_ids.insert(object.value).second) {
            ctx.Decorate(object, spv::Decoration::NonUniform);
        }
    }
    return sampled_image;
}

/// Decorates what a non-uniform bindless index reaches
void MarkNonUniform(EmitContext& ctx, std::initializer_list<Id> objects) {
    ctx.uses_nonuniform_sampled_image = true;
    for (const Id object : objects) {
        if (ctx.nonuniform_sampled_ids.insert(object.value).second) {
            ctx.Decorate(object, spv::Decoration::NonUniform);
        }
    }
}

/// The packed image and sampler slots of a bindless texture element
Id BindlessSlots(EmitContext& ctx, const TextureDefinition& def, const IR::Value& index,
                 bool& non_uniform) {
    non_uniform = false;
    Id element{};
    if (index.IsEmpty()) {
        element = ctx.Const(def.bindless_index);
    } else if (index.IsImmediate()) {
        element = ctx.Const(def.bindless_index + index.U32());
    } else {
        if (!ctx.profile.support_sampled_image_array_nonuniform_indexing) {
            throw NotImplementedException("Nonuniform sampled texture indexing is unsupported by the host");
        }
        element = ctx.OpIAdd(ctx.U32[1], ctx.Const(def.bindless_index), ctx.Def(index));
        non_uniform = true;
    }
    const Id pointer{ctx.OpAccessChain(ctx.bindless_index_pointer, ctx.rescaling_push_constants,
                                       ctx.Const(ctx.bindless_member_index), element)};
    return ctx.OpLoad(ctx.U32[1], pointer);
}

Id BindlessImage(EmitContext& ctx, const TextureDefinition& def, Id slots, bool non_uniform) {
    const Id image_slot{ctx.OpBitwiseAnd(ctx.U32[1], slots, ctx.Const(0xffffU))};
    const Id pointer{ctx.OpAccessChain(def.pointer_type, def.bindless_images, image_slot)};
    const Id image{ctx.OpLoad(def.image_type, pointer)};
    if (non_uniform) {
        MarkNonUniform(ctx, {slots, image_slot, pointer, image});
    }
    return image;
}

/// The sampled image of a bindless texture: its image combined with its sampler
Id BindlessTexture(EmitContext& ctx, const TextureDefinition& def, const IR::Value& index) {
    bool non_uniform{};
    const Id slots{BindlessSlots(ctx, def, index, non_uniform)};
    const Id image{BindlessImage(ctx, def, slots, non_uniform)};
    const Id sampler_slot{ctx.OpShiftRightLogical(ctx.U32[1], slots, ctx.Const(16U))};
    const Id sampler_pointer{
        ctx.OpAccessChain(ctx.bindless_sampler_pointer, ctx.bindless_samplers, sampler_slot)};
    const Id sampler{ctx.OpLoad(ctx.bindless_sampler_type, sampler_pointer)};
    const Id sampled_image{ctx.OpSampledImage(def.sampled_type, image, sampler)};
    if (non_uniform) {
        MarkNonUniform(ctx, {sampler_slot, sampler_pointer, sampler, sampled_image});
    }
    return sampled_image;
}

Id Texture(EmitContext& ctx, IR::TextureInstInfo info, const IR::Value& index) {
    const TextureDefinition& def{ctx.textures.at(info.descriptor_index)};
    if (def.is_bindless) {
        return BindlessTexture(ctx, def, index);
    }
    if (def.is_direct) {
        return DirectTexture(ctx, def, index);
    }
    if (def.count > 1) {
        if (!index.IsImmediate() && !ctx.profile.support_sampled_image_array_nonuniform_indexing) {
            throw NotImplementedException("Nonuniform sampled texture indexing is unsupported by the host");
        }
        const Id array_index{ctx.Def(index)};
        const Id pointer{ctx.OpAccessChain(def.pointer_type, def.id, array_index)};
        const Id sampled_image{ctx.OpLoad(def.sampled_type, pointer)};
        // Guest bindless handles can depend on interpolated surface coordinates. Without
        // NonUniform, the host may select a single array element for the entire subgroup.
        if (!index.IsImmediate() && ctx.profile.support_sampled_image_array_nonuniform_indexing) {
            ctx.uses_nonuniform_sampled_image = true;
            for (const Id object : {array_index, pointer, sampled_image}) {
                if (ctx.nonuniform_sampled_ids.insert(object.value).second) {
                    ctx.Decorate(object, spv::Decoration::NonUniform);
                }
            }
        }
        return sampled_image;
    } else {
        return ctx.OpLoad(def.sampled_type, def.id);
    }
}

/// With Profile::texel_buffer_size_view, size_view selects the view that has the size the guest
/// bound instead of the one that is read.
Id TextureImage(EmitContext& ctx, IR::TextureInstInfo info, const IR::Value& index,
                bool size_view = false) {
    if (info.type == TextureType::Buffer && ctx.texture_buffers.at(info.descriptor_index).count > 1) {
        if (!ctx.profile.support_uniform_texel_buffer_array_nonuniform_indexing) {
            throw NotImplementedException("Nonuniform texel buffer indexing is unsupported by the host");
        }
        const TextureBufferDefinition& def = ctx.texture_buffers.at(info.descriptor_index);
        const Id array_index{ctx.Def(index)};
        Id element{array_index};
        if (ctx.profile.texel_buffer_size_view) {
            element = ctx.OpIAdd(ctx.U32[1],
                                 ctx.OpShiftLeftLogical(ctx.U32[1], array_index, ctx.Const(1U)),
                                 ctx.Const(size_view ? 1U : 0U));
        }
        const Id pointer_type{ctx.TypePointer(spv::StorageClass::UniformConstant, def.image_type)};
        const Id pointer{ctx.OpAccessChain(pointer_type, def.id, element)};
        const Id image{ctx.OpLoad(def.image_type, pointer)};
        ctx.uses_nonuniform_uniform_texel_buffer = true;
        for (const Id object : {array_index, element, pointer, image}) {
            if (ctx.nonuniform_sampled_ids.insert(object.value).second) {
                ctx.Decorate(object, spv::Decoration::NonUniform);
            }
        }
        return image;
    }
    if (info.type != TextureType::Buffer && ctx.textures.at(info.descriptor_index).is_bindless) {
        // Image reads and queries do not need the sampler
        const TextureDefinition& def = ctx.textures.at(info.descriptor_index);
        bool non_uniform{};
        const Id slots{BindlessSlots(ctx, def, index, non_uniform)};
        return BindlessImage(ctx, def, slots, non_uniform);
    }
    if (info.type != TextureType::Buffer && ctx.textures.at(info.descriptor_index).count > 1) {
        const TextureDefinition& def = ctx.textures.at(info.descriptor_index);
        const Id image{ctx.OpImage(def.image_type, Texture(ctx, info, index))};
        if (!index.IsImmediate() && ctx.nonuniform_sampled_ids.insert(image.value).second) {
            ctx.Decorate(image, spv::Decoration::NonUniform);
        }
        return image;
    }
    if (!index.IsEmpty() && (!index.IsImmediate() || index.U32() != 0)) {
        throw NotImplementedException("Indirect image indexing");
    }
    if (info.type == TextureType::Buffer) {
        const TextureBufferDefinition& def{ctx.texture_buffers.at(info.descriptor_index)};
        if (def.count > 1) {
            throw NotImplementedException("Indirect texture sample");
        }
        if (ctx.profile.texel_buffer_size_view) {
            const Id view{
                ctx.TexelBufferView(def.id, def.image_type, ctx.Const(size_view ? 1U : 0U))};
            return ctx.OpLoad(def.image_type, view);
        }
        return ctx.OpLoad(def.image_type, def.id);
    } else {
        const TextureDefinition& def{ctx.textures.at(info.descriptor_index)};
        if (def.count > 1) {
            throw NotImplementedException("Indirect texture sample");
        }
        return ctx.OpImage(def.image_type, ctx.OpLoad(def.sampled_type, def.id));
    }
}

/// Whether a storage image or texel buffer has a signed sampled type
bool IsSignedStorage(EmitContext& ctx, IR::TextureInstInfo info) {
    return info.type == TextureType::Buffer ? ctx.image_buffers.at(info.descriptor_index).is_signed
                                            : ctx.images.at(info.descriptor_index).is_signed;
}

std::pair<Id, bool> Image(EmitContext& ctx, const IR::Value& index, IR::TextureInstInfo info,
                          bool size_view = false) {
    if (info.type == TextureType::Buffer) {
        if (!index.IsEmpty() && (!index.IsImmediate() || index.U32() != 0)) {
            throw NotImplementedException("Indirect image buffer indexing");
        }
        const ImageBufferDefinition def{ctx.image_buffers.at(info.descriptor_index)};
        if (ctx.profile.texel_buffer_size_view) {
            const Id view{
                ctx.TexelBufferView(def.id, def.image_type, ctx.Const(size_view ? 1U : 0U))};
            return {ctx.OpLoad(def.image_type, view), def.is_integer};
        }
        return {ctx.OpLoad(def.image_type, def.id), def.is_integer};
    } else {
        const ImageDefinition def{ctx.images.at(info.descriptor_index)};
        if (def.count > 1) {
            if (!index.IsImmediate() && !ctx.profile.support_storage_image_array_nonuniform_indexing) {
                throw NotImplementedException("Nonuniform storage image indexing is unsupported by the host");
            }
            const Id array_index{ctx.Def(index)};
            const Id pointer{ctx.OpAccessChain(def.pointer_type, def.id, array_index)};
            const Id image{ctx.OpLoad(def.image_type, pointer)};
            if (!index.IsImmediate()) {
                ctx.uses_nonuniform_storage_image = true;
                for (const Id object : {array_index, pointer, image}) {
                    if (ctx.nonuniform_sampled_ids.insert(object.value).second) {
                        ctx.Decorate(object, spv::Decoration::NonUniform);
                    }
                }
            }
            return {image, def.is_integer};
        }
        if (!index.IsEmpty() && (!index.IsImmediate() || index.U32() != 0)) {
            throw NotImplementedException("Indirect single image indexing");
        }
        return {ctx.OpLoad(def.image_type, def.id), def.is_integer};
    }
}

bool IsTextureMsaa(EmitContext& ctx, const IR::TextureInstInfo& info) {
    if (info.type == TextureType::Buffer) {
        return false;
    }
    return ctx.textures.at(info.descriptor_index).is_multisample;
}

Id Decorate(EmitContext& ctx, IR::Inst* inst, Id sample) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    if (info.relaxed_precision != 0) {
        ctx.Decorate(sample, spv::Decoration::RelaxedPrecision);
    }
    return sample;
}

template <typename MethodPtrType, typename... Args>
Id Emit(MethodPtrType sparse_ptr, MethodPtrType non_sparse_ptr, EmitContext& ctx, IR::Inst* inst,
        Id result_type, Args&&... args) {
    IR::Inst* const sparse{inst->GetAssociatedPseudoOperation(IR::Opcode::GetSparseFromOp)};
    if (!sparse) {
        return Decorate(ctx, inst, (ctx.*non_sparse_ptr)(result_type, std::forward<Args>(args)...));
    }
    const Id struct_type{ctx.TypeStruct(ctx.U32[1], result_type)};
    const Id sample{(ctx.*sparse_ptr)(struct_type, std::forward<Args>(args)...)};
    const Id resident_code{ctx.OpCompositeExtract(ctx.U32[1], sample, 0U)};
    sparse->SetDefinition(ctx.OpImageSparseTexelsResident(ctx.U1, resident_code));
    sparse->Invalidate();
    Decorate(ctx, inst, sample);
    return ctx.OpCompositeExtract(result_type, sample, 1U);
}

Id TexelType(EmitContext& ctx, const IR::TextureInstInfo& info) {
    const TextureNumericType type{info.type == TextureType::Buffer
                                      ? ctx.texture_buffers.at(info.descriptor_index).numeric_type
                                      : ctx.textures.at(info.descriptor_index).numeric_type};
    switch (type) {
    case TextureNumericType::Float:
        return ctx.F32[4];
    case TextureNumericType::SignedInt:
        return ctx.S32[4];
    case TextureNumericType::UnsignedInt:
        return ctx.U32[4];
    }
    throw InvalidArgument("Invalid texture numeric type {}", static_cast<uint32_t>(type));
}

/// The program handles every texel as float registers: integer ones keep their bits
Id TexelToFloat(EmitContext& ctx, Id type, Id texel) {
    return type.value == ctx.F32[4].value ? texel : ctx.OpBitcast(ctx.F32[4], texel);
}

template <typename MethodPtrType, typename... Args>
Id EmitTexel(MethodPtrType sparse_ptr, MethodPtrType non_sparse_ptr, EmitContext& ctx,
             IR::Inst* inst, const IR::TextureInstInfo& info, Args&&... args) {
    const Id type{TexelType(ctx, info)};
    return TexelToFloat(ctx, type, Emit(sparse_ptr, non_sparse_ptr, ctx, inst, type,
                                        std::forward<Args>(args)...));
}

/// The color attachment the host reads a pixel local texture from, or 0xF to sample it
std::optional<Id> AttachmentReadSelector(EmitContext& ctx, IR::TextureInstInfo info) {
    if (info.type == TextureType::Buffer) {
        return std::nullopt;
    }
    const TextureDefinition& def{ctx.textures.at(info.descriptor_index)};
    if (def.attachment_read_slot == TextureDefinition::NO_ATTACHMENT_READ) {
        return std::nullopt;
    }
    const Id pointer_type{ctx.TypePointer(spv::StorageClass::PushConstant, ctx.U32[1])};
    const Id member{ctx.Const(ctx.rescaling_attachment_reads_member_index)};
    const Id pointer{ctx.OpAccessChain(pointer_type, ctx.rescaling_push_constants, member)};
    const Id reads{ctx.OpLoad(ctx.U32[1], pointer)};
    return ctx.OpBitFieldUExtract(ctx.U32[1], reads, ctx.Const(def.attachment_read_slot * 4),
                                  ctx.Const(4U));
}

Id Splat(EmitContext& ctx, Id condition, uint32_t size) {
    const Id type{ctx.TypeVector(ctx.U1, static_cast<int>(size))};
    return size == 2 ? ctx.OpCompositeConstruct(type, condition, condition)
                     : ctx.OpCompositeConstruct(type, condition, condition, condition, condition);
}

/// Replaces the texel by the selected color attachment of the fragment's own pixel.
/// The host binds a null texture while it selects one, so the sample above reads nothing.
Id ReadAttachment(EmitContext& ctx, std::optional<Id> selector, Id texel) {
    if (!selector) {
        return texel;
    }
    const Id coords{ctx.SConst(0, 0)};
    for (uint32_t index = 0; index < ctx.input_attachments.size(); ++index) {
        if (!Sirit::ValidId(ctx.input_attachments[index])) {
            continue;
        }
        const Id attachment{ctx.OpLoad(ctx.input_attachment_type, ctx.input_attachments[index])};
        const Id value{ctx.OpImageRead(ctx.F32[4], attachment, coords)};
        const Id is_selected{ctx.OpIEqual(ctx.U1, *selector, ctx.Const(index))};
        texel = ctx.OpSelect(ctx.F32[4], Splat(ctx, is_selected, 4), value, texel);
    }
    return texel;
}

Id IsScaled(EmitContext& ctx, const IR::Value& index, Id member_index, uint32_t base_index) {
    const Id push_constant_u32{ctx.TypePointer(spv::StorageClass::PushConstant, ctx.U32[1])};
    Id bit{};
    if (index.IsImmediate()) {
        // Use BitwiseAnd instead of BitfieldExtract for better codegen on Nvidia.
        // LOP32I.NZ is used to set the predicate rather than BFE+ISETP.
        const uint32_t index_value{index.U32() + base_index};
        const Id word_index{ctx.Const(index_value / 32)};
        const Id bit_index_mask{ctx.Const(1u << (index_value % 32))};
        const Id pointer{ctx.OpAccessChain(push_constant_u32, ctx.rescaling_push_constants,
                                           member_index, word_index)};
        const Id word{ctx.OpLoad(ctx.U32[1], pointer)};
        bit = ctx.OpBitwiseAnd(ctx.U32[1], word, bit_index_mask);
    } else {
        Id index_value{ctx.Def(index)};
        if (base_index != 0) {
            index_value = ctx.OpIAdd(ctx.U32[1], index_value, ctx.Const(base_index));
        }
        const Id word_index{ctx.OpShiftRightLogical(ctx.U32[1], index_value, ctx.Const(5u))};
        const Id pointer{ctx.OpAccessChain(push_constant_u32, ctx.rescaling_push_constants,
                                           member_index, word_index)};
        const Id word{ctx.OpLoad(ctx.U32[1], pointer)};
        const Id bit_index{ctx.OpBitwiseAnd(ctx.U32[1], index_value, ctx.Const(31u))};
        bit = ctx.OpBitFieldUExtract(ctx.U32[1], word, bit_index, ctx.Const(1u));
    }
    return ctx.OpINotEqual(ctx.U1, bit, ctx.u32_zero_value);
}

Id ImageGatherSubpixelOffset(EmitContext& ctx, const IR::TextureInstInfo& info, Id texture,
                             Id coords) {
    // Apply a subpixel offset of 1/512 the texel size of the texture to ensure same rounding on
    // AMD hardware as on Maxwell or other Nvidia architectures.
    const auto calculate_coords{[&](size_t dim) {
        const Id nudge{ctx.Const(0x1p-9f)};
        const Id image_size{ctx.OpImageQuerySizeLod(ctx.U32[dim], texture, ctx.u32_zero_value)};
        Id offset{dim == 2 ? ctx.ConstantComposite(ctx.F32[dim], nudge, nudge)
                           : ctx.ConstantComposite(ctx.F32[dim], nudge, nudge, ctx.f32_zero_value)};
        offset = ctx.OpFDiv(ctx.F32[dim], offset, ctx.OpConvertUToF(ctx.F32[dim], image_size));
        return ctx.OpFAdd(ctx.F32[dim], coords, offset);
    }};
    switch (info.type) {
    case TextureType::Color2D:
    case TextureType::Color2DRect:
        return calculate_coords(2);
    case TextureType::ColorArray2D:
    case TextureType::ColorCube:
        return calculate_coords(3);
    default:
        return coords;
    }
}

void AddOffsetToCoordinates(EmitContext& ctx, const IR::TextureInstInfo& info, Id& coords,
                            Id offset) {
    if (!Sirit::ValidId(offset)) {
        return;
    }

    Id result_type{};
    switch (info.type) {
    case TextureType::Buffer:
    case TextureType::Color1D: {
        result_type = ctx.U32[1];
        break;
    }
    case TextureType::ColorArray1D:
        offset = ctx.OpCompositeConstruct(ctx.U32[2], offset, ctx.u32_zero_value);
        [[fallthrough]];
    case TextureType::Color2D:
    case TextureType::Color2DRect: {
        result_type = ctx.U32[2];
        break;
    }
    case TextureType::ColorArray2D:
        offset = ctx.OpCompositeConstruct(ctx.U32[3], ctx.OpCompositeExtract(ctx.U32[1], offset, 0),
                                          ctx.OpCompositeExtract(ctx.U32[1], offset, 1),
                                          ctx.u32_zero_value);
        [[fallthrough]];
    case TextureType::Color3D: {
        result_type = ctx.U32[3];
        break;
    }
    case TextureType::ColorCube:
    case TextureType::ColorArrayCube:
        return;
    }
    coords = ctx.OpIAdd(result_type, coords, offset);
}
} // Anonymous namespace

Id EmitBindlessImageSampleImplicitLod(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageSampleExplicitLod(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageSampleDrefImplicitLod(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageSampleDrefExplicitLod(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageGather(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageGatherDref(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageFetch(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageQueryDimensions(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageQueryLod(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageQuerySamples(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageGradient(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageRead(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBindlessImageWrite(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageSampleImplicitLod(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageSampleExplicitLod(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageSampleDrefImplicitLod(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageSampleDrefExplicitLod(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageGather(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageGatherDref(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageFetch(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageQueryDimensions(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageQueryLod(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageQuerySamples(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageGradient(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageRead(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitBoundImageWrite(EmitContext&) {
    throw LogicError("Unreachable instruction");
}

Id EmitImageSampleImplicitLod(EmitContext& ctx, IR::Inst* inst, const IR::Value& index, Id coords,
                              Id bias_lc, const IR::Value& offset) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    if (ctx.stage == Stage::Fragment) {
        const ImageOperands operands(ctx, info.has_bias != 0, false, info.has_lod_clamp != 0,
                                     bias_lc, offset);
        const Id texel{EmitTexel(&EmitContext::OpImageSparseSampleImplicitLod,
                                 &EmitContext::OpImageSampleImplicitLod, ctx, inst, info,
                                 Texture(ctx, info, index), coords, operands.MaskOptional(),
                                 operands.Span())};
        return ReadAttachment(ctx, AttachmentReadSelector(ctx, info), texel);
    } else {
        // We can't use implicit lods on non-fragment stages on SPIR-V. Maxwell hardware behaves as
        // if the lod was explicitly zero.  This may change on Turing with implicit compute
        // derivatives
        const Id lod{ctx.Const(0.0f)};
        const ImageOperands operands(ctx, false, true, info.has_lod_clamp != 0, lod, offset);
        return EmitTexel(&EmitContext::OpImageSparseSampleExplicitLod,
                         &EmitContext::OpImageSampleExplicitLod, ctx, inst, info,
                         Texture(ctx, info, index), coords, operands.Mask(), operands.Span());
    }
}

Id EmitImageSampleExplicitLod(EmitContext& ctx, IR::Inst* inst, const IR::Value& index, Id coords,
                              Id lod, const IR::Value& offset) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    const ImageOperands operands(ctx, false, true, false, lod, offset);
    const Id texel{EmitTexel(&EmitContext::OpImageSparseSampleExplicitLod,
                             &EmitContext::OpImageSampleExplicitLod, ctx, inst, info,
                             Texture(ctx, info, index), coords, operands.Mask(), operands.Span())};
    return ReadAttachment(ctx, AttachmentReadSelector(ctx, info), texel);
}

Id EmitImageSampleDrefImplicitLod(EmitContext& ctx, IR::Inst* inst, const IR::Value& index,
                                  Id coords, Id dref, Id bias_lc, const IR::Value& offset) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    if (ctx.stage == Stage::Fragment) {
        const ImageOperands operands(ctx, info.has_bias != 0, false, info.has_lod_clamp != 0,
                                     bias_lc, offset);
        return Emit(&EmitContext::OpImageSparseSampleDrefImplicitLod,
                    &EmitContext::OpImageSampleDrefImplicitLod, ctx, inst, ctx.F32[1],
                    Texture(ctx, info, index), coords, dref, operands.MaskOptional(),
                    operands.Span());
    } else {
        // Implicit lods in compute behave on hardware as if sampling from LOD 0.
        // This check is to ensure all drivers behave this way.
        const Id lod{ctx.Const(0.0f)};
        const ImageOperands operands(ctx, false, true, false, lod, offset);
        return Emit(&EmitContext::OpImageSparseSampleDrefExplicitLod,
                    &EmitContext::OpImageSampleDrefExplicitLod, ctx, inst, ctx.F32[1],
                    Texture(ctx, info, index), coords, dref, operands.Mask(), operands.Span());
    }
}

Id EmitImageSampleDrefExplicitLod(EmitContext& ctx, IR::Inst* inst, const IR::Value& index,
                                  Id coords, Id dref, Id lod, const IR::Value& offset) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    const ImageOperands operands(ctx, false, true, false, lod, offset);
    return Emit(&EmitContext::OpImageSparseSampleDrefExplicitLod,
                &EmitContext::OpImageSampleDrefExplicitLod, ctx, inst, ctx.F32[1],
                Texture(ctx, info, index), coords, dref, operands.Mask(), operands.Span());
}

bool IsDynamicPtp(IR::Inst* inst, const IR::Value& offset, const IR::Value& offset2) {
    if (offset2.IsEmpty() || offset.IsEmpty() ||
        inst->GetAssociatedPseudoOperation(IR::Opcode::GetSparseFromOp)) {
        return false;
    }
    const auto constant{[](const IR::Value& value) {
        return value.IsImmediate() || value.InstRecursive()->AreAllArgsImmediates();
    }};
    return !constant(offset) || !constant(offset2);
}

// Per-tap offsets the IR could not fold to constants (ConstOffsets must be constant): one gather
// per tap with a runtime Offset, keeping the i0,j0 texel (w) of each footprint.
template <typename GatherFn>
Id GatherDynamicPtp(EmitContext& ctx, const IR::Value& offset, const IR::Value& offset2,
                    GatherFn&& gather) {
    const std::array packed{ctx.Def(offset), ctx.Def(offset2)};
    std::array<Id, 4> texels;
    for (uint32_t tap = 0; tap < 4; ++tap) {
        const Id vector{packed[tap / 2]};
        const uint32_t first{(tap % 2) * 2};
        const Id x{ctx.OpBitcast(ctx.S32[1], ctx.OpCompositeExtract(ctx.U32[1], vector, first))};
        const Id y{ctx.OpBitcast(ctx.S32[1], ctx.OpCompositeExtract(ctx.U32[1], vector, first + 1))};
        const Id tap_offset{ctx.OpCompositeConstruct(ctx.S32[2], x, y)};
        texels[tap] = ctx.OpCompositeExtract(ctx.F32[1], gather(tap_offset), 3U);
    }
    return ctx.OpCompositeConstruct(ctx.F32[4], std::span<const Id>{texels.data(), texels.size()});
}

Id EmitImageGather(EmitContext& ctx, IR::Inst* inst, const IR::Value& index, Id coords,
                   const IR::Value& offset, const IR::Value& offset2) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    if (ctx.profile.need_gather_subpixel_offset) {
        coords = ImageGatherSubpixelOffset(ctx, info, TextureImage(ctx, info, index), coords);
    }
    if (IsDynamicPtp(inst, offset, offset2)) {
        const Id texture{Texture(ctx, info, index)};
        const Id component{ctx.Const(info.gather_component)};
        const Id type{TexelType(ctx, info)};
        return GatherDynamicPtp(ctx, offset, offset2, [&](Id tap_offset) {
            return TexelToFloat(ctx, type,
                                Decorate(ctx, inst,
                                         ctx.OpImageGather(type, texture, coords, component,
                                                           spv::ImageOperandsMask::Offset,
                                                           std::span<const Id>{&tap_offset, 1})));
        });
    }
    const ImageOperands operands(ctx, offset, offset2);
    const boost::container::static_vector<Id, 5> words{operands.MaskAndOperands()};
    return EmitTexel(&EmitContext::OpImageSparseGather, &EmitContext::OpImageGather, ctx, inst,
                     info, Texture(ctx, info, index), coords, ctx.Const(info.gather_component),
                     std::optional<spv::ImageOperandsMask>{},
                     std::span<const Id>{words.data(), words.size()});
}

Id EmitImageGatherDref(EmitContext& ctx, IR::Inst* inst, const IR::Value& index, Id coords,
                       const IR::Value& offset, const IR::Value& offset2, Id dref) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    if (ctx.profile.need_gather_subpixel_offset) {
        coords = ImageGatherSubpixelOffset(ctx, info, TextureImage(ctx, info, index), coords);
    }
    if (IsDynamicPtp(inst, offset, offset2)) {
        const Id texture{Texture(ctx, info, index)};
        return GatherDynamicPtp(ctx, offset, offset2, [&](Id tap_offset) {
            return Decorate(ctx, inst,
                            ctx.OpImageDrefGather(ctx.F32[4], texture, coords, dref,
                                                  spv::ImageOperandsMask::Offset,
                                                  std::span<const Id>{&tap_offset, 1}));
        });
    }
    const ImageOperands operands(ctx, offset, offset2);
    const boost::container::static_vector<Id, 5> words{operands.MaskAndOperands()};
    return Emit(&EmitContext::OpImageSparseDrefGather, &EmitContext::OpImageDrefGather, ctx, inst,
                ctx.F32[4], Texture(ctx, info, index), coords, dref,
                std::optional<spv::ImageOperandsMask>{},
                std::span<const Id>{words.data(), words.size()});
}

Id EmitImageFetch(EmitContext& ctx, IR::Inst* inst, const IR::Value& index, Id coords, Id offset,
                  Id lod, Id ms) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    AddOffsetToCoordinates(ctx, info, coords, offset);
    if (info.type == TextureType::Buffer) {
        lod = Id{};
        if (ctx.profile.texel_buffer_size_view) {
            coords = ctx.TexelBufferCoord(coords, TextureImage(ctx, info, index),
                                          TextureImage(ctx, info, index, true));
        }
    }
    if (Sirit::ValidId(ms)) {
        // This image is multisampled, lod must be implicit
        lod = Id{};
    }
    const std::optional<Id> selector{AttachmentReadSelector(ctx, info)};
    if (selector) {
        // Keep the fetch inside the null texture bound while an attachment is read
        const Id reads{ctx.OpINotEqual(ctx.U1, *selector, ctx.Const(0xFU))};
        coords = ctx.OpSelect(ctx.U32[2], Splat(ctx, reads, 2), ctx.Const(0U, 0U), coords);
    }
    const ImageOperands operands(lod, ms);
    const Id texel{EmitTexel(&EmitContext::OpImageSparseFetch, &EmitContext::OpImageFetch, ctx, inst,
                             info, TextureImage(ctx, info, index), coords,
                             operands.MaskOptional(), operands.Span())};
    return ReadAttachment(ctx, selector, texel);
}

Id EmitImageQueryDimensions(EmitContext& ctx, IR::Inst* inst, const IR::Value& index, Id lod,
                            const IR::Value& skip_mips_val) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    const Id image{TextureImage(ctx, info, index)};
    const Id zero{ctx.u32_zero_value};
    const bool skip_mips{skip_mips_val.U1()};
    const bool is_msaa{IsTextureMsaa(ctx, info)};
    // A multisampled image has one level, and SPIR-V does not allow querying it.
    const auto mips{[&] {
        return skip_mips ? zero
               : is_msaa ? ctx.Const(1U)
                         : ctx.OpImageQueryLevels(ctx.U32[1], image);
    }};
    const bool uses_lod{!is_msaa && info.type != TextureType::Buffer};
    const auto query{[&](Id type) {
        return uses_lod ? ctx.OpImageQuerySizeLod(type, image, lod)
                        : ctx.OpImageQuerySize(type, image);
    }};
    switch (info.type) {
    case TextureType::Color1D:
        return ctx.OpCompositeConstruct(ctx.U32[4], query(ctx.U32[1]), zero, zero, mips());
    case TextureType::ColorArray1D:
    case TextureType::Color2D:
    case TextureType::ColorCube:
    case TextureType::Color2DRect:
        return ctx.OpCompositeConstruct(ctx.U32[4], query(ctx.U32[2]), zero, mips());
    case TextureType::ColorArray2D:
    case TextureType::Color3D:
    case TextureType::ColorArrayCube:
        return ctx.OpCompositeConstruct(ctx.U32[4], query(ctx.U32[3]), mips());
    case TextureType::Buffer: {
        const Id size{ctx.profile.texel_buffer_size_view
                          ? ctx.OpImageQuerySize(ctx.U32[1], TextureImage(ctx, info, index, true))
                          : query(ctx.U32[1])};
        return ctx.OpCompositeConstruct(ctx.U32[4], size, zero, zero, mips());
    }
    }
    throw LogicError("Unspecified image type {}", info.type.Value());
}

Id EmitImageQueryLod(EmitContext& ctx, IR::Inst* inst, const IR::Value& index, Id coords) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    const Id zero{ctx.f32_zero_value};
    const Id sampler{Texture(ctx, info, index)};
    return ctx.OpCompositeConstruct(ctx.F32[4], ctx.OpImageQueryLod(ctx.F32[2], sampler, coords),
                                    zero, zero);
}

Id EmitImageQuerySamples(EmitContext& ctx, IR::Inst* inst, const IR::Value& index) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    // A texture only seen through single-sample accesses is bound without samples.
    if (!IsTextureMsaa(ctx, info)) {
        return ctx.Const(1U);
    }
    return ctx.OpImageQuerySamples(ctx.U32[1], TextureImage(ctx, info, index));
}

Id EmitImageGradient(EmitContext& ctx, IR::Inst* inst, const IR::Value& index, Id coords,
                     Id derivatives, const IR::Value& offset, Id lod_clamp) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    const ImageOperands operands = info.num_derivatives == 3
                              ? ImageOperands(ctx, info.has_lod_clamp != 0, derivatives,
                                              ctx.Def(offset), {}, lod_clamp)
                              : ImageOperands(ctx, info.has_lod_clamp != 0, derivatives,
                                              info.num_derivatives, offset, lod_clamp);
    const Id texel{EmitTexel(&EmitContext::OpImageSparseSampleExplicitLod,
                             &EmitContext::OpImageSampleExplicitLod, ctx, inst, info,
                             Texture(ctx, info, index), coords, operands.Mask(), operands.Span())};
    return ReadAttachment(ctx, AttachmentReadSelector(ctx, info), texel);
}

Id EmitImageRead(EmitContext& ctx, IR::Inst* inst, const IR::Value& index, Id coords) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    if (info.image_format == ImageFormat::Typeless && !ctx.profile.support_typeless_image_loads) {
        LOG_WARNING(Shader_SPIRV, "Typeless image read not supported by host");
        return ctx.ConstantNull(ctx.U32[4]);
    }
    const auto [image, is_integer] = Image(ctx, index, info);
    if (info.type == TextureType::Buffer && ctx.profile.texel_buffer_size_view) {
        coords = ctx.TexelBufferCoord(coords, image, Image(ctx, index, info, true).first);
    }
    // The result has the image's sampled type, the IR value is unsigned
    const bool is_signed{IsSignedStorage(ctx, info)};
    const Id result_type{is_signed ? ctx.S32[4] : is_integer ? ctx.U32[4] : ctx.F32[4]};
    Id color{Emit(&EmitContext::OpImageSparseRead, &EmitContext::OpImageRead, ctx, inst,
                  result_type, image, coords, std::nullopt, std::span<const Id>{})};
    if (!is_integer || is_signed) {
        color = ctx.OpBitcast(ctx.U32[4], color);
    }
    return color;
}

void EmitImageWrite(EmitContext& ctx, IR::Inst* inst, const IR::Value& index, Id coords, Id color) {
    const IR::TextureInstInfo info{inst->Flags<IR::TextureInstInfo>()};
    const auto [image, is_integer] = Image(ctx, index, info);
    if (info.type == TextureType::Buffer && ctx.profile.texel_buffer_size_view) {
        coords = ctx.TexelBufferCoord(coords, image, Image(ctx, index, info, true).first);
    }
    if (!is_integer) {
        color = ctx.OpBitcast(ctx.F32[4], color);
    } else if (IsSignedStorage(ctx, info)) {
        color = ctx.OpBitcast(ctx.S32[4], color);
    }
    ctx.OpImageWrite(image, coords, color);
    if (Sirit::ValidId(ctx.runtime_image_write_mask) && info.type != TextureType::Buffer &&
        !ctx.images[info.descriptor_index].is_integer &&
        ctx.images[info.descriptor_index].is_direct) {
        // Record the original handle once for the three numeric variants. The host
        // publishes only these images after dispatch, rather than the whole TIC pool.
        const Id handle = ctx.Def(index);
        const Id word = ctx.OpShiftRightLogical(ctx.U32[1], handle, ctx.Const(5U));
        const Id bit = ctx.OpBitwiseAnd(ctx.U32[1], handle, ctx.Const(31U));
        const Id pointer = ctx.OpAccessChain(ctx.runtime_image_write_mask_element,
                                            ctx.runtime_image_write_mask, ctx.Const(0U), word);
        ctx.OpAtomicOr(ctx.U32[1], pointer, ctx.Const(static_cast<uint32_t>(spv::Scope::Device)),
                       ctx.Const(0U), ctx.OpShiftLeftLogical(ctx.U32[1], ctx.Const(1U), bit));
    }
}

Id EmitIsTextureScaled(EmitContext& ctx, const IR::Value& index) {
    const Id member_index{ctx.Const(ctx.rescaling_textures_member_index)};
    return IsScaled(ctx, index, member_index, ctx.texture_rescaling_index);
}

Id EmitIsImageScaled(EmitContext& ctx, const IR::Value& index) {
    const Id member_index{ctx.Const(ctx.rescaling_images_member_index)};
    return IsScaled(ctx, index, member_index, ctx.image_rescaling_index);
}

} // namespace Shader::Backend::SPIRV
