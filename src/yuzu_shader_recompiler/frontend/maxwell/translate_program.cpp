// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <memory>
#include <vector>
#include <queue>

#include "yuzu_common/logging/log.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/post_order.h"
#include "yuzu_shader_recompiler/frontend/maxwell/structured_control_flow.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/translate.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate_program.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"

namespace Shader::Maxwell {
namespace {
IR::BlockList GenerateBlocks(const IR::AbstractSyntaxList& syntax_list) {
    size_t num_syntax_blocks{};
    for (const IR::AbstractSyntaxNode& node : syntax_list) {
        if (node.type == IR::AbstractSyntaxNode::Type::Block) {
            ++num_syntax_blocks;
        }
    }
    IR::BlockList blocks;
    blocks.reserve(num_syntax_blocks);
    uint32_t order_index{};
    for (const IR::AbstractSyntaxNode& node : syntax_list) {
        if (node.type == IR::AbstractSyntaxNode::Type::Block) {
            blocks.push_back(node.data.block);
            blocks.back()->SetOrder(order_index++);
        }
    }
    return blocks;
}

void RemoveUnreachableBlocks(IR::Program& program) {
    // Some blocks might be unreachable if a function call exists unconditionally
    // If this happens the number of blocks and post order blocks will mismatch
    if (program.blocks.size() == program.post_order_blocks.size()) {
        return;
    }
    const IR::BlockList::iterator begin{program.blocks.begin() + 1};
    const IR::BlockList::iterator end{program.blocks.end()};
    const auto pred{[](IR::Block* block) { return block->ImmPredecessors().empty(); }};
    program.blocks.erase(std::remove_if(begin, end, pred), end);
}

void CollectInterpolationInfo(Environment& env, IR::Program& program) {
    if (program.stage != Stage::Fragment) {
        return;
    }
    const ProgramHeader& sph{env.SPH()};
    for (size_t index = 0; index < IR::NUM_GENERICS; ++index) {
        std::optional<PixelImap> imap;
        for (const PixelImap value : sph.ps.GenericInputMap(static_cast<uint32_t>(index))) {
            if (value == PixelImap::Unused) {
                continue;
            }
            if (imap && imap != value) {
                throw NotImplementedException("Per component interpolation");
            }
            imap = value;
        }
        if (!imap) {
            continue;
        }
        program.info.interpolation[index] = [&] {
            switch (*imap) {
            case PixelImap::Unused:
            case PixelImap::Perspective:
                return Interpolation::Smooth;
            case PixelImap::Constant:
                return Interpolation::Flat;
            case PixelImap::ScreenLinear:
                return Interpolation::NoPerspective;
            }
            throw NotImplementedException("Unknown interpolation {}", *imap);
        }();
    }
}

void AddNVNStorageBuffers(IR::Program& program) {
    if (!program.info.uses_global_memory) {
        return;
    }
    Info& info{program.info};
    boost::container::static_vector<StorageBufferDescriptor, Info::MAX_SSBOS>& descs{info.storage_buffers_descriptors};
    for (StorageBufferDescriptor& desc : descs) {
        // Runtime global reads may select any tracked buffer, including one outside
        // the NVN table. Helpers also read its byte size at offset +8. Marking every
        // buffer as written would make the GPU download buffers it only reads, over
        // newer CPU writes.
        uint32_t& used_size = info.constant_buffer_used_sizes[desc.cbuf_index];
        used_size = std::max(used_size, desc.cbuf_offset + 12);
    }
    if (info.native_global_bounds) {
        return;
    }
    for (size_t nvn_index = 0; nvn_index < info.nvn_buffer_used.size(); ++nvn_index) {
        if (!info.nvn_buffer_used[nvn_index]) {
            continue;
        }
        const uint32_t offset{NvnStorageBufferOffset(info, nvn_index)};
        const boost::container::static_vector<StorageBufferDescriptor, Info::MAX_SSBOS>::iterator it{std::ranges::find_if(descs, [offset](const StorageBufferDescriptor& desc) {
            return desc.cbuf_index == Info::NVN_STORAGE_BUFFER_CBUF_INDEX &&
                   desc.cbuf_offset == offset;
        })};
        if (it != descs.end()) {
            if (!it->is_written) {
                it->untracked_writes_only = info.stores_global_memory;
            }
            it->is_written |= info.stores_global_memory;
            continue;
        }
        descs.push_back({
            .cbuf_index = Info::NVN_STORAGE_BUFFER_CBUF_INDEX,
            .cbuf_offset = offset,
            .count = 1,
            .is_written = info.stores_global_memory,
            .untracked_writes_only = info.stores_global_memory,
        });
    }
}

// The pointer windows are the last storage buffers, so dropping them moves no other binding
void AppendPointerWindows(Info& info, bool is_written) {
    boost::container::static_vector<StorageBufferDescriptor, Info::MAX_SSBOS>& descs{
        info.storage_buffers_descriptors};
    if (descs.size() + NUM_POINTER_WINDOWS > Info::MAX_SSBOS) {
        LOG_WARNING(Shader, "No storage buffer bindings left for pointer windows");
        info.uses_pointer_windows = false;
        info.pointer_table_descriptors.clear();
        return;
    }
    for (uint32_t window = 0; window < NUM_POINTER_WINDOWS; ++window) {
        descs.push_back({
            .cbuf_index = 0,
            .cbuf_offset = window,
            .count = 1,
            .is_written = is_written,
            .untracked_writes_only = is_written,
            .is_pointer_window = true,
        });
    }
}

/// Removes the pointer windows and returns whether one was written
bool RemovePointerWindows(Info& info) {
    boost::container::static_vector<StorageBufferDescriptor, Info::MAX_SSBOS>& descs{
        info.storage_buffers_descriptors};
    const boost::container::static_vector<StorageBufferDescriptor, Info::MAX_SSBOS>::iterator
        windows{std::ranges::find_if(descs, &StorageBufferDescriptor::is_pointer_window)};
    const bool is_written{std::any_of(windows, descs.end(), [](const auto& desc) {
        return desc.is_written;
    })};
    descs.erase(windows, descs.end());
    return is_written;
}

void AddPointerWindowStorageBuffers(IR::Program& program) {
    if (program.info.uses_pointer_windows) {
        AppendPointerWindows(program.info, program.info.stores_global_memory);
    }
}

bool IsLegacyAttribute(IR::Attribute attribute) {
    return (attribute >= IR::Attribute::ColorFrontDiffuseR &&
            attribute <= IR::Attribute::ColorBackSpecularA) ||
           attribute == IR::Attribute::FogCoordinate ||
           (attribute >= IR::Attribute::FixedFncTexture0S &&
            attribute <= IR::Attribute::FixedFncTexture9Q);
}

std::map<IR::Attribute, IR::Attribute> GenerateLegacyToGenericMappings(
    const VaryingState& state, std::queue<IR::Attribute> unused_generics,
    const std::map<IR::Attribute, IR::Attribute>& previous_stage_mapping) {
    std::map<IR::Attribute, IR::Attribute> mapping;
    auto update_mapping = [&mapping, &unused_generics, previous_stage_mapping](IR::Attribute attr,
                                                                               size_t count) {
        if (previous_stage_mapping.find(attr) != previous_stage_mapping.end()) {
            for (size_t i = 0; i < count; ++i) {
                mapping.insert({attr + i, previous_stage_mapping.at(attr + i)});
            }
        } else {
            for (size_t i = 0; i < count; ++i) {
                mapping.insert({attr + i, unused_generics.front() + i});
            }
            unused_generics.pop();
        }
    };
    for (size_t index = 0; index < 4; ++index) {
        IR::Attribute attr = IR::Attribute::ColorFrontDiffuseR + index * 4;
        if (state.AnyComponent(attr)) {
            update_mapping(attr, 4);
        }
    }
    if (state[IR::Attribute::FogCoordinate]) {
        update_mapping(IR::Attribute::FogCoordinate, 1);
    }
    for (size_t index = 0; index < IR::NUM_FIXEDFNCTEXTURE; ++index) {
        IR::Attribute attr = IR::Attribute::FixedFncTexture0S + index * 4;
        if (state.AnyComponent(attr)) {
            update_mapping(attr, 4);
        }
    }
    return mapping;
}

void EmitGeometryPassthrough(IR::IREmitter& ir, const IR::Program& program,
                             const Shader::VaryingState& passthrough_mask,
                             bool passthrough_position,
                             std::optional<IR::Attribute> passthrough_layer_attr) {
    for (uint32_t i = 0; i < program.output_vertices; i++) {
        // Assign generics from input
        for (uint32_t j = 0; j < 32; j++) {
            if (!passthrough_mask.Generic(j)) {
                continue;
            }

            const IR::Attribute attr = IR::Attribute::Generic0X + (j * 4);
            ir.SetAttribute(attr + 0, ir.GetAttribute(attr + 0, ir.Imm32(i)), ir.Imm32(0));
            ir.SetAttribute(attr + 1, ir.GetAttribute(attr + 1, ir.Imm32(i)), ir.Imm32(0));
            ir.SetAttribute(attr + 2, ir.GetAttribute(attr + 2, ir.Imm32(i)), ir.Imm32(0));
            ir.SetAttribute(attr + 3, ir.GetAttribute(attr + 3, ir.Imm32(i)), ir.Imm32(0));
        }

        if (passthrough_position) {
            // Assign position from input
            const IR::Attribute attr = IR::Attribute::PositionX;
            ir.SetAttribute(attr + 0, ir.GetAttribute(attr + 0, ir.Imm32(i)), ir.Imm32(0));
            ir.SetAttribute(attr + 1, ir.GetAttribute(attr + 1, ir.Imm32(i)), ir.Imm32(0));
            ir.SetAttribute(attr + 2, ir.GetAttribute(attr + 2, ir.Imm32(i)), ir.Imm32(0));
            ir.SetAttribute(attr + 3, ir.GetAttribute(attr + 3, ir.Imm32(i)), ir.Imm32(0));
        }

        if (passthrough_layer_attr) {
            // Assign layer
            ir.SetAttribute(IR::Attribute::Layer, ir.GetAttribute(*passthrough_layer_attr),
                            ir.Imm32(0));
        }

        // Emit vertex
        ir.EmitVertex(ir.Imm32(0));
    }
    ir.EndPrimitive(ir.Imm32(0));
}

uint32_t GetOutputTopologyVertices(OutputTopology output_topology) {
    switch (output_topology) {
    case OutputTopology::PointList:
        return 1;
    case OutputTopology::LineStrip:
        return 2;
    default:
        return 3;
    }
}

void LowerGeometryPassthrough(const IR::Program& program, const HostTranslateInfo& host_info) {
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::Epilogue) {
                IR::IREmitter ir{*block, IR::Block::InstructionList::s_iterator_to(inst)};
                EmitGeometryPassthrough(
                    ir, program, program.info.passthrough,
                    program.info.passthrough.AnyComponent(IR::Attribute::PositionX), {});
            }
        }
    }
}

bool IsSharedMemoryAccess(IR::Opcode opcode) {
    switch (opcode) {
    case IR::Opcode::LoadSharedU8:
    case IR::Opcode::LoadSharedS8:
    case IR::Opcode::LoadSharedU16:
    case IR::Opcode::LoadSharedS16:
    case IR::Opcode::LoadSharedU32:
    case IR::Opcode::LoadSharedU64:
    case IR::Opcode::LoadSharedU128:
    case IR::Opcode::WriteSharedU8:
    case IR::Opcode::WriteSharedU16:
    case IR::Opcode::WriteSharedU32:
    case IR::Opcode::WriteSharedU64:
    case IR::Opcode::WriteSharedU128:
    case IR::Opcode::SharedAtomicIAdd32:
    case IR::Opcode::SharedAtomicSMin32:
    case IR::Opcode::SharedAtomicUMin32:
    case IR::Opcode::SharedAtomicSMax32:
    case IR::Opcode::SharedAtomicUMax32:
    case IR::Opcode::SharedAtomicInc32:
    case IR::Opcode::SharedAtomicDec32:
    case IR::Opcode::SharedAtomicAnd32:
    case IR::Opcode::SharedAtomicOr32:
    case IR::Opcode::SharedAtomicXor32:
    case IR::Opcode::SharedAtomicExchange32:
    case IR::Opcode::SharedAtomicExchange64:
    case IR::Opcode::SharedAtomicExchange32x2:
        return true;
    default:
        return false;
    }
}

// Shared memory is sized only for compute programs. A program without it that still accesses it
// makes the backends use storage they never declare (invalid SPIR-V, GLSL that does not compile).
// Refuse it here as a program the recompiler cannot handle. Checked after dead code elimination,
// so a removed access is not refused.
void RejectSharedMemoryAccessWithoutSharedMemory(const IR::Program& program) {
    if (program.shared_memory_size != 0) {
        return;
    }
    for (const IR::Block* const block : program.blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            if (IsSharedMemoryAccess(inst.GetOpcode())) {
                throw NotImplementedException("Shared memory access ({}) in a program without "
                                              "shared memory",
                                              inst.GetOpcode());
            }
        }
    }
}

// The lines of a 32-element group in a mesh program's stage buffer: one per attribute an output
// map enables, in attribute order (system values, then generics).
void AddMeshLines(const ProgramHeader& sph, boost::container::static_vector<uint32_t, 136>& lines) {
    const auto& c{sph.vtg.omap_systemc};
    if (c.clip_distances != 0 || c.point_sprite_s != 0 || c.point_sprite_t != 0 ||
        c.fog_coordinate != 0 || c.tessellation_eval_point_u != 0 ||
        c.tessellation_eval_point_v != 0 || c.instance_id != 0 || c.vertex_id != 0) {
        throw NotImplementedException("Mesh outputs past the generic attributes");
    }
    for (uint32_t bit = 0; bit < 8; ++bit) {
        if (((sph.vtg.omap_systemb.raw >> bit) & 1) != 0) {
            lines.push_back(static_cast<uint32_t>(IR::Attribute::PrimitiveId) + bit);
        }
    }
    for (uint32_t generic = 0; generic < 32; ++generic) {
        const std::array<bool, 4> mask{sph.vtg.OutputGeneric(generic)};
        for (uint32_t element = 0; element < 4; ++element) {
            if (mask[element]) {
                lines.push_back(static_cast<uint32_t>(IR::Attribute::Generic0X) + generic * 4 + element);
            }
        }
    }
}

} // Anonymous namespace

IR::Program TranslateProgram(ObjectPool<IR::Inst>& inst_pool, ObjectPool<IR::Block>& block_pool,
                             Environment& env, Flow::CFG& cfg, const HostTranslateInfo& host_info) {
    IR::Program program;
    program.syntax_list = BuildASL(inst_pool, block_pool, env, cfg, host_info);
    program.blocks = GenerateBlocks(program.syntax_list);
    program.post_order_blocks = PostOrder(program.syntax_list.front());
    program.stage = env.ShaderStage();
    program.local_memory_size = env.LocalMemorySize();
    switch (program.stage) {
    case Stage::TessellationControl: {
        const ProgramHeader& sph{env.SPH()};
        program.invocations = sph.common2.threads_per_input_primitive;
        break;
    }
    case Stage::Geometry: {
        const ProgramHeader& sph{env.SPH()};
        program.output_topology = sph.common3.output_topology;
        program.output_vertices = sph.common4.max_output_vertices;
        program.invocations = sph.common2.threads_per_input_primitive;
        program.is_geometry_passthrough = sph.common0.geometry_passthrough != 0;
        if (program.is_geometry_passthrough) {
            const std::array<uint32_t, 8>& mask{env.GpPassthroughMask()};
            for (size_t i = 0; i < mask.size() * 32; ++i) {
                program.info.passthrough.mask[i] = ((mask[i / 32] >> (i % 32)) & 1) == 0;
            }

            if (!host_info.support_geometry_shader_passthrough) {
                program.output_vertices = GetOutputTopologyVertices(program.output_topology);
                LowerGeometryPassthrough(program, host_info);
            }
        }
        break;
    }
    case Stage::Compute:
        program.workgroup_size = env.WorkgroupSize();
        program.shared_memory_size = env.SharedMemorySize();
        break;
    case Stage::Task:
    case Stage::Mesh: {
        // SET_MESH_SHADER_A: topology 3:0, max vertex 12:4, max primitive 22:13;
        // SET_MESH_SHADER_B: mesh threads 25:20; SET_MESH_INIT_SHADER: task threads 5:0, local
        // buffer lines 20:12, lines passed to the mesh stage 30:22 (lines are 128 bytes).
        const auto& registers{env.MeshRegisters()};
        const uint32_t shader_a{registers[0]}, shader_b{registers[1]}, init{registers[2]};
        const uint32_t lines{std::max((init >> 12) & 0x1ff, (init >> 22) & 0x1ff)};
        program.mesh.payload_words = std::max(lines, 1U) * 32;
        program.mesh.topology = shader_a & 0xf;
        program.mesh.max_vertices = (shader_a >> 4) & 0x1ff;
        program.mesh.max_primitives = (shader_a >> 13) & 0x3ff;
        const uint32_t threads{program.stage == Stage::Task ? init & 0x3f : (shader_b >> 20) & 0x3f};
        program.workgroup_size = {std::max(threads, 1U), 1, 1};
        if (program.stage == Stage::Mesh) {
            if (program.mesh.topology != 0 && program.mesh.topology != 1 &&
                program.mesh.topology != 4) {
                throw NotImplementedException("Mesh output topology {} (SET_MESH_SHADER_A {:#010x})",
                                              program.mesh.topology, shader_a);
            }
            AddMeshLines(env.SPH(), program.mesh.vertex_lines);
            AddMeshLines(env.MeshPrimitiveHeader(), program.mesh.primitive_lines);
        }
        break;
    }
    default:
        break;
    }
    RemoveUnreachableBlocks(program);

    // Replace instructions before the SSA rewrite
    if (!host_info.support_float64) {
        Optimization::LowerFp64ToFp32(program);
    }
    if (!host_info.support_float16) {
        Optimization::LowerFp16ToFp32(program);
    }
    if (!host_info.support_int64) {
        Optimization::LowerInt64ToInt32(program);
    }
    if (!host_info.support_conditional_barrier) {
        Optimization::ConditionalBarrierPass(program);
    }
    Optimization::SsaRewritePass(program);

    Optimization::DeadCodeEliminationPass(program);
    Optimization::ConstantPropagationPass(env, program);
    program.const_prop_generation = program.ir_generation;

    Optimization::PositionPass(env, program);

    if (env.IsNativeProgram()) {
        Optimization::NativeGlobalMemoryToStorageBufferPass(env, program, host_info);
    } else {
        Optimization::GlobalMemoryToStorageBufferPass(program, host_info);
    }
    Optimization::TexturePass(env, program, host_info);

    if (videoSettings.resolution_info.active) {
        Optimization::RescalingPass(program);
    }
    if (program.ir_generation != program.const_prop_generation) {
        Optimization::ConstantPropagationPass(env, program);
        program.const_prop_generation = program.ir_generation;
    } else if (videoSettings.renderer_debug &&
               Optimization::VerifySkippedConstantPropagation(env, program)) {
        LOG_ERROR(Shader, "A pass changed the program without invalidating its analyses");
    }
    Optimization::SsaCsePass(program);
    Optimization::DeadCodeEliminationPass(program);
    if (videoSettings.renderer_debug) {
        Optimization::VerificationPass(program);
    }
    Optimization::CollectShaderInfoPass(env, program);
    program.info.is_task = program.stage == Stage::Task;
    program.info.is_mesh = program.stage == Stage::Mesh;
    if (program.stage == Stage::Mesh) {
        // Its outputs come from the stage buffer lines, not attribute stores; the next stage
        // reads what they name.
        for (const uint32_t line : program.mesh.vertex_lines) {
            program.info.stores.Set(static_cast<IR::Attribute>(line), true);
        }
        for (const uint32_t line : program.mesh.primitive_lines) {
            program.info.stores.Set(static_cast<IR::Attribute>(line), true);
        }
    }
    Optimization::LayerPass(program, host_info);
    Optimization::VendorWorkaroundPass(program);

    CollectInterpolationInfo(env, program);
    AddNVNStorageBuffers(program);
    RejectSharedMemoryAccessWithoutSharedMemory(program);
    AddPointerWindowStorageBuffers(program);
    return program;
}

IR::Program MergeDualVertexPrograms(IR::Program& vertex_a, IR::Program& vertex_b,
                                    Environment& env_vertex_b) {
    IR::Program result{};
    Optimization::VertexATransformPass(vertex_a);
    Optimization::VertexBTransformPass(vertex_b);
    for (const IR::AbstractSyntaxNode& term : vertex_a.syntax_list) {
        if (term.type != IR::AbstractSyntaxNode::Type::Return) {
            result.syntax_list.push_back(term);
        }
    }
    result.syntax_list.insert(result.syntax_list.end(), vertex_b.syntax_list.begin(),
                              vertex_b.syntax_list.end());
    result.blocks = GenerateBlocks(result.syntax_list);
    result.post_order_blocks = vertex_b.post_order_blocks;
    for (IR::Block* const block : vertex_a.post_order_blocks) {
        result.post_order_blocks.push_back(block);
    }
    result.stage = Stage::VertexB;
    result.info = vertex_a.info;
    result.local_memory_size = std::max(vertex_a.local_memory_size, vertex_b.local_memory_size);
    result.info.loads.mask |= vertex_b.info.loads.mask;
    result.info.stores.mask |= vertex_b.info.stores.mask;

    Optimization::JoinTextureInfo(result.info, vertex_b.info);
    // The pointer windows join last, so they stay after every other storage buffer
    bool windows_written{RemovePointerWindows(result.info)};
    windows_written |= RemovePointerWindows(vertex_b.info);
    Optimization::JoinStorageInfo(result.info, vertex_b.info);
    if (result.info.uses_pointer_windows) {
        AppendPointerWindows(result.info, windows_written);
    }
    Optimization::DeadCodeEliminationPass(result);
    if (videoSettings.renderer_debug) {
        Optimization::VerificationPass(result);
    }
    Optimization::CollectShaderInfoPass(env_vertex_b, result);
    return result;
}

void ConvertLegacyToGeneric(IR::Program& program, const Shader::RuntimeInfo& runtime_info) {
    VaryingState& stores = program.info.stores;
    if (stores.Legacy()) {
        std::queue<IR::Attribute> unused_output_generics{};
        for (size_t index = 0; index < IR::NUM_GENERICS; ++index) {
            if (!stores.Generic(index)) {
                unused_output_generics.push(IR::Attribute::Generic0X + index * 4);
            }
        }
        program.info.legacy_stores_mapping =
            GenerateLegacyToGenericMappings(stores, unused_output_generics, {});
        for (IR::Block* const block : program.post_order_blocks) {
            for (IR::Inst& inst : block->Instructions()) {
                switch (inst.GetOpcode()) {
                case IR::Opcode::SetAttribute: {
                    const IR::Attribute attr = inst.Arg(0).Attribute();
                    if (IsLegacyAttribute(attr)) {
                        stores.Set(program.info.legacy_stores_mapping[attr], true);
                        inst.SetArg(0, Shader::IR::Value(program.info.legacy_stores_mapping[attr]));
                    }
                    break;
                }
                default:
                    break;
                }
            }
        }
    }

    VaryingState& loads = program.info.loads;
    if (loads.Legacy()) {
        std::queue<IR::Attribute> unused_input_generics{};
        for (size_t index = 0; index < IR::NUM_GENERICS; ++index) {
            const AttributeType input_type{runtime_info.generic_input_types[index]};
            if (!runtime_info.previous_stage_stores.Generic(index) || !loads.Generic(index) ||
                input_type == AttributeType::Disabled) {
                unused_input_generics.push(IR::Attribute::Generic0X + index * 4);
            }
        }
        std::map<IR::Attribute, IR::Attribute> mappings = GenerateLegacyToGenericMappings(
            loads, unused_input_generics, runtime_info.previous_stage_legacy_stores_mapping);
        for (IR::Block* const block : program.post_order_blocks) {
            for (IR::Inst& inst : block->Instructions()) {
                switch (inst.GetOpcode()) {
                case IR::Opcode::GetAttribute: {
                    const IR::Attribute attr = inst.Arg(0).Attribute();
                    if (IsLegacyAttribute(attr)) {
                        loads.Set(mappings[attr], true);
                        inst.SetArg(0, Shader::IR::Value(mappings[attr]));
                    }
                    break;
                }
                default:
                    break;
                }
            }
        }
    }
}

IR::Program GenerateGeometryPassthrough(ObjectPool<IR::Inst>& inst_pool,
                                        ObjectPool<IR::Block>& block_pool,
                                        const HostTranslateInfo& host_info,
                                        IR::Program& source_program,
                                        Shader::OutputTopology output_topology) {
    IR::Program program;
    program.stage = Stage::Geometry;
    program.output_topology = output_topology;
    program.output_vertices = GetOutputTopologyVertices(output_topology);

    program.is_geometry_passthrough = false;
    program.info.loads.mask = source_program.info.stores.mask;
    program.info.stores.mask = source_program.info.stores.mask;
    program.info.stores.Set(IR::Attribute::Layer, true);
    program.info.stores.Set(source_program.info.emulated_layer, false);

    IR::Block* current_block = block_pool.Create(inst_pool);
    IR::AbstractSyntaxNode& node{program.syntax_list.emplace_back()};
    node.type = IR::AbstractSyntaxNode::Type::Block;
    node.data.block = current_block;

    IR::IREmitter ir{*current_block};
    EmitGeometryPassthrough(ir, program, program.info.stores, true,
                            source_program.info.emulated_layer);

    IR::Block* return_block{block_pool.Create(inst_pool)};
    IR::IREmitter{*return_block}.Epilogue();
    current_block->AddBranch(return_block);

    IR::AbstractSyntaxNode& merge{program.syntax_list.emplace_back()};
    merge.type = IR::AbstractSyntaxNode::Type::Block;
    merge.data.block = return_block;
    program.syntax_list.emplace_back().type = IR::AbstractSyntaxNode::Type::Return;

    program.blocks = GenerateBlocks(program.syntax_list);
    program.post_order_blocks = PostOrder(program.syntax_list.front());
    Optimization::SsaRewritePass(program);

    return program;
}

IR::Program GenerateVtgPassthroughVertex(ObjectPool<IR::Inst>& inst_pool,
                                         ObjectPool<IR::Block>& block_pool,
                                         const IR::Program& source_program,
                                         const VaryingState& source_stores,
                                         const VtgVaryingLayout& layout) {
    static constexpr uint32_t word_size{sizeof(uint32_t)};
    IR::Program program;
    program.stage = Stage::VertexB;
    program.info.legacy_stores_mapping = source_program.info.legacy_stores_mapping;
    program.info.used_clip_distances = source_program.info.used_clip_distances;
    program.info.loads.Set(IR::Attribute::VertexId);
    program.info.used_storage_buffer_types = IR::Type::U32;
    program.info.storage_buffers_descriptors.push_back({
        .cbuf_index = static_cast<uint32_t>(Info::MAX_CBUFS),
        .cbuf_offset = 0,
        .count = 1,
        .is_written = false,
    });

    IR::Block* const current_block{block_pool.Create(inst_pool)};
    IR::AbstractSyntaxNode& node{program.syntax_list.emplace_back()};
    node.type = IR::AbstractSyntaxNode::Type::Block;
    node.data.block = current_block;

    IR::IREmitter ir{*current_block};
    ir.Prologue();
    const IR::U32 vertex{ir.GetAttributeU32(IR::Attribute::VertexId)};
    const IR::U32 base{ir.IMul(vertex, ir.Imm32(layout.stride * word_size))};
    const auto forward{[&](IR::Attribute attribute) {
        const std::optional<uint32_t> word{layout.Offset(attribute)};
        if (!word) {
            return;
        }
        const IR::U32 offset{ir.IAdd(base, ir.Imm32(*word * word_size))};
        current_block->AppendNewInst(IR::Opcode::LoadStorage32,
                                     {IR::Value{0U}, IR::Value{offset}});
        const IR::U32 value{IR::Value{&current_block->back()}};
        ir.SetAttribute(attribute, ir.BitCast<IR::F32>(value), ir.Imm32(0U));
        program.info.stores.Set(attribute);
    }};
    for (uint32_t element = 0; element < 4; ++element) {
        forward(IR::Attribute::PositionX + element);
    }
    for (uint32_t index = 0; index < IR::NUM_GENERICS; ++index) {
        for (uint32_t element = 0; element < 4; ++element) {
            forward(IR::Attribute::Generic0X + index * 4 + element);
        }
    }
    for (uint32_t index = 0; index < 8; ++index) {
        if (source_stores[IR::Attribute::ClipDistance0 + index]) {
            forward(IR::Attribute::ClipDistance0 + index);
        }
    }
    forward(IR::Attribute::PointSize);
    forward(IR::Attribute::Layer);
    forward(IR::Attribute::ViewportIndex);

    IR::Block* const return_block{block_pool.Create(inst_pool)};
    IR::IREmitter{*return_block}.Epilogue();
    current_block->AddBranch(return_block);

    IR::AbstractSyntaxNode& merge{program.syntax_list.emplace_back()};
    merge.type = IR::AbstractSyntaxNode::Type::Block;
    merge.data.block = return_block;
    program.syntax_list.emplace_back().type = IR::AbstractSyntaxNode::Type::Return;

    program.blocks = GenerateBlocks(program.syntax_list);
    program.post_order_blocks = PostOrder(program.syntax_list.front());
    return program;
}

} // namespace Shader::Maxwell
