// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "common/alignment.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/modifiers.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/ir/value.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/shader_info.h"

namespace Shader::Optimization {
namespace {
void AddConstantBufferDescriptor(Info& info, uint32_t index, uint32_t count) {
    if (count != 1) {
        throw NotImplementedException("Constant buffer descriptor indexing");
    }
    if ((info.constant_buffer_mask & (1U << index)) != 0) {
        return;
    }
    info.constant_buffer_mask |= 1U << index;

    boost::container::static_vector<ConstantBufferDescriptor, Info::MAX_CBUFS>& cbufs{info.constant_buffer_descriptors};
    cbufs.insert(std::ranges::lower_bound(cbufs, index, {}, &ConstantBufferDescriptor::index),
                 ConstantBufferDescriptor{
                     .index = index,
                     .count = 1,
                 });
}

void AddRegisterIndexedLdc(Info& info) {
    info.uses_cbuf_indirect = true;

    for (uint32_t i = 0; i < Info::MAX_INDIRECT_CBUFS; i++) {
        AddConstantBufferDescriptor(info, i, 1);

        // The shader can use any possible access size
        info.constant_buffer_used_sizes[i] = 0x10'000;
    }
}

uint32_t GetElementSize(IR::Type& used_type, Shader::IR::Opcode opcode) {
    switch (opcode) {
    case IR::Opcode::GetCbufU8:
    case IR::Opcode::GetCbufS8:
        used_type |= IR::Type::U8;
        return 1;
    case IR::Opcode::GetCbufU16:
    case IR::Opcode::GetCbufS16:
        used_type |= IR::Type::U16;
        return 2;
    case IR::Opcode::GetCbufU32:
        used_type |= IR::Type::U32;
        return 4;
    case IR::Opcode::GetCbufF32:
        used_type |= IR::Type::F32;
        return 4;
    case IR::Opcode::GetCbufU32x2:
        used_type |= IR::Type::U32x2;
        return 8;
    default:
        throw InvalidArgument("Invalid opcode {}", opcode);
    }
}

void GetPatch(Info& info, IR::Patch patch) {
    if (IR::IsGeneric(patch)) {
        info.uses_patches.at(IR::GenericPatchIndex(patch)) = true;
        return;
    }
    switch (patch) {
    case IR::Patch::TessellationLodLeft:
    case IR::Patch::TessellationLodTop:
    case IR::Patch::TessellationLodRight:
    case IR::Patch::TessellationLodBottom:
        info.loads_tess_level_outer = true;
        break;
    case IR::Patch::TessellationLodInteriorU:
    case IR::Patch::TessellationLodInteriorV:
        info.loads_tess_level_inner = true;
        break;
    default:
        throw NotImplementedException("Get patch {}", patch);
    }
}

void SetPatch(Info& info, IR::Patch patch) {
    if (IR::IsGeneric(patch)) {
        info.uses_patches.at(IR::GenericPatchIndex(patch)) = true;
        return;
    }
    switch (patch) {
    case IR::Patch::TessellationLodLeft:
    case IR::Patch::TessellationLodTop:
    case IR::Patch::TessellationLodRight:
    case IR::Patch::TessellationLodBottom:
        info.stores_tess_level_outer = true;
        break;
    case IR::Patch::TessellationLodInteriorU:
    case IR::Patch::TessellationLodInteriorV:
        info.stores_tess_level_inner = true;
        break;
    default:
        throw NotImplementedException("Set patch {}", patch);
    }
}

void CheckCBufNVN(Info& info, IR::Inst& inst) {
    const IR::Value cbuf_index{inst.Arg(0)};
    if (!cbuf_index.IsImmediate()) {
        info.nvn_buffer_used.set();
        return;
    }
    const uint32_t index{cbuf_index.U32()};
    if (index != 0) {
        return;
    }
    const IR::Value cbuf_offset{inst.Arg(1)};
    if (!cbuf_offset.IsImmediate()) {
        info.nvn_buffer_used.set();
        return;
    }
    const uint32_t offset{cbuf_offset.U32()};
    const uint32_t descriptor_size{Info::NVN_STORAGE_BUFFER_DESCRIPTOR_SIZE};
    const uint32_t upper_limit{info.nvn_buffer_base +
                          descriptor_size * static_cast<uint32_t>(Info::NUM_NVN_STORAGE_BUFFERS)};
    if (offset >= info.nvn_buffer_base && offset < upper_limit) {
        const std::size_t nvn_index{(offset - info.nvn_buffer_base) / descriptor_size};
        info.nvn_buffer_used.set(nvn_index, true);
    }
}

void VisitUsages(Info& info, IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::CompositeConstructF16x2:
    case IR::Opcode::CompositeConstructF16x3:
    case IR::Opcode::CompositeConstructF16x4:
    case IR::Opcode::CompositeExtractF16x2:
    case IR::Opcode::CompositeExtractF16x3:
    case IR::Opcode::CompositeExtractF16x4:
    case IR::Opcode::CompositeInsertF16x2:
    case IR::Opcode::CompositeInsertF16x3:
    case IR::Opcode::CompositeInsertF16x4:
    case IR::Opcode::SelectF16:
    case IR::Opcode::BitCastU16F16:
    case IR::Opcode::BitCastF16U16:
    case IR::Opcode::PackFloat2x16:
    case IR::Opcode::UnpackFloat2x16:
    case IR::Opcode::ConvertS16F16:
    case IR::Opcode::ConvertS32F16:
    case IR::Opcode::ConvertS64F16:
    case IR::Opcode::ConvertU16F16:
    case IR::Opcode::ConvertU32F16:
    case IR::Opcode::ConvertU64F16:
    case IR::Opcode::ConvertF16S8:
    case IR::Opcode::ConvertF16S16:
    case IR::Opcode::ConvertF16S32:
    case IR::Opcode::ConvertF16S64:
    case IR::Opcode::ConvertF16U8:
    case IR::Opcode::ConvertF16U16:
    case IR::Opcode::ConvertF16U32:
    case IR::Opcode::ConvertF16U64:
    case IR::Opcode::ConvertF16F32:
    case IR::Opcode::ConvertF32F16:
    case IR::Opcode::FPAbs16:
    case IR::Opcode::FPAdd16:
    case IR::Opcode::FPCeil16:
    case IR::Opcode::FPFloor16:
    case IR::Opcode::FPFma16:
    case IR::Opcode::FPMul16:
    case IR::Opcode::FPNeg16:
    case IR::Opcode::FPRoundEven16:
    case IR::Opcode::FPSaturate16:
    case IR::Opcode::FPClamp16:
    case IR::Opcode::FPTrunc16:
    case IR::Opcode::FPOrdEqual16:
    case IR::Opcode::FPUnordEqual16:
    case IR::Opcode::FPOrdNotEqual16:
    case IR::Opcode::FPUnordNotEqual16:
    case IR::Opcode::FPOrdLessThan16:
    case IR::Opcode::FPUnordLessThan16:
    case IR::Opcode::FPOrdGreaterThan16:
    case IR::Opcode::FPUnordGreaterThan16:
    case IR::Opcode::FPOrdLessThanEqual16:
    case IR::Opcode::FPUnordLessThanEqual16:
    case IR::Opcode::FPOrdGreaterThanEqual16:
    case IR::Opcode::FPUnordGreaterThanEqual16:
    case IR::Opcode::FPIsNan16:
    case IR::Opcode::GlobalAtomicAddF16x2:
    case IR::Opcode::GlobalAtomicMinF16x2:
    case IR::Opcode::GlobalAtomicMaxF16x2:
    case IR::Opcode::StorageAtomicAddF16x2:
    case IR::Opcode::StorageAtomicMinF16x2:
    case IR::Opcode::StorageAtomicMaxF16x2:
        info.uses_fp16 = true;
        break;
    case IR::Opcode::CompositeConstructF64x2:
    case IR::Opcode::CompositeConstructF64x3:
    case IR::Opcode::CompositeConstructF64x4:
    case IR::Opcode::CompositeExtractF64x2:
    case IR::Opcode::CompositeExtractF64x3:
    case IR::Opcode::CompositeExtractF64x4:
    case IR::Opcode::CompositeInsertF64x2:
    case IR::Opcode::CompositeInsertF64x3:
    case IR::Opcode::CompositeInsertF64x4:
    case IR::Opcode::SelectF64:
    case IR::Opcode::BitCastU64F64:
    case IR::Opcode::BitCastF64U64:
    case IR::Opcode::PackDouble2x32:
    case IR::Opcode::UnpackDouble2x32:
    case IR::Opcode::FPAbs64:
    case IR::Opcode::FPAdd64:
    case IR::Opcode::FPCeil64:
    case IR::Opcode::FPFloor64:
    case IR::Opcode::FPFma64:
    case IR::Opcode::FPMax64:
    case IR::Opcode::FPMin64:
    case IR::Opcode::FPMul64:
    case IR::Opcode::FPNeg64:
    case IR::Opcode::FPRecip64:
    case IR::Opcode::FPRecipSqrt64:
    case IR::Opcode::FPRoundEven64:
    case IR::Opcode::FPSaturate64:
    case IR::Opcode::FPClamp64:
    case IR::Opcode::FPTrunc64:
    case IR::Opcode::FPOrdEqual64:
    case IR::Opcode::FPUnordEqual64:
    case IR::Opcode::FPOrdNotEqual64:
    case IR::Opcode::FPUnordNotEqual64:
    case IR::Opcode::FPOrdLessThan64:
    case IR::Opcode::FPUnordLessThan64:
    case IR::Opcode::FPOrdGreaterThan64:
    case IR::Opcode::FPUnordGreaterThan64:
    case IR::Opcode::FPOrdLessThanEqual64:
    case IR::Opcode::FPUnordLessThanEqual64:
    case IR::Opcode::FPOrdGreaterThanEqual64:
    case IR::Opcode::FPUnordGreaterThanEqual64:
    case IR::Opcode::FPIsNan64:
    case IR::Opcode::ConvertS16F64:
    case IR::Opcode::ConvertS32F64:
    case IR::Opcode::ConvertS64F64:
    case IR::Opcode::ConvertU16F64:
    case IR::Opcode::ConvertU32F64:
    case IR::Opcode::ConvertU64F64:
    case IR::Opcode::ConvertF32F64:
    case IR::Opcode::ConvertF64F32:
    case IR::Opcode::ConvertF64S8:
    case IR::Opcode::ConvertF64S16:
    case IR::Opcode::ConvertF64S32:
    case IR::Opcode::ConvertF64S64:
    case IR::Opcode::ConvertF64U8:
    case IR::Opcode::ConvertF64U16:
    case IR::Opcode::ConvertF64U32:
    case IR::Opcode::ConvertF64U64:
        info.uses_fp64 = true;
        break;
    default:
        break;
    }
    switch (inst.GetOpcode()) {
    case IR::Opcode::GetCbufU8:
    case IR::Opcode::GetCbufS8:
    case IR::Opcode::UndefU8:
    case IR::Opcode::LoadGlobalU8:
    case IR::Opcode::LoadGlobalS8:
    case IR::Opcode::WriteGlobalU8:
    case IR::Opcode::WriteGlobalS8:
    case IR::Opcode::LoadStorageU8:
    case IR::Opcode::LoadStorageS8:
    case IR::Opcode::WriteStorageU8:
    case IR::Opcode::WriteStorageS8:
    case IR::Opcode::LoadSharedU8:
    case IR::Opcode::LoadSharedS8:
    case IR::Opcode::WriteSharedU8:
    case IR::Opcode::SelectU8:
    case IR::Opcode::ConvertF16S8:
    case IR::Opcode::ConvertF16U8:
    case IR::Opcode::ConvertF32S8:
    case IR::Opcode::ConvertF32U8:
    case IR::Opcode::ConvertF64S8:
    case IR::Opcode::ConvertF64U8:
        info.uses_int8 = true;
        break;
    default:
        break;
    }
    switch (inst.GetOpcode()) {
    case IR::Opcode::GetCbufU16:
    case IR::Opcode::GetCbufS16:
    case IR::Opcode::UndefU16:
    case IR::Opcode::LoadGlobalU16:
    case IR::Opcode::LoadGlobalS16:
    case IR::Opcode::WriteGlobalU16:
    case IR::Opcode::WriteGlobalS16:
    case IR::Opcode::LoadStorageU16:
    case IR::Opcode::LoadStorageS16:
    case IR::Opcode::WriteStorageU16:
    case IR::Opcode::WriteStorageS16:
    case IR::Opcode::LoadSharedU16:
    case IR::Opcode::LoadSharedS16:
    case IR::Opcode::WriteSharedU16:
    case IR::Opcode::SelectU16:
    case IR::Opcode::BitCastU16F16:
    case IR::Opcode::BitCastF16U16:
    case IR::Opcode::ConvertS16F16:
    case IR::Opcode::ConvertS16F32:
    case IR::Opcode::ConvertS16F64:
    case IR::Opcode::ConvertU16F16:
    case IR::Opcode::ConvertU16F32:
    case IR::Opcode::ConvertU16F64:
    case IR::Opcode::ConvertF16S16:
    case IR::Opcode::ConvertF16U16:
    case IR::Opcode::ConvertF32S16:
    case IR::Opcode::ConvertF32U16:
    case IR::Opcode::ConvertF64S16:
    case IR::Opcode::ConvertF64U16:
        info.uses_int16 = true;
        break;
    default:
        break;
    }
    switch (inst.GetOpcode()) {
    case IR::Opcode::UndefU64:
    case IR::Opcode::LoadGlobalU8:
    case IR::Opcode::LoadGlobalS8:
    case IR::Opcode::LoadGlobalU16:
    case IR::Opcode::LoadGlobalS16:
    case IR::Opcode::LoadGlobal32:
    case IR::Opcode::LoadGlobal64:
    case IR::Opcode::LoadGlobal128:
    case IR::Opcode::WriteGlobalU8:
    case IR::Opcode::WriteGlobalS8:
    case IR::Opcode::WriteGlobalU16:
    case IR::Opcode::WriteGlobalS16:
    case IR::Opcode::WriteGlobal32:
    case IR::Opcode::WriteGlobal64:
    case IR::Opcode::WriteGlobal128:
    case IR::Opcode::SelectU64:
    case IR::Opcode::BitCastU64F64:
    case IR::Opcode::BitCastF64U64:
    case IR::Opcode::PackUint2x32:
    case IR::Opcode::UnpackUint2x32:
    case IR::Opcode::IAdd64:
    case IR::Opcode::ISub64:
    case IR::Opcode::INeg64:
    case IR::Opcode::ShiftLeftLogical64:
    case IR::Opcode::ShiftRightLogical64:
    case IR::Opcode::ShiftRightArithmetic64:
    case IR::Opcode::ConvertS64F16:
    case IR::Opcode::ConvertS64F32:
    case IR::Opcode::ConvertS64F64:
    case IR::Opcode::ConvertU64F16:
    case IR::Opcode::ConvertU64F32:
    case IR::Opcode::ConvertU64F64:
    case IR::Opcode::ConvertU64U32:
    case IR::Opcode::ConvertU32U64:
    case IR::Opcode::ConvertF16U64:
    case IR::Opcode::ConvertF32U64:
    case IR::Opcode::ConvertF64U64:
    case IR::Opcode::SharedAtomicExchange64:
    case IR::Opcode::GlobalAtomicIAdd64:
    case IR::Opcode::GlobalAtomicSMin64:
    case IR::Opcode::GlobalAtomicUMin64:
    case IR::Opcode::GlobalAtomicSMax64:
    case IR::Opcode::GlobalAtomicUMax64:
    case IR::Opcode::GlobalAtomicAnd64:
    case IR::Opcode::GlobalAtomicOr64:
    case IR::Opcode::GlobalAtomicXor64:
    case IR::Opcode::GlobalAtomicExchange64:
    case IR::Opcode::GlobalAtomicCompareExchange64:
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
        info.uses_int64 = true;
        break;
    default:
        break;
    }
    switch (inst.GetOpcode()) {
    case IR::Opcode::WriteGlobalU8:
    case IR::Opcode::WriteGlobalS8:
    case IR::Opcode::WriteGlobalU16:
    case IR::Opcode::WriteGlobalS16:
    case IR::Opcode::WriteGlobal32:
    case IR::Opcode::WriteGlobal64:
    case IR::Opcode::WriteGlobal128:
    case IR::Opcode::GlobalAtomicIAdd32:
    case IR::Opcode::GlobalAtomicSMin32:
    case IR::Opcode::GlobalAtomicUMin32:
    case IR::Opcode::GlobalAtomicSMax32:
    case IR::Opcode::GlobalAtomicUMax32:
    case IR::Opcode::GlobalAtomicInc32:
    case IR::Opcode::GlobalAtomicDec32:
    case IR::Opcode::GlobalAtomicAnd32:
    case IR::Opcode::GlobalAtomicOr32:
    case IR::Opcode::GlobalAtomicXor32:
    case IR::Opcode::GlobalAtomicExchange32:
    case IR::Opcode::GlobalAtomicCompareExchange32:
    case IR::Opcode::GlobalAtomicIAdd64:
    case IR::Opcode::GlobalAtomicSMin64:
    case IR::Opcode::GlobalAtomicUMin64:
    case IR::Opcode::GlobalAtomicSMax64:
    case IR::Opcode::GlobalAtomicUMax64:
    case IR::Opcode::GlobalAtomicAnd64:
    case IR::Opcode::GlobalAtomicOr64:
    case IR::Opcode::GlobalAtomicXor64:
    case IR::Opcode::GlobalAtomicExchange64:
    case IR::Opcode::GlobalAtomicCompareExchange64:
    case IR::Opcode::GlobalAtomicIAdd32x2:
    case IR::Opcode::GlobalAtomicSMin32x2:
    case IR::Opcode::GlobalAtomicUMin32x2:
    case IR::Opcode::GlobalAtomicSMax32x2:
    case IR::Opcode::GlobalAtomicUMax32x2:
    case IR::Opcode::GlobalAtomicAnd32x2:
    case IR::Opcode::GlobalAtomicOr32x2:
    case IR::Opcode::GlobalAtomicXor32x2:
    case IR::Opcode::GlobalAtomicExchange32x2:
    case IR::Opcode::GlobalAtomicCompareExchange32x2:
    case IR::Opcode::GlobalAtomicAddF32:
    case IR::Opcode::GlobalAtomicAddF16x2:
    case IR::Opcode::GlobalAtomicAddF32x2:
    case IR::Opcode::GlobalAtomicMinF16x2:
    case IR::Opcode::GlobalAtomicMinF32x2:
    case IR::Opcode::GlobalAtomicMaxF16x2:
    case IR::Opcode::GlobalAtomicMaxF32x2:
        info.stores_global_memory = true;
        [[fallthrough]];
    case IR::Opcode::LoadGlobalU8:
    case IR::Opcode::LoadGlobalS8:
    case IR::Opcode::LoadGlobalU16:
    case IR::Opcode::LoadGlobalS16:
    case IR::Opcode::LoadGlobal32:
    case IR::Opcode::LoadGlobal64:
    case IR::Opcode::LoadGlobal128:
        info.uses_int64 = true;
        info.uses_global_memory = true;
        info.used_constant_buffer_types |= IR::Type::U32 | IR::Type::U32x2;
        info.used_storage_buffer_types |= IR::Type::U32 | IR::Type::U32x2 | IR::Type::U32x4;
        break;
    case IR::Opcode::LoadLocal:
    case IR::Opcode::WriteLocal:
        info.uses_local_memory = true;
        break;
    default:
        break;
    }
    switch (inst.GetOpcode()) {
    case IR::Opcode::DemoteToHelperInvocation:
        info.uses_demote_to_helper_invocation = true;
        break;
    case IR::Opcode::GetAttribute:
    case IR::Opcode::GetAttributeU32:
        info.loads.mask[static_cast<size_t>(inst.Arg(0).Attribute())] = true;
        break;
    case IR::Opcode::SetAttribute:
        info.stores.mask[static_cast<size_t>(inst.Arg(0).Attribute())] = true;
        break;
    case IR::Opcode::GetPatch:
        GetPatch(info, inst.Arg(0).Patch());
        break;
    case IR::Opcode::SetPatch:
        SetPatch(info, inst.Arg(0).Patch());
        break;
    case IR::Opcode::GetAttributeIndexed:
        info.loads_indexed_attributes = true;
        break;
    case IR::Opcode::SetAttributeIndexed:
        info.stores_indexed_attributes = true;
        break;
    case IR::Opcode::SetFragColor:
        info.stores_frag_color[inst.Arg(0).U32()] = true;
        if (inst.Arg(1).U32() == 3) {
            info.stores_frag_alpha[inst.Arg(0).U32()] = true;
        }
        break;
    case IR::Opcode::SetSampleMask:
        info.stores_sample_mask = true;
        break;
    case IR::Opcode::SetFragDepth:
        info.stores_frag_depth = true;
        break;
    case IR::Opcode::WorkgroupId:
        info.uses_workgroup_id = true;
        break;
    case IR::Opcode::LocalInvocationId:
        info.uses_local_invocation_id = true;
        break;
    case IR::Opcode::InvocationId:
        info.uses_invocation_id = true;
        break;
    case IR::Opcode::InvocationInfo:
        info.uses_invocation_info = true;
        break;
    case IR::Opcode::SampleId:
        info.uses_sample_id = true;
        break;
    case IR::Opcode::SampleMaskIn:
        info.uses_sample_mask_in = true;
        break;
    case IR::Opcode::IsHelperInvocation:
        info.uses_is_helper_invocation = true;
        break;
    case IR::Opcode::ResolutionDownFactor:
    case IR::Opcode::IsTextureScaled:
    case IR::Opcode::IsImageScaled:
        info.uses_rescaling_uniform = true;
        break;
    case IR::Opcode::LaneId:
        info.uses_subgroup_invocation_id = true;
        break;
    case IR::Opcode::ShuffleIndex:
    case IR::Opcode::ShuffleUp:
    case IR::Opcode::ShuffleDown:
    case IR::Opcode::ShuffleButterfly:
        info.uses_subgroup_shuffles = true;
        break;
    case IR::Opcode::GetCbufU8:
    case IR::Opcode::GetCbufS8:
    case IR::Opcode::GetCbufU16:
    case IR::Opcode::GetCbufS16:
    case IR::Opcode::GetCbufU32:
    case IR::Opcode::GetCbufF32:
    case IR::Opcode::GetCbufU32x2: {
        const IR::Value index{inst.Arg(0)};
        const IR::Value offset{inst.Arg(1)};
        if (index.IsImmediate()) {
            AddConstantBufferDescriptor(info, index.U32(), 1);
            uint32_t element_size = GetElementSize(info.used_constant_buffer_types, inst.GetOpcode());
            uint32_t& size{info.constant_buffer_used_sizes[index.U32()]};
            if (offset.IsImmediate()) {
                size = Common::AlignUp(std::max(size, offset.U32() + element_size), 16u);
            } else {
                size = 0x10'000;
            }
        } else {
            AddRegisterIndexedLdc(info);
            GetElementSize(info.used_indirect_cbuf_types, inst.GetOpcode());
        }
        break;
    }
    case IR::Opcode::BindlessImageSampleImplicitLod:
    case IR::Opcode::BindlessImageSampleExplicitLod:
    case IR::Opcode::BindlessImageSampleDrefImplicitLod:
    case IR::Opcode::BindlessImageSampleDrefExplicitLod:
    case IR::Opcode::BindlessImageGather:
    case IR::Opcode::BindlessImageGatherDref:
    case IR::Opcode::BindlessImageFetch:
    case IR::Opcode::BindlessImageQueryDimensions:
    case IR::Opcode::BindlessImageQueryLod:
    case IR::Opcode::BindlessImageQuerySamples:
    case IR::Opcode::BindlessImageGradient:
    case IR::Opcode::BoundImageSampleImplicitLod:
    case IR::Opcode::BoundImageSampleExplicitLod:
    case IR::Opcode::BoundImageSampleDrefImplicitLod:
    case IR::Opcode::BoundImageSampleDrefExplicitLod:
    case IR::Opcode::BoundImageGather:
    case IR::Opcode::BoundImageGatherDref:
    case IR::Opcode::BoundImageFetch:
    case IR::Opcode::BoundImageQueryDimensions:
    case IR::Opcode::BoundImageQueryLod:
    case IR::Opcode::BoundImageQuerySamples:
    case IR::Opcode::BoundImageGradient:
    case IR::Opcode::ImageGather:
    case IR::Opcode::ImageGatherDref:
    case IR::Opcode::ImageFetch:
    case IR::Opcode::ImageQueryDimensions:
    case IR::Opcode::ImageQuerySamples:
    case IR::Opcode::ImageGradient: {
        const TextureType type{inst.Flags<IR::TextureInstInfo>().type};
        info.uses_sampled_1d |= type == TextureType::Color1D || type == TextureType::ColorArray1D;
        info.uses_sparse_residency |=
            inst.GetAssociatedPseudoOperation(IR::Opcode::GetSparseFromOp) != nullptr;
        break;
    }
    case IR::Opcode::ImageSampleImplicitLod:
    case IR::Opcode::ImageSampleExplicitLod:
    case IR::Opcode::ImageSampleDrefImplicitLod:
    case IR::Opcode::ImageSampleDrefExplicitLod:
    case IR::Opcode::ImageQueryLod: {
        const IR::TextureInstInfo flags{inst.Flags<IR::TextureInstInfo>()};
        const TextureType type{flags.type};
        info.uses_sampled_1d |= type == TextureType::Color1D || type == TextureType::ColorArray1D;
        info.uses_shadow_lod |= flags.is_depth != 0;
        info.uses_sparse_residency |=
            inst.GetAssociatedPseudoOperation(IR::Opcode::GetSparseFromOp) != nullptr;
        break;
    }
    case IR::Opcode::ImageRead: {
        const IR::TextureInstInfo flags{inst.Flags<IR::TextureInstInfo>()};
        info.uses_typeless_image_reads |= flags.image_format == ImageFormat::Typeless;
        info.uses_sparse_residency |=
            inst.GetAssociatedPseudoOperation(IR::Opcode::GetSparseFromOp) != nullptr;
        break;
    }
    case IR::Opcode::ImageWrite: {
        const IR::TextureInstInfo flags{inst.Flags<IR::TextureInstInfo>()};
        info.uses_typeless_image_writes |= flags.image_format == ImageFormat::Typeless;
        info.uses_image_buffers |= flags.type == TextureType::Buffer;
        break;
    }
    case IR::Opcode::SubgroupEqMask:
    case IR::Opcode::SubgroupLtMask:
    case IR::Opcode::SubgroupLeMask:
    case IR::Opcode::SubgroupGtMask:
    case IR::Opcode::SubgroupGeMask:
        info.uses_subgroup_mask = true;
        break;
    case IR::Opcode::VoteAll:
    case IR::Opcode::VoteAny:
    case IR::Opcode::VoteEqual:
    case IR::Opcode::SubgroupBallot:
        info.uses_subgroup_vote = true;
        break;
    case IR::Opcode::FSwizzleAdd:
        info.uses_fswzadd = true;
        break;
    case IR::Opcode::DPdxFine:
    case IR::Opcode::DPdyFine:
    case IR::Opcode::DPdxCoarse:
    case IR::Opcode::DPdyCoarse:
        info.uses_derivatives = true;
        break;
    case IR::Opcode::LoadStorageU8:
    case IR::Opcode::LoadStorageS8:
    case IR::Opcode::WriteStorageU8:
    case IR::Opcode::WriteStorageS8:
        info.used_storage_buffer_types |= IR::Type::U8;
        break;
    case IR::Opcode::LoadStorageU16:
    case IR::Opcode::LoadStorageS16:
    case IR::Opcode::WriteStorageU16:
    case IR::Opcode::WriteStorageS16:
        info.used_storage_buffer_types |= IR::Type::U16;
        break;
    case IR::Opcode::LoadStorage32:
    case IR::Opcode::WriteStorage32:
    case IR::Opcode::StorageAtomicIAdd32:
    case IR::Opcode::StorageAtomicUMin32:
    case IR::Opcode::StorageAtomicUMax32:
    case IR::Opcode::StorageAtomicAnd32:
    case IR::Opcode::StorageAtomicOr32:
    case IR::Opcode::StorageAtomicXor32:
    case IR::Opcode::StorageAtomicExchange32:
    case IR::Opcode::StorageAtomicCompareExchange32:
        info.used_storage_buffer_types |= IR::Type::U32;
        break;
    case IR::Opcode::LoadStorage64:
    case IR::Opcode::WriteStorage64:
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
        info.used_storage_buffer_types |= IR::Type::U32x2;
        break;
    case IR::Opcode::LoadStorage128:
    case IR::Opcode::WriteStorage128:
        info.used_storage_buffer_types |= IR::Type::U32x4;
        break;
    case IR::Opcode::SharedAtomicSMin32:
        info.uses_atomic_s32_min = true;
        break;
    case IR::Opcode::SharedAtomicSMax32:
        info.uses_atomic_s32_max = true;
        break;
    case IR::Opcode::SharedAtomicInc32:
        info.uses_shared_increment = true;
        break;
    case IR::Opcode::SharedAtomicDec32:
        info.uses_shared_decrement = true;
        break;
    case IR::Opcode::SharedAtomicExchange64:
        info.uses_int64_bit_atomics = true;
        break;
    case IR::Opcode::GlobalAtomicInc32:
    case IR::Opcode::StorageAtomicInc32:
        info.used_storage_buffer_types |= IR::Type::U32;
        info.uses_global_increment = true;
        break;
    case IR::Opcode::GlobalAtomicDec32:
    case IR::Opcode::StorageAtomicDec32:
        info.used_storage_buffer_types |= IR::Type::U32;
        info.uses_global_decrement = true;
        break;
    case IR::Opcode::GlobalAtomicAddF32:
    case IR::Opcode::StorageAtomicAddF32:
        info.used_storage_buffer_types |= IR::Type::U32;
        info.uses_atomic_f32_add = true;
        break;
    case IR::Opcode::GlobalAtomicAddF16x2:
    case IR::Opcode::StorageAtomicAddF16x2:
        info.used_storage_buffer_types |= IR::Type::U32;
        info.uses_atomic_f16x2_add = true;
        break;
    case IR::Opcode::GlobalAtomicAddF32x2:
    case IR::Opcode::StorageAtomicAddF32x2:
        info.used_storage_buffer_types |= IR::Type::U32;
        info.uses_atomic_f32x2_add = true;
        break;
    case IR::Opcode::GlobalAtomicMinF16x2:
    case IR::Opcode::StorageAtomicMinF16x2:
        info.used_storage_buffer_types |= IR::Type::U32;
        info.uses_atomic_f16x2_min = true;
        break;
    case IR::Opcode::GlobalAtomicMinF32x2:
    case IR::Opcode::StorageAtomicMinF32x2:
        info.used_storage_buffer_types |= IR::Type::U32;
        info.uses_atomic_f32x2_min = true;
        break;
    case IR::Opcode::GlobalAtomicMaxF16x2:
    case IR::Opcode::StorageAtomicMaxF16x2:
        info.used_storage_buffer_types |= IR::Type::U32;
        info.uses_atomic_f16x2_max = true;
        break;
    case IR::Opcode::GlobalAtomicMaxF32x2:
    case IR::Opcode::StorageAtomicMaxF32x2:
        info.used_storage_buffer_types |= IR::Type::U32;
        info.uses_atomic_f32x2_max = true;
        break;
    case IR::Opcode::StorageAtomicSMin32:
        info.used_storage_buffer_types |= IR::Type::U32;
        info.uses_atomic_s32_min = true;
        break;
    case IR::Opcode::StorageAtomicSMax32:
        info.used_storage_buffer_types |= IR::Type::U32;
        info.uses_atomic_s32_max = true;
        break;
    case IR::Opcode::GlobalAtomicIAdd64:
    case IR::Opcode::GlobalAtomicSMin64:
    case IR::Opcode::GlobalAtomicUMin64:
    case IR::Opcode::GlobalAtomicSMax64:
    case IR::Opcode::GlobalAtomicUMax64:
    case IR::Opcode::GlobalAtomicAnd64:
    case IR::Opcode::GlobalAtomicOr64:
    case IR::Opcode::GlobalAtomicXor64:
    case IR::Opcode::GlobalAtomicExchange64:
    case IR::Opcode::GlobalAtomicCompareExchange64:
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
        info.used_storage_buffer_types |= IR::Type::U64 | IR::Type::U32x2;
        info.uses_int64_bit_atomics = true;
        break;
    case IR::Opcode::BindlessImageAtomicIAdd32:
    case IR::Opcode::BindlessImageAtomicSMin32:
    case IR::Opcode::BindlessImageAtomicUMin32:
    case IR::Opcode::BindlessImageAtomicSMax32:
    case IR::Opcode::BindlessImageAtomicUMax32:
    case IR::Opcode::BindlessImageAtomicInc32:
    case IR::Opcode::BindlessImageAtomicDec32:
    case IR::Opcode::BindlessImageAtomicAnd32:
    case IR::Opcode::BindlessImageAtomicOr32:
    case IR::Opcode::BindlessImageAtomicXor32:
    case IR::Opcode::BindlessImageAtomicExchange32:
    case IR::Opcode::BoundImageAtomicIAdd32:
    case IR::Opcode::BoundImageAtomicSMin32:
    case IR::Opcode::BoundImageAtomicUMin32:
    case IR::Opcode::BoundImageAtomicSMax32:
    case IR::Opcode::BoundImageAtomicUMax32:
    case IR::Opcode::BoundImageAtomicInc32:
    case IR::Opcode::BoundImageAtomicDec32:
    case IR::Opcode::BoundImageAtomicAnd32:
    case IR::Opcode::BoundImageAtomicOr32:
    case IR::Opcode::BoundImageAtomicXor32:
    case IR::Opcode::BoundImageAtomicExchange32:
    case IR::Opcode::ImageAtomicIAdd32:
    case IR::Opcode::ImageAtomicSMin32:
    case IR::Opcode::ImageAtomicUMin32:
    case IR::Opcode::ImageAtomicSMax32:
    case IR::Opcode::ImageAtomicUMax32:
    case IR::Opcode::ImageAtomicInc32:
    case IR::Opcode::ImageAtomicDec32:
    case IR::Opcode::ImageAtomicAnd32:
    case IR::Opcode::ImageAtomicOr32:
    case IR::Opcode::ImageAtomicXor32:
    case IR::Opcode::ImageAtomicExchange32:
        info.uses_atomic_image_u32 = true;
        break;
    default:
        break;
    }
}

void VisitFpModifiers(Info& info, IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::ConvertF16F32:
    case IR::Opcode::ConvertF32F16: {
        const IR::FmzMode fmz_mode{inst.Flags<IR::FpControl>().fmz_mode};
        if (fmz_mode != IR::FmzMode::FTZ && fmz_mode != IR::FmzMode::FMZ) {
            info.uses_fp16_denorm_conversions = true;
        }
        break;
    }
    default:
        break;
    }
    switch (inst.GetOpcode()) {
    case IR::Opcode::FPAdd16:
    case IR::Opcode::FPFma16:
    case IR::Opcode::FPMul16:
    case IR::Opcode::FPRoundEven16:
    case IR::Opcode::FPFloor16:
    case IR::Opcode::FPCeil16:
    case IR::Opcode::FPTrunc16: {
        const IR::FpControl control{inst.Flags<IR::FpControl>()};
        switch (control.fmz_mode) {
        case IR::FmzMode::DontCare:
            break;
        case IR::FmzMode::FTZ:
        case IR::FmzMode::FMZ:
            info.uses_fp16_denorms_flush = true;
            break;
        case IR::FmzMode::None:
            info.uses_fp16_denorms_preserve = true;
            break;
        }
        break;
    }
    case IR::Opcode::FPAdd32:
    case IR::Opcode::FPFma32:
    case IR::Opcode::FPMul32:
    case IR::Opcode::FPRoundEven32:
    case IR::Opcode::FPFloor32:
    case IR::Opcode::FPCeil32:
    case IR::Opcode::FPTrunc32:
    case IR::Opcode::FPOrdEqual32:
    case IR::Opcode::FPUnordEqual32:
    case IR::Opcode::FPOrdNotEqual32:
    case IR::Opcode::FPUnordNotEqual32:
    case IR::Opcode::FPOrdLessThan32:
    case IR::Opcode::FPUnordLessThan32:
    case IR::Opcode::FPOrdGreaterThan32:
    case IR::Opcode::FPUnordGreaterThan32:
    case IR::Opcode::FPOrdLessThanEqual32:
    case IR::Opcode::FPUnordLessThanEqual32:
    case IR::Opcode::FPOrdGreaterThanEqual32:
    case IR::Opcode::FPUnordGreaterThanEqual32:
    case IR::Opcode::ConvertF16F32:
    case IR::Opcode::ConvertF64F32: {
        const IR::FpControl control{inst.Flags<IR::FpControl>()};
        switch (control.fmz_mode) {
        case IR::FmzMode::DontCare:
            break;
        case IR::FmzMode::FTZ:
        case IR::FmzMode::FMZ:
            info.uses_fp32_denorms_flush = true;
            break;
        case IR::FmzMode::None:
            info.uses_fp32_denorms_preserve = true;
            break;
        }
        break;
    }
    default:
        break;
    }
}

void VisitCbufs(Info& info, IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::GetCbufU8:
    case IR::Opcode::GetCbufS8:
    case IR::Opcode::GetCbufU16:
    case IR::Opcode::GetCbufS16:
    case IR::Opcode::GetCbufU32:
    case IR::Opcode::GetCbufF32:
    case IR::Opcode::GetCbufU32x2: {
        CheckCBufNVN(info, inst);
        break;
    }
    default:
        break;
    }
}

void Visit(Info& info, IR::Inst& inst) {
    VisitUsages(info, inst);
    VisitFpModifiers(info, inst);
    VisitCbufs(info, inst);
}

void GatherInfoFromHeader(Environment& env, Info& info, const VaryingState& direct_stores) {
    Stage stage{env.ShaderStage()};
    if (stage == Stage::Compute) {
        return;
    }
    const ProgramHeader& header{env.SPH()};
    if (stage == Stage::Fragment) {
        if (!info.loads_indexed_attributes) {
            return;
        }
        for (size_t index = 0; index < IR::NUM_GENERICS; ++index) {
            const size_t offset{static_cast<size_t>(IR::Attribute::Generic0X) + index * 4};
            const auto vector{header.ps.imap_generic_vector[index]};
            info.loads.mask[offset + 0] = vector.x != PixelImap::Unused;
            info.loads.mask[offset + 1] = vector.y != PixelImap::Unused;
            info.loads.mask[offset + 2] = vector.z != PixelImap::Unused;
            info.loads.mask[offset + 3] = vector.w != PixelImap::Unused;
        }
        return;
    }
    if (info.loads_indexed_attributes) {
        // These system inputs have no fallback in the SPIR-V backend: an instruction that reads
        // one directly needs it declared. The header lists what an indexed load can reach; it
        // must not clear a direct read it leaves out. Generics are left to the header.
        // An input the header lists is only declared, so it is taken only in a stage that can have
        // it: Vulkan doesn't allow the declaration elsewhere.
        const auto stage_has_input{[stage](IR::Attribute attribute) {
            const bool vertex{stage == Stage::VertexA || stage == Stage::VertexB};
            switch (attribute) {
            case IR::Attribute::PrimitiveId:
            case IR::Attribute::PositionX:
            case IR::Attribute::PositionY:
            case IR::Attribute::PositionZ:
            case IR::Attribute::PositionW:
                return !vertex;
            case IR::Attribute::Layer:
            case IR::Attribute::PointSpriteS:
            case IR::Attribute::PointSpriteT:
                return false; // fragment inputs, and fragment programs returned above
            case IR::Attribute::TessellationEvaluationPointU:
            case IR::Attribute::TessellationEvaluationPointV:
                return stage == Stage::TessellationEval;
            case IR::Attribute::InstanceId:
            case IR::Attribute::VertexId:
                return vertex;
            default:
                return true;
            }
        }};
        const auto set_system_input{[&info, &stage_has_input](IR::Attribute attribute, bool listed) {
            info.loads.Set(attribute,
                           (listed && stage_has_input(attribute)) || info.loads[attribute]);
        }};
        for (size_t index = 0; index < IR::NUM_GENERICS; ++index) {
            const IR::Attribute attribute{IR::Attribute::Generic0X + index * 4};
            const std::array<bool, 4> mask = header.vtg.InputGeneric(index);
            for (size_t i = 0; i < 4; ++i) {
                info.loads.Set(attribute + i, mask[i]);
            }
        }
        for (size_t index = 0; index < 8; ++index) {
            const uint16_t mask{header.vtg.clip_distances};
            info.loads.Set(IR::Attribute::ClipDistance0 + index, ((mask >> index) & 1) != 0);
        }
        set_system_input(IR::Attribute::PrimitiveId, header.vtg.imap_systemb.primitive_array_id != 0);
        set_system_input(IR::Attribute::Layer, header.vtg.imap_systemb.rt_array_index != 0);
        info.loads.Set(IR::Attribute::ViewportIndex, header.vtg.imap_systemb.viewport_index != 0);
        info.loads.Set(IR::Attribute::PointSize, header.vtg.imap_systemb.point_size != 0);
        set_system_input(IR::Attribute::PositionX, header.vtg.imap_systemb.position_x != 0);
        set_system_input(IR::Attribute::PositionY, header.vtg.imap_systemb.position_y != 0);
        set_system_input(IR::Attribute::PositionZ, header.vtg.imap_systemb.position_z != 0);
        set_system_input(IR::Attribute::PositionW, header.vtg.imap_systemb.position_w != 0);
        set_system_input(IR::Attribute::PointSpriteS, header.vtg.point_sprite_s != 0);
        set_system_input(IR::Attribute::PointSpriteT, header.vtg.point_sprite_t != 0);
        info.loads.Set(IR::Attribute::FogCoordinate, header.vtg.fog_coordinate != 0);
        set_system_input(IR::Attribute::TessellationEvaluationPointU,
                         header.vtg.tessellation_eval_point_u != 0);
        set_system_input(IR::Attribute::TessellationEvaluationPointV,
                         header.vtg.tessellation_eval_point_v != 0);
        set_system_input(IR::Attribute::InstanceId, header.vtg.instance_id != 0);
        set_system_input(IR::Attribute::VertexId, header.vtg.vertex_id != 0);
        // TODO: Legacy varyings
    }
    if (info.stores_indexed_attributes) {
        // The header lists the outputs indexed stores may write. Attributes the program stores
        // directly stay outputs even when the header leaves them out: the backend emits those
        // stores to the output it declares from this info, and has none to store to otherwise.
        for (size_t index = 0; index < IR::NUM_GENERICS; ++index) {
            const IR::Attribute attribute{IR::Attribute::Generic0X + index * 4};
            const std::array<bool, 4> mask{header.vtg.OutputGeneric(index)};
            for (size_t i = 0; i < 4; ++i) {
                info.stores.Set(attribute + i, mask[i]);
            }
        }
        for (size_t index = 0; index < 8; ++index) {
            const uint16_t mask{header.vtg.omap_systemc.clip_distances};
            const bool used{((mask >> index) & 1) != 0};
            info.stores.Set(IR::Attribute::ClipDistance0 + index, used);
            if (used) {
                info.used_clip_distances = static_cast<uint32_t>(index) + 1;
            }
        }
        info.stores.Set(IR::Attribute::PrimitiveId,
                        header.vtg.omap_systemb.primitive_array_id != 0);
        info.stores.Set(IR::Attribute::Layer, header.vtg.omap_systemb.rt_array_index != 0);
        info.stores.Set(IR::Attribute::ViewportIndex, header.vtg.omap_systemb.viewport_index != 0);
        info.stores.Set(IR::Attribute::PointSize, header.vtg.omap_systemb.point_size != 0);
        info.stores.Set(IR::Attribute::PositionX, header.vtg.omap_systemb.position_x != 0);
        info.stores.Set(IR::Attribute::PositionY, header.vtg.omap_systemb.position_y != 0);
        info.stores.Set(IR::Attribute::PositionZ, header.vtg.omap_systemb.position_z != 0);
        info.stores.Set(IR::Attribute::PositionW, header.vtg.omap_systemb.position_w != 0);
        info.stores.Set(IR::Attribute::PointSpriteS, header.vtg.omap_systemc.point_sprite_s != 0);
        info.stores.Set(IR::Attribute::PointSpriteT, header.vtg.omap_systemc.point_sprite_t != 0);
        info.stores.Set(IR::Attribute::FogCoordinate, header.vtg.omap_systemc.fog_coordinate != 0);
        info.stores.Set(IR::Attribute::TessellationEvaluationPointU,
                        header.vtg.omap_systemc.tessellation_eval_point_u != 0);
        info.stores.Set(IR::Attribute::TessellationEvaluationPointV,
                        header.vtg.omap_systemc.tessellation_eval_point_v != 0);
        info.stores.Set(IR::Attribute::InstanceId, header.vtg.omap_systemc.instance_id != 0);
        info.stores.Set(IR::Attribute::VertexId, header.vtg.omap_systemc.vertex_id != 0);
        // TODO: Legacy varyings
        info.indexed_stores = info.stores;
        info.stores.mask |= direct_stores.mask;
    }
}
// Patch variables exist only in the tessellation stages: evaluation programs read them, control
// programs write them and read them back. No backend declares one for any other access.
void RejectPatchAccessOutsideTessellation(Stage stage, const IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::GetPatch:
        if (stage != Stage::TessellationControl && stage != Stage::TessellationEval) {
            throw NotImplementedException("Patch load outside tessellation programs");
        }
        break;
    case IR::Opcode::SetPatch:
        if (stage != Stage::TessellationControl) {
            throw NotImplementedException("Patch store outside tessellation control programs");
        }
        break;
    default:
        break;
    }
}

uint32_t StorageWriteByteSize(IR::Opcode opcode) noexcept {
    switch (opcode) {
    case IR::Opcode::WriteStorageS8:
    case IR::Opcode::WriteStorageU8:
        return 1;
    case IR::Opcode::WriteStorageS16:
    case IR::Opcode::WriteStorageU16:
        return 2;
    case IR::Opcode::WriteStorage32:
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
    case IR::Opcode::StorageAtomicAddF32:
    case IR::Opcode::StorageAtomicAddF16x2:
    case IR::Opcode::StorageAtomicMinF16x2:
    case IR::Opcode::StorageAtomicMaxF16x2:
        return 4;
    case IR::Opcode::WriteStorage64:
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
    case IR::Opcode::StorageAtomicAddF32x2:
    case IR::Opcode::StorageAtomicMinF32x2:
    case IR::Opcode::StorageAtomicMaxF32x2:
        return 8;
    case IR::Opcode::WriteStorage128:
        return 16;
    default:
        return 0;
    }
}

struct U32Range {
    uint32_t lo;
    uint32_t hi;
};

constexpr uint32_t kMaxRangeDepth = 32;

std::optional<U32Range> EvalU32Range(
    const IR::Program& program, const IR::Value& raw_value,
    std::unordered_map<const IR::Inst*, std::optional<U32Range>>& memo,
    std::unordered_set<const IR::Inst*>& visiting, uint32_t depth);

/// Whether two values are the same one, or read the same constant
bool IsSameValue(const IR::Value& a, const IR::Value& b) {
    if (a == b) {
        return true;
    }
    if (a.IsImmediate() || b.IsImmediate() || a.IsEmpty() || b.IsEmpty()) {
        return false;
    }
    const IR::Inst* const lhs{a.Inst()};
    const IR::Inst* const rhs{b.Inst()};
    if (lhs->GetOpcode() != IR::Opcode::GetCbufU32 || rhs->GetOpcode() != IR::Opcode::GetCbufU32) {
        return false;
    }
    for (size_t index = 0; index < 2; ++index) {
        const IR::Value arg{lhs->Arg(index).Resolve()};
        if (!arg.IsImmediate() || arg != rhs->Arg(index).Resolve()) {
            return false;
        }
    }
    return true;
}

/// Range of (base + x) - (base & ~(alignment - 1)), what a guest address becomes relative to its
/// storage buffer. The base is only known when the shader runs, but it cancels out whatever wraps
/// around: the result is x plus the base's low bits.
std::optional<U32Range> EvalRebasedOffset(
    const IR::Program& program, const IR::Inst& sub,
    std::unordered_map<const IR::Inst*, std::optional<U32Range>>& memo,
    std::unordered_set<const IR::Inst*>& visiting, uint32_t depth) {
    const IR::Value aligned{sub.Arg(1).Resolve()};
    if (aligned.IsEmpty() || aligned.IsImmediate() ||
        aligned.Inst()->GetOpcode() != IR::Opcode::BitwiseAnd32) {
        return std::nullopt;
    }
    const IR::Value base{aligned.Inst()->Arg(0).Resolve()};
    const IR::Value mask{aligned.Inst()->Arg(1).Resolve()};
    if (base.IsEmpty() || base.IsImmediate() || !mask.IsImmediate() ||
        mask.Type() != IR::Type::U32) {
        return std::nullopt;
    }
    const uint32_t low_bits{~mask.U32()};
    if ((low_bits & (low_bits + 1u)) != 0u) {
        return std::nullopt;
    }
    constexpr size_t kMaxTerms = 16;
    boost::container::static_vector<IR::Value, kMaxTerms> terms{sub.Arg(0).Resolve()};
    bool has_base{false};
    uint64_t lo{0};
    uint64_t hi{low_bits};
    for (size_t index = 0; index < terms.size(); ++index) {
        const IR::Value term{terms[index]};
        if (!has_base && IsSameValue(term, base)) {
            has_base = true;
            continue;
        }
        if (!term.IsEmpty() && !term.IsImmediate() &&
            term.Inst()->GetOpcode() == IR::Opcode::IAdd32) {
            if (terms.size() + 2 > kMaxTerms) {
                return std::nullopt;
            }
            terms.push_back(term.Inst()->Arg(0).Resolve());
            terms.push_back(term.Inst()->Arg(1).Resolve());
            continue;
        }
        const std::optional<U32Range> range{
            EvalU32Range(program, term, memo, visiting, depth + 1)};
        if (!range) {
            return std::nullopt;
        }
        lo += range->lo;
        hi += range->hi;
    }
    if (!has_base || hi > std::numeric_limits<uint32_t>::max()) {
        return std::nullopt;
    }
    return U32Range{static_cast<uint32_t>(lo), static_cast<uint32_t>(hi)};
}

std::optional<U32Range> EvalU32Range(
    const IR::Program& program, const IR::Value& raw_value,
    std::unordered_map<const IR::Inst*, std::optional<U32Range>>& memo,
    std::unordered_set<const IR::Inst*>& visiting, uint32_t depth) {
    if (depth > kMaxRangeDepth) {
        return std::nullopt;
    }
    const IR::Value value{raw_value.Resolve()};
    if (value.IsEmpty()) {
        return std::nullopt;
    }
    if (value.IsImmediate()) {
        if (value.Type() != IR::Type::U32) {
            return std::nullopt;
        }
        const uint32_t imm{value.U32()};
        return U32Range{imm, imm};
    }
    const IR::Inst* const inst{value.Inst()};
    if (const std::unordered_map<const IR::Inst*, std::optional<U32Range>>::const_iterator it{
            memo.find(inst)};
        it != memo.end()) {
        return it->second;
    }
    if (!visiting.insert(inst).second) {
        return std::nullopt;
    }
    const std::optional<U32Range> result{[&]() -> std::optional<U32Range> {
        switch (inst->GetOpcode()) {
        case IR::Opcode::BitwiseAnd32: {
            const std::optional<U32Range> lhs{
                EvalU32Range(program, inst->Arg(0), memo, visiting, depth + 1)};
            const std::optional<U32Range> rhs{
                EvalU32Range(program, inst->Arg(1), memo, visiting, depth + 1)};
            if (lhs && rhs) {
                return U32Range{0u, std::min(lhs->hi, rhs->hi)};
            }
            if (lhs) {
                return U32Range{0u, lhs->hi};
            }
            if (rhs) {
                return U32Range{0u, rhs->hi};
            }
            return std::nullopt;
        }
        case IR::Opcode::UMin32: {
            const std::optional<U32Range> lhs{
                EvalU32Range(program, inst->Arg(0), memo, visiting, depth + 1)};
            const std::optional<U32Range> rhs{
                EvalU32Range(program, inst->Arg(1), memo, visiting, depth + 1)};
            if (lhs && rhs) {
                return U32Range{std::min(lhs->lo, rhs->lo), std::min(lhs->hi, rhs->hi)};
            }
            if (lhs) {
                return U32Range{0u, lhs->hi};
            }
            if (rhs) {
                return U32Range{0u, rhs->hi};
            }
            return std::nullopt;
        }
        case IR::Opcode::UClamp32: {
            // SPIR-V leaves UClamp undefined when min > max, and the workaround for drivers with a
            // broken clamp returns min then: the maximum only bounds a proven min <= max.
            const IR::Value min_val{inst->Arg(1).Resolve()};
            const IR::Value max_val{inst->Arg(2).Resolve()};
            if (!min_val.IsImmediate() || min_val.Type() != IR::Type::U32 ||
                !max_val.IsImmediate() || max_val.Type() != IR::Type::U32 ||
                min_val.U32() > max_val.U32()) {
                return std::nullopt;
            }
            return U32Range{min_val.U32(), max_val.U32()};
        }
        case IR::Opcode::BitFieldUExtract: {
            const IR::Value count_val{inst->Arg(2).Resolve()};
            if (count_val.IsImmediate() && count_val.Type() == IR::Type::U32) {
                const uint32_t count{count_val.U32()};
                if (count == 0u) {
                    return U32Range{0u, 0u};
                }
                if (count < 32u) {
                    return U32Range{0u, (1u << count) - 1u};
                }
            }
            return std::nullopt;
        }
        case IR::Opcode::ShiftRightLogical32: {
            const IR::Value shift_val{inst->Arg(1).Resolve()};
            if (!shift_val.IsImmediate() || shift_val.Type() != IR::Type::U32) {
                return std::nullopt;
            }
            const uint32_t shift{shift_val.U32()};
            if (shift >= 32u) {
                // Undefined in SPIR-V: hosts may shift by the low five bits only
                return std::nullopt;
            }
            const std::optional<U32Range> lhs{
                EvalU32Range(program, inst->Arg(0), memo, visiting, depth + 1)};
            if (lhs) {
                return U32Range{lhs->lo >> shift, lhs->hi >> shift};
            }
            if (shift > 0u) {
                return U32Range{0u, 0xFFFFFFFFu >> shift};
            }
            return std::nullopt;
        }
        case IR::Opcode::ShiftLeftLogical32: {
            const IR::Value shift_val{inst->Arg(1).Resolve()};
            if (!shift_val.IsImmediate() || shift_val.Type() != IR::Type::U32) {
                return std::nullopt;
            }
            const uint32_t shift{shift_val.U32()};
            if (shift >= 32u) {
                // Undefined in SPIR-V: hosts may shift by the low five bits only
                return std::nullopt;
            }
            const std::optional<U32Range> lhs{
                EvalU32Range(program, inst->Arg(0), memo, visiting, depth + 1)};
            if (!lhs) {
                return std::nullopt;
            }
            const uint64_t hi{uint64_t{lhs->hi} << shift};
            if (hi > std::numeric_limits<uint32_t>::max()) {
                return std::nullopt;
            }
            return U32Range{lhs->lo << shift, static_cast<uint32_t>(hi)};
        }
        case IR::Opcode::IAdd32: {
            const std::optional<U32Range> lhs{
                EvalU32Range(program, inst->Arg(0), memo, visiting, depth + 1)};
            const std::optional<U32Range> rhs{
                EvalU32Range(program, inst->Arg(1), memo, visiting, depth + 1)};
            if (!lhs || !rhs) {
                return std::nullopt;
            }
            const uint64_t hi{uint64_t{lhs->hi} + uint64_t{rhs->hi}};
            if (hi > std::numeric_limits<uint32_t>::max()) {
                return std::nullopt;
            }
            return U32Range{lhs->lo + rhs->lo, static_cast<uint32_t>(hi)};
        }
        case IR::Opcode::ISub32: {
            if (const std::optional<U32Range> rebased{
                    EvalRebasedOffset(program, *inst, memo, visiting, depth)}) {
                return rebased;
            }
            const std::optional<U32Range> lhs{
                EvalU32Range(program, inst->Arg(0), memo, visiting, depth + 1)};
            const std::optional<U32Range> rhs{
                EvalU32Range(program, inst->Arg(1), memo, visiting, depth + 1)};
            if (!lhs || !rhs || lhs->lo < rhs->hi) {
                return std::nullopt;
            }
            return U32Range{lhs->lo - rhs->hi, lhs->hi - rhs->lo};
        }
        case IR::Opcode::IMul32: {
            const std::optional<U32Range> lhs{
                EvalU32Range(program, inst->Arg(0), memo, visiting, depth + 1)};
            const std::optional<U32Range> rhs{
                EvalU32Range(program, inst->Arg(1), memo, visiting, depth + 1)};
            if (!lhs || !rhs) {
                return std::nullopt;
            }
            const uint64_t hi{uint64_t{lhs->hi} * uint64_t{rhs->hi}};
            if (hi > std::numeric_limits<uint32_t>::max()) {
                return std::nullopt;
            }
            return U32Range{lhs->lo * rhs->lo, static_cast<uint32_t>(hi)};
        }
        case IR::Opcode::CompositeExtractU32x3: {
            if (program.stage != Stage::Compute) {
                return std::nullopt;
            }
            const IR::Value vec{inst->Arg(0).Resolve()};
            const IR::Value elem{inst->Arg(1).Resolve()};
            if (vec.IsImmediate() || vec.IsEmpty() || !elem.IsImmediate() ||
                elem.Type() != IR::Type::U32) {
                return std::nullopt;
            }
            const uint32_t axis{elem.U32()};
            if (vec.Inst()->GetOpcode() == IR::Opcode::LocalInvocationId && axis < 3u &&
                program.workgroup_size[axis] > 0u) {
                return U32Range{0u, program.workgroup_size[axis] - 1u};
            }
            return std::nullopt;
        }
        case IR::Opcode::SelectU32: {
            const std::optional<U32Range> a{
                EvalU32Range(program, inst->Arg(1), memo, visiting, depth + 1)};
            const std::optional<U32Range> b{
                EvalU32Range(program, inst->Arg(2), memo, visiting, depth + 1)};
            if (!a || !b) {
                return std::nullopt;
            }
            return U32Range{std::min(a->lo, b->lo), std::max(a->hi, b->hi)};
        }
        case IR::Opcode::Phi: {
            const size_t num_args{inst->NumArgs()};
            if (num_args == 0) {
                return std::nullopt;
            }
            uint32_t lo{std::numeric_limits<uint32_t>::max()};
            uint32_t hi{0u};
            for (size_t i = 0; i < num_args; ++i) {
                const std::optional<U32Range> incoming{
                    EvalU32Range(program, inst->Arg(i), memo, visiting, depth + 1)};
                if (!incoming) {
                    return std::nullopt;
                }
                lo = std::min(lo, incoming->lo);
                hi = std::max(hi, incoming->hi);
            }
            return U32Range{lo, hi};
        }
        default:
            return std::nullopt;
        }
    }()};
    visiting.erase(inst);
    memo.emplace(inst, result);
    return result;
}

void AnalyzeStorageWriteBounds(const IR::Program& program, Info& info) {
    boost::container::static_vector<StorageBufferDescriptor, Info::MAX_SSBOS>& descs{
        info.storage_buffers_descriptors};
    if (descs.empty()) {
        return;
    }
    for (StorageBufferDescriptor& desc : descs) {
        desc.write_range = {};
    }
    // Raw global memory stores can alias any storage buffer: keep conservative full-range fallback.
    if (info.stores_global_memory) {
        return;
    }
    struct BoundAccum {
        bool seen_write{};
        bool unbounded{};
        uint32_t min_begin{std::numeric_limits<uint32_t>::max()};
        uint32_t max_end{};
    };
    boost::container::static_vector<BoundAccum, Info::MAX_SSBOS> accum(descs.size());
    size_t num_candidates{0};
    for (size_t i = 0; i < descs.size(); ++i) {
        const StorageBufferDescriptor& desc{descs[i]};
        if (!desc.is_written || desc.untracked_writes_only || desc.is_pointer_window ||
            desc.count != 1u) {
            accum[i].unbounded = true;
        } else {
            ++num_candidates;
        }
    }
    if (num_candidates == 0) {
        return;
    }

    std::unordered_map<const IR::Inst*, std::optional<U32Range>> memo;
    std::unordered_set<const IR::Inst*> visiting;
    // Most programs write at offsets nothing bounds: stop once no buffer can be bounded anymore
    const auto give_up = [&](BoundAccum& entry) {
        entry.unbounded = true;
        return --num_candidates == 0;
    };
    for (const IR::Block* const block : program.post_order_blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            const uint32_t width{StorageWriteByteSize(inst.GetOpcode())};
            if (width == 0u) {
                continue;
            }
            const IR::Value binding{inst.Arg(0).Resolve()};
            if (!binding.IsImmediate() || binding.Type() != IR::Type::U32 ||
                binding.U32() >= descs.size()) {
                return;
            }
            BoundAccum& entry{accum[binding.U32()]};
            entry.seen_write = true;
            if (entry.unbounded) {
                continue;
            }
            const std::optional<U32Range> offset_range{
                EvalU32Range(program, inst.Arg(1), memo, visiting, 0u)};
            if (!offset_range) {
                if (give_up(entry)) {
                    return;
                }
                continue;
            }
            const uint64_t end64{uint64_t{offset_range->hi} + uint64_t{width}};
            if (end64 > std::numeric_limits<uint32_t>::max()) {
                if (give_up(entry)) {
                    return;
                }
                continue;
            }
            // Backends index the buffer in elements, which rounds a misaligned offset down to the
            // access size. The rounded store never ends past the unrounded one.
            entry.min_begin = std::min(entry.min_begin, offset_range->lo & ~(width - 1u));
            entry.max_end = std::max(entry.max_end, static_cast<uint32_t>(end64));
        }
    }

    for (size_t i = 0; i < descs.size(); ++i) {
        const BoundAccum& entry{accum[i]};
        if (entry.seen_write && !entry.unbounded && entry.min_begin < entry.max_end) {
            descs[i].write_range = StorageBufferWriteRange{
                .begin = entry.min_begin,
                .end = entry.max_end,
                .bounded = true,
            };
        }
    }
}

} // Anonymous namespace

void CollectShaderInfoPass(Environment& env, IR::Program& program) {
    Info& info{program.info};
    // Read-only and atomic storage texel buffers also require ImageBuffer in SPIR-V.
    info.uses_image_buffers |= !info.image_buffer_descriptors.empty();
    const uint32_t base{[&] {
        switch (program.stage) {
        case Stage::VertexA:
        case Stage::VertexB:
            return 0x110u;
        case Stage::TessellationControl:
            return 0x210u;
        case Stage::TessellationEval:
            return 0x310u;
        case Stage::Geometry:
            return 0x410u;
        case Stage::Fragment:
            return 0x510u;
        case Stage::Compute:
            return 0x310u;
        }
        throw InvalidArgument("Invalid stage {}", program.stage);
    }()};
    info.nvn_buffer_base = base;

    // The attributes this program's instructions store. A merged dual vertex program is collected
    // again from Vertex A's info, which already holds Vertex A's header outputs: those must not
    // count as direct stores.
    VaryingState direct_stores;
    for (IR::Block* const block : program.post_order_blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            RejectPatchAccessOutsideTessellation(program.stage, inst);
            Visit(info, inst);
            if (inst.GetOpcode() == IR::Opcode::SetAttribute) {
                direct_stores.Set(inst.Arg(0).Attribute());
            }
        }
    }
    GatherInfoFromHeader(env, info, direct_stores);
    AnalyzeStorageWriteBounds(program, info);
}

} // namespace Shader::Optimization
