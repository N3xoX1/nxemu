// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Shader {

struct Profile {
    uint32_t supported_spirv{0x00010000};
    bool support_descriptor_aliasing{};
    bool support_sampled_image_array_nonuniform_indexing{};
    bool support_uniform_texel_buffer_array_nonuniform_indexing{};
    bool support_storage_image_array_nonuniform_indexing{};
    // MoltenVK needs one canonical uniform view; storage-buffer aliases remain available.
    bool disable_uniform_buffer_descriptor_aliasing{};
    bool support_int8{};
    bool support_int16{};
    bool support_storage_buffer_8bit{};
    bool support_storage_buffer_16bit{};
    bool support_int64{};
    bool support_vertex_instance_id{};
    bool support_float_controls{};
    bool support_separate_denorm_behavior{};
    bool support_separate_rounding_mode{};
    bool support_fp16_denorm_preserve{};
    bool support_fp32_denorm_preserve{};
    bool support_fp16_denorm_flush{};
    bool support_fp32_denorm_flush{};
    bool support_fp16_signed_zero_nan_preserve{};
    bool support_fp32_signed_zero_nan_preserve{};
    bool support_fp64_signed_zero_nan_preserve{};
    /// The device reports VK_KHR_workgroup_memory_explicit_layout. Whether shared memory is laid
    /// out explicitly also depends on the SPIR-V version: see SupportsExplicitWorkgroupLayout().
    bool support_explicit_workgroup_layout{};
    bool support_vote{};
    /// Subgroup built-ins and operations are usable before the fragment stage
    bool support_subgroup_in_vertex_stages{true};
    /// Geometry shader subgroup operations can be unavailable even when vertex stages support them.
    bool support_subgroup_in_geometry_stage{true};
    bool support_viewport_index_layer_non_geometry{};
    bool support_viewport_mask{};
    bool support_typeless_image_loads{};
    bool support_demote_to_helper_invocation{};
    bool support_int64_atomics{};
    bool support_derivative_control{};
    bool support_geometry_shader_passthrough{};
    bool support_native_ndc{};
    bool support_scaled_attributes{};
    bool support_multi_viewport{};
    bool support_geometry_streams{};

    bool warp_size_potentially_larger_than_guest{};

    bool lower_left_origin_mode{};
    /// Fragment outputs have to be declared even if they are not written to avoid undefined values.
    /// See Ori and the Blind Forest's main menu for reference.
    bool need_declared_frag_colors{};
    /// The host rounds values halfway between two 8-bit normalized steps up instead of down
    bool has_unorm8_round_half_up{};
    /// Prevents fast math optimizations that may cause inaccuracies
    bool need_fastmath_off{};
    /// Some GPU vendors use a different rounding precision when calculating texture pixel
    /// coordinates with the 16.8 format in the ImageGather instruction than the Maxwell
    /// architecture. Applying an offset does fix this mismatching rounding behaviour.
    bool need_gather_subpixel_offset{};

    /// OpFClamp is broken and OpFMax + OpFMin should be used instead
    bool has_broken_spirv_clamp{};
    /// The Position builtin needs to be wrapped in a struct when used as an input
    bool has_broken_spirv_position_input{};
    /// Offset image operands with an unsigned type do not work
    bool has_broken_unsigned_image_offsets{};
    /// Signed instructions with unsigned data types are misinterpreted
    bool has_broken_signed_operations{};
    /// Float controls break when fp16 is enabled
    bool has_broken_fp16_float_controls{};
    /// NoContraction makes fragment and compute shaders much slower to build
    bool has_slow_fragment_no_contraction{};
    /// The driver's compiler can write past its own buffers when two ifs in a row on the same
    /// condition both end with an OpPhi of an OpUndef value
    bool has_broken_chained_undef{};
    /// Large global-memory dispatch helpers make Metal register allocation pathological when inlined.
    bool avoid_global_memory_helper_inlining{};
    /// Compute programs index one descriptor array of their storage buffers where the buffer of an
    /// access is only known when it runs. NVIDIA inlines the helpers of these accesses, and builds
    /// for seconds a copy of the access per buffer. Needs non-uniform storage buffer indexing.
    bool index_storage_buffer_array{};
    /// Ignores SPIR-V ordered vs unordered using GLSL semantics
    bool ignore_nan_fp_comparisons{};
    /// Some drivers have broken support for OpVectorExtractDynamic on subgroup mask inputs
    bool has_broken_spirv_subgroup_mask_vector_extract_dynamic{};
    /// Some Qualcomm drivers miscompile SPIR-V's subgroup shuffle with a nonuniform lane index.
    bool has_broken_spirv_subgroup_shuffle{};
    uint32_t max_subgroup_size{};

    /// Maxwell and earlier nVidia architectures have broken robust support
    bool has_broken_robust{};

    uint64_t min_ssbo_alignment{};

    uint32_t max_user_clip_distances{};

    /// Largest compute shared memory the host accepts, in bytes. Zero means no limit.
    uint32_t max_compute_shared_memory_size{};

    /// The host cannot start a texel buffer view at an arbitrary offset: it rounds it down to
    /// its alignment. Views are then created at the aligned offset, and every texel buffer
    /// descriptor holds two views in an array of two: the one that is read, which can start before
    /// the range the guest bound, and one whose element count is the size the guest bound. The
    /// difference of their element counts is the number of leading elements to skip.
    bool texel_buffer_size_view{};

    /// Compute shaders mark the device pages they write in storage and image buffers
    bool track_storage_writes{};

    bool SupportsNativeStorage8Bit() const {
        return support_int8 && support_storage_buffer_8bit && support_descriptor_aliasing;
    }

    bool SupportsNativeStorage16Bit() const {
        return support_int16 && support_storage_buffer_16bit && support_descriptor_aliasing;
    }

    bool SupportsUniformBufferDescriptorAliasing() const {
        return support_descriptor_aliasing && !disable_uniform_buffer_descriptor_aliasing;
    }

    /// Shared memory is laid out with SPV_KHR_workgroup_memory_explicit_layout, which requires
    /// SPIR-V 1.4. Its Vulkan extension does not: a Vulkan 1.1 device can report it without
    /// VK_KHR_spirv_1_4.
    bool SupportsExplicitWorkgroupLayout() const {
        return support_explicit_workgroup_layout && supported_spirv >= 0x00010400;
    }
};

} // namespace Shader
