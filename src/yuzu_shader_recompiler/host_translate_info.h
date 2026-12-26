// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Shader {

// Try to keep entries here to a minimum
// They can accidentally change the cached information in a shader

/// Misc information about the host
struct HostTranslateInfo {
    bool support_float64{};      ///< True when the device supports 64-bit floats
    bool support_float16{};      ///< True when the device supports 16-bit floats
    bool support_int64{};        ///< True when the device supports 64-bit integers
    /// True when global memory a graphics program reaches through pointers loaded from a storage
    /// buffer can be searched in storage buffer windows the host binds
    bool support_pointer_windows{};
    bool needs_demote_reorder{}; ///< True when the device needs DemoteToHelperInvocation reordered
    bool support_snorm_render_buffer{};  ///< True when the device supports SNORM render buffers
    bool support_viewport_index_layer{}; ///< True when the device supports gl_Layer in VS
    uint32_t min_ssbo_alignment{};            ///< Minimum alignment supported by the device for SSBOs
    bool support_geometry_shader_passthrough{}; ///< True when the device supports geometry
                                                ///< passthrough shaders
    bool support_conditional_barrier{}; ///< True when the device supports barriers in conditional
                                        ///< control flow
    uint32_t max_bindless_descriptors_per_stage{8};
    uint32_t max_storage_images_per_stage{};
    bool support_null_descriptor{};
    bool support_separate_sampler{}; ///< True when images and samplers can be combined in shaders
    // Minimum distinct static samples worth moving to a versioned guest texture table.
    // Zero retains host-resolved descriptors.
    uint32_t direct_texture_threshold{};
    bool support_compute_direct_textures{}; ///< True when compute stages bind direct Set 1 texture/sampler tables
};

} // namespace Shader
