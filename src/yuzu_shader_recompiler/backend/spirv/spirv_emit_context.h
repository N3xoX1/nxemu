// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bitset>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>

#include <sirit/sirit.h>

#include "yuzu_shader_recompiler/backend/bindings.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/profile.h"
#include "yuzu_shader_recompiler/runtime_info.h"
#include "yuzu_shader_recompiler/shader_info.h"

namespace Shader::Backend::SPIRV {

using Sirit::Id;

class VectorTypes {
public:
    void Define(Sirit::Module& sirit_ctx, Id base_type, std::string_view name);

    [[nodiscard]] Id operator[](size_t size) const noexcept {
        return defs[size - 1];
    }

private:
    std::array<Id, 4> defs{};
};

struct TextureDefinition {
    Id id;
    Id sampled_type;
    Id pointer_type;
    Id image_type;
    uint32_t count;
    bool is_multisample;
    bool is_direct{};
    /// Read from push constants: element of its first slot pair, and the global
    /// image array it indexes (id is unused)
    bool is_bindless{};
    uint32_t bindless_index{};
    Id bindless_images{};
    /// Slot of the host selector reading this texture from a color attachment instead
    uint32_t attachment_read_slot{NO_ATTACHMENT_READ};

    static constexpr uint32_t NO_ATTACHMENT_READ = ~0U;

    TextureNumericType numeric_type{};
};

struct TextureBufferDefinition {
    Id id;
    Id image_type;
    uint32_t count;
    TextureNumericType numeric_type;
};

struct ImageBufferDefinition {
    Id id;
    Id image_type;
    uint32_t count;
    bool is_integer;
    bool is_signed{};
};

struct ImageDefinition {
    Id id;
    Id image_type;
    Id pointer_type;
    uint32_t count;
    bool is_integer;
    bool is_signed{};
    bool is_direct{};
};

struct UniformDefinitions {
    Id U8{};
    Id S8{};
    Id U16{};
    Id S16{};
    Id U32{};
    Id F32{};
    Id U32x2{};
    Id U32x4{};

    constexpr static size_t NumElements(Id UniformDefinitions::*member_ptr) {
        if (member_ptr == &UniformDefinitions::U8) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::S8) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::U16) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::S16) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::U32) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::F32) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::U32x2) {
            return 2;
        }
        if (member_ptr == &UniformDefinitions::U32x4) {
            return 4;
        }
        ASSERT(false);
        return 1;
    }

    constexpr static bool IsFloat(Id UniformDefinitions::*member_ptr) {
        if (member_ptr == &UniformDefinitions::F32) {
            return true;
        }
        return false;
    }
};

struct StorageTypeDefinition {
    Id array{};
    Id element{};
};

struct StorageTypeDefinitions {
    StorageTypeDefinition U8{};
    StorageTypeDefinition S8{};
    StorageTypeDefinition U16{};
    StorageTypeDefinition S16{};
    StorageTypeDefinition U32{};
    StorageTypeDefinition U64{};
    StorageTypeDefinition F32{};
    StorageTypeDefinition U32x2{};
    StorageTypeDefinition U32x4{};
};

struct StorageDefinitions {
    Id U8{};
    Id S8{};
    Id U16{};
    Id S16{};
    Id U32{};
    Id F32{};
    Id U64{};
    Id U32x2{};
    Id U32x4{};
};

enum class InputGenericLoadOp {
    None,
    Bitcast,
    SToF,
    UToF,
};

struct InputGenericInfo {
    Id id;
    Id pointer_type;
    Id component_type;
    InputGenericLoadOp load_op;
};

struct GenericElementInfo {
    Id id{};
    uint32_t first_element{};
    uint32_t num_components{};
};

/// Functions that find the storage buffer holding a guest address
struct GlobalMemoryFunctions {
    Id load_global_func_u32{};
    Id load_global_func_u32x2{};
    Id load_global_func_u32x4{};
    Id write_global_func_u32{};
    Id write_global_func_u32x2{};
    Id write_global_func_u32x4{};

    Id global_atomic_iadd_func_u32{};
    Id global_atomic_smin_func_u32{};
    Id global_atomic_umin_func_u32{};
    Id global_atomic_smax_func_u32{};
    Id global_atomic_umax_func_u32{};
    Id global_atomic_and_func_u32{};
    Id global_atomic_or_func_u32{};
    Id global_atomic_xor_func_u32{};
    Id global_atomic_exchange_func_u32{};
    Id global_atomic_compare_exchange_func_u32{};
};

class EmitContext final : public Sirit::Module {
public:
    Id runtime_samplers{};
    /// Descriptor set of the per-draw resources: 1 when the global heap is present
    uint32_t descriptor_set{};
    /// Packed push constant slots and the global sampler array
    uint32_t bindless_member_index{};
    Id bindless_index_pointer{};
    Id bindless_samplers{};
    Id bindless_sampler_type{};
    Id bindless_sampler_pointer{};
    Id runtime_sampler_type{};
    Id runtime_sampler_pointer{};
    bool runtime_samplers_linked{};
    Id runtime_image_write_mask{};
    Id runtime_image_write_mask_element{};
    Id write_track_bitmap{};
    Id write_track_bitmap_element{};
    Id track_write_func{};
    uint32_t write_track_member_index{};
    std::array<uint32_t, Info::MAX_SSBOS> ssbo_write_slots{};
    /// Indexed by the first flat index of each SSBO descriptor: nothing in the program writes it
    std::array<bool, Info::MAX_SSBOS> ssbo_read_only{};
    std::vector<uint32_t> image_buffer_write_slots;
    explicit EmitContext(const Profile& profile, const RuntimeInfo& runtime_info,
                         IR::Program& program, Bindings& binding);
    ~EmitContext();

    [[nodiscard]] Id Def(const IR::Value& value);

    [[nodiscard]] Id BitOffset8(const IR::Value& offset);
    [[nodiscard]] Id BitOffset16(const IR::Value& offset);
    [[nodiscard]] Id RemapSharedMemoryOffset(Id offset);

    Id Const(uint32_t value) {
        return Constant(U32[1], value);
    }

    Id Const(uint32_t element_1, uint32_t element_2) {
        return ConstantComposite(U32[2], Const(element_1), Const(element_2));
    }

    Id Const(uint32_t element_1, uint32_t element_2, uint32_t element_3) {
        return ConstantComposite(U32[3], Const(element_1), Const(element_2), Const(element_3));
    }

    Id Const(uint32_t element_1, uint32_t element_2, uint32_t element_3, uint32_t element_4) {
        return ConstantComposite(U32[4], Const(element_1), Const(element_2), Const(element_3),
                                 Const(element_4));
    }

    Id SConst(int32_t value) {
        return Constant(S32[1], value);
    }

    Id SConst(int32_t element_1, int32_t element_2) {
        return ConstantComposite(S32[2], SConst(element_1), SConst(element_2));
    }

    Id SConst(int32_t element_1, int32_t element_2, int32_t element_3) {
        return ConstantComposite(S32[3], SConst(element_1), SConst(element_2), SConst(element_3));
    }

    Id SConst(int32_t element_1, int32_t element_2, int32_t element_3, int32_t element_4) {
        return ConstantComposite(S32[4], SConst(element_1), SConst(element_2), SConst(element_3),
                                 SConst(element_4));
    }

    Id Const(float value) {
        return Constant(F32[1], value);
    }

    // Sirit interns types: arrays of one element type and length share an id, and so do structs
    // of the same members. A decoration of a kind may be applied to an id only once, so explicitly
    // laid out types are declared through these, which decorate each id the first time only.
    // Their arrays have unsigned lengths.
    [[nodiscard]] Id TypeStridedArray(Id element_type, uint32_t length, uint32_t stride);
    [[nodiscard]] Id TypeStridedRuntimeArray(Id element_type, uint32_t stride);
    /// A Block of a single member at offset 0
    [[nodiscard]] Id TypeBlock(Id member_type);
    /// An array that must not be laid out: the type of a Private or Function variable, or of a
    /// Workgroup variable without the explicit layout extension. Its length is signed, so it is
    /// never the id of a laid out array of the same element type and length, whose ArrayStride
    /// would apply to it too.
    [[nodiscard]] Id TypePlainArray(Id element_type, uint32_t length);

    // Declares every global variable of the module, hiding Sirit's own declaration, and adds it to
    // the interface of the entry point when the module's SPIR-V version allows it there. Before
    // 1.4 the interface may only list Input and Output variables; from 1.4 it has to list every
    // global variable the entry point uses, whatever its storage class.
    Id AddGlobalVariable(Id result_type, spv::StorageClass storage_class,
                         std::optional<Id> initializer = std::nullopt);

    /// The variables OpEntryPoint lists
    [[nodiscard]] std::span<const Id> Interfaces() const {
        return interfaces;
    }

    const Profile& profile;
    /// Rebuild fp16 denormals in conversions because the shader cannot ask the host to keep them.
    bool emulate_fp16_denormals{};
    const RuntimeInfo& runtime_info;
    Stage stage{};
    /// The stage has no host subgroups; warp operations see a single lane
    bool single_lane_subgroup{};

    Id void_id{};
    Id U1{};
    Id U8{};
    Id S8{};
    Id U16{};
    Id S16{};
    Id U64{};
    VectorTypes F32;
    VectorTypes U32;
    VectorTypes S32;
    VectorTypes F16;
    VectorTypes F64;

    Id true_value{};
    Id false_value{};
    Id u32_zero_value{};
    Id f32_zero_value{};

    UniformDefinitions uniform_types;
    StorageTypeDefinitions storage_types;

    Id private_u32{};

    Id shared_u8{};
    Id shared_u16{};
    Id shared_u32{};
    Id shared_u64{};
    Id shared_u32x2{};
    Id shared_u32x4{};

    Id input_f32{};
    Id input_u32{};
    Id input_s32{};

    Id output_f32{};
    Id output_u32{};

    Id image_u32{};

    /// Pointer to one view of a texel buffer descriptor, which holds two when
    /// Profile::texel_buffer_size_view is set: the one that is read, then the one that has the
    /// size the guest bound
    [[nodiscard]] Id TexelBufferView(Id descriptor, Id image_type, Id element);

    /// Coordinate in the view that is read for a coordinate the guest uses, given both views
    [[nodiscard]] Id TexelBufferCoord(Id coords, Id image, Id size_image);

    std::array<UniformDefinitions, Info::MAX_CBUFS> cbufs{};
    std::array<StorageDefinitions, Info::MAX_SSBOS> ssbos{};
    /// Buffers accessed only by non-returning 64-bit additions in this shader.
    std::bitset<Info::MAX_SSBOS> atomic64_add_reduction_buffers;
    std::vector<TextureBufferDefinition> texture_buffers;
    std::vector<ImageBufferDefinition> image_buffers;
    std::vector<TextureDefinition> textures;
    std::vector<ImageDefinition> images;

    bool uses_nonuniform_sampled_image{};
    bool uses_runtime_descriptor_array{};
    bool uses_nonuniform_uniform_texel_buffer{};
    bool uses_nonuniform_storage_image{};
    std::unordered_set<uint32_t> nonuniform_sampled_ids;

    Id workgroup_id{};
    Id local_invocation_id{};
    Id invocation_id{};
    Id patch_vertices_in{};
    Id sample_id{};
    Id is_helper_invocation{};
    Id subgroup_local_invocation_id{};
    Id subgroup_mask_eq{};
    Id subgroup_mask_lt{};
    Id subgroup_mask_le{};
    Id subgroup_mask_gt{};
    Id subgroup_mask_ge{};
    Id instance_id{};
    Id instance_index{};
    Id base_instance{};
    Id vertex_id{};
    Id vertex_index{};
    Id draw_index{};
    Id base_vertex{};
    Id front_face{};
    Id point_coord{};
    Id tess_coord{};
    Id clip_distances{};
    Id layer{};
    Id viewport_index{};
    Id viewport_mask{};
    Id primitive_id{};

    Id fswzadd_lut_a{};
    Id half_matrix_step_func{};
    Id fswzadd_lut_b{};

    Id indexed_load_func{};
    Id indexed_store_func{};

    Id rescaling_push_constants{};
    Id rescaling_textures_type{};
    Id rescaling_images_type{};
    uint32_t rescaling_textures_member_index{};
    uint32_t rescaling_images_member_index{};
    uint32_t rescaling_downfactor_member_index{};
    uint32_t pointer_windows_member_index{};
    uint32_t rescaling_attachment_reads_member_index{};
    uint32_t texture_rescaling_index{};
    uint32_t image_rescaling_index{};

    Id input_attachment_type{};
    std::array<Id, 8> input_attachments{};

    Id render_area_push_constant{};
    uint32_t render_are_member_index{};

    Id local_memory{};

    bool shared_memory_16_to_12_packing{};
    Id shared_memory_u8{};
    Id shared_memory_u16{};
    Id shared_memory_u32{};
    Id shared_memory_u64{};
    Id shared_memory_u32x2{};
    Id shared_memory_u32x4{};

    Id shared_memory_u32_type{};

    Id shared_store_u8_func{};
    Id shared_store_u16_func{};
    Id increment_cas_shared{};
    Id increment_cas_ssbo{};
    Id decrement_cas_shared{};
    Id decrement_cas_ssbo{};
    Id f32_add_cas{};
    /// 32-bit float additions to storage buffers use the host's atomic instead of f32_add_cas
    bool native_f32_add{};
    Id f16x2_add_cas{};
    Id f16x2_min_cas{};
    Id f16x2_max_cas{};
    Id f32x2_add_cas{};
    Id f32x2_min_cas{};
    Id f32x2_max_cas{};

    boost::container::small_vector<Id, 8> write_storage_cas_loop_funcs;

    /// The first entry reaches every storage buffer, the others those of each
    /// IR::Program::global_memory_routes entry
    std::vector<GlobalMemoryFunctions> global_memory_functions{1};
    std::unordered_map<const IR::Inst*, uint32_t> global_memory_route;

    [[nodiscard]] const GlobalMemoryFunctions& GlobalMemoryFunctionsOf(const IR::Inst* inst) const;

    bool need_input_position_indirect{};
    Id input_position{};
    /// The fragment shader emulates the alpha-to-coverage dither of render target 0
    bool alpha_to_coverage_dither{};
    std::array<InputGenericInfo, 32> input_generics{};

    // Task and mesh programs. Their stage buffer: the task's output region is the task payload
    // (the mesh stage's input region); the mesh output regions live in workgroup memory until
    // the epilogue copies them to the outputs. The two mesh instructions Sirit lacks are emitted
    // as OpStore markers with these operands and replaced after assembly (PatchMeshInstructions).
    struct MeshLineTarget {
        Id variable;    ///< arrayed output
        uint32_t element;    ///< vector element, or ~0 for a scalar output
        bool is_float;  ///< bitcast the stage buffer word to F32
    };
    Id mesh_payload{};
    Id mesh_payload_u32{};  ///< pointer type to one payload word
    Id mesh_attributes{};
    Id mesh_map{};
    Id mesh_primitive_count{};
    Id mesh_shared_u32{};   ///< pointer type to one workgroup word
    Id mesh_primitive_indices{};
    Id mesh_cull_primitive{};
    Id mesh_point_size{}; ///< PointSize output array of a mesh program, if any
    MeshInfo mesh_info{};
    uint32_t mesh_threads{};
    uint32_t mesh_attribute_words{};
    uint32_t mesh_map_bytes{};
    uint32_t mesh_primitive_base{}; ///< first word of the per-primitive groups
    std::vector<MeshLineTarget> mesh_vertex_targets;
    std::vector<MeshLineTarget> mesh_primitive_targets;
    std::array<Id, 2> mesh_outputs_marker{};
    std::array<Id, 4> mesh_tasks_marker{};

    Id output_point_size{};
    Id output_position{};
    std::array<std::array<GenericElementInfo, 4>, 32> output_generics{};

    Id output_tess_level_outer{};
    Id output_tess_level_inner{};
    std::array<Id, 30> patches{};

    std::array<Id, 8> frag_color{};
    /// Keep RT0 alpha unmodified until alpha testing and coverage have consumed it.
    bool defer_frag_alpha_rounding{};
    Id sample_mask{};
    Id frag_depth{};
    std::unordered_set<const IR::Inst*> frag_depth_ops;

    Id load_const_func_u8{};
    Id load_const_func_u16{};
    Id load_const_func_u32{};
    Id load_const_func_f32{};
    Id load_const_func_u32x2{};
    Id load_const_func_u32x4{};

private:
    Id DecorateArrayStride(Id array_type, uint32_t stride);

    /// Only filled by AddGlobalVariable
    std::vector<Id> interfaces;

    /// Array types already decorated, with their stride
    std::unordered_map<uint32_t, uint32_t> array_strides;
    /// Struct types already decorated as single-member blocks
    std::unordered_set<uint32_t> block_types;

    void DefineCommonTypes(const Info& info);
    void DefineCommonConstants();
    void DefineInterfaces(const IR::Program& program);
    void DefineLocalMemory(const IR::Program& program);
    void DefineSharedMemory(const IR::Program& program);
    void DefineSharedMemoryFunctions(const IR::Program& program);
    void DefineConstantBuffers(const Info& info, uint32_t& binding);
    void DefineConstantBufferIndirectFunctions(const Info& info);
    void DefineHalfMatrixFunction(const Info& info);
    void FindReadOnlyStorageBuffers(const IR::Program& program);
    void DefineStorageBuffers(const Info& info, uint32_t& binding);
    void DefineTextureBuffers(const Info& info, uint32_t& binding);
    void DefineImageBuffers(const Info& info, uint32_t& binding);
    void DefineTextures(const Info& info, uint32_t& binding, uint32_t& scaling_index, uint32_t& table_binding);
    void DefineBindlessTextures(const Info& info, uint32_t& scaling_index, uint32_t& index);
    void DefineRuntimeSamplers(const Info& info, uint32_t& table_binding);
    void DefineImages(const Info& info, uint32_t& binding, uint32_t& scaling_index);
    void DefineAttributeMemAccess(const Info& info);
    void DefineWriteStorageCasLoopFunction(const IR::Program& program);
    void DefineGlobalMemoryFunctions(const IR::Program& program);
    void DefineRescalingInput(const Info& info);
    void DefineRescalingInputPushConstant(const Info& info);
    void DefineWriteTrackingBitmap(const Info& info, uint32_t& binding);
    void DefineWriteTrackingFunction(const Info& info);
    void DefineRenderArea(const Info& info);
    void DefineInputAttachments(const Info& info, uint32_t& binding);

    void DefineInputs(const IR::Program& program);
    void DefineOutputs(const IR::Program& program);
    void DefineMesh(const IR::Program& program);
};

} // namespace Shader::Backend::SPIRV
