// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <bit>
#include <bitset>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <list>
#include <memory>
#include <sstream>
#include <unordered_set>

#include <fmt/format.h>
#include <boost/container/static_vector.hpp>

#include "yuzu_common/fs/fs.h"
#include "yuzu_common/fs/path_util.h"
#include "common/cityhash.h"
#include "yuzu_video_core/address_types.h"
#include <array>
#include <cstdint>
#include "yuzu_common/logging/log.h"
#include "video_settings.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/renderer_metal/metal_options.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/transform_feedback.h"
#include "common/scope_exit.h"
#include "common/virtual_buffer.h"
#include "yuzu_video_core/native_compile.h"
#include "yuzu_video_core/shader_notify.h"
#include "yuzu_video_core/renderer_metal/mtl_pipeline_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/frontend/maxwell/control_flow.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate_program.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/shader_environment.h"
#include "yuzu_video_core/pipeline_cache_store.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/renderer_metal/ir_to_mtl.h"
#include "yuzu_video_core/renderer_metal/maxwell_to_mtl.h"
#include "yuzu_video_core/renderer_vulkan/guest_pipeline_recorder.h"
#include "yuzu_video_core/shader_profile.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_compact.h"
#include "yuzu_video_core/shader_profile_context.h"
#include "yuzu_video_core/shader_profile_discovery.h"
#include "yuzu_video_core/shader_profile_guest_state.h"
#include "yuzu_video_core/shader_profile_journal.h"
#include "yuzu_video_core/shader_profile_provenance.h"
#include "yuzu_video_core/shader_profile_runtime.h"
#include "yuzu_video_core/shader_profile_synthetic_budget.h"
#include "yuzu_video_core/shader_profile_versions.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/renderer_metal/mtl_shader_util.h"

namespace Metal {

namespace {

using Shader::Backend::Bindings;

// Extra dependency bits tracked in CbufSizeDependencies (above banks 0..17, below bit 31
// TEXTURE_POOL_SIZE_BIT). Until a fragment shader has been translated once, its mask defaults
// to all-ones so depth flags remain conservatively specialized; afterwards, shaders that neither
// write gl_FragDepth nor write storage images normalize those flags to false so Z-prepass and
// base-pass draws share a single Metal pipeline.
constexpr uint32_t FRAG_STORES_DEPTH_BIT = 1U << 29;
constexpr uint32_t FRAG_STORAGE_IMAGE_WRITE_BIT = 1U << 30;

[[nodiscard]] uint32_t FragmentDependencies(const GraphicsPipeline& pipeline) {
    const CompactStageInfo* const info = pipeline.StageInfo(PipelineStage::Fragment);
    if (info == nullptr) {
        return 0;
    }
    const auto is_written = [](const auto& descriptor) { return descriptor.is_written; };
    uint32_t mask = info->stores_frag_depth ? FRAG_STORES_DEPTH_BIT : 0;
    if (info->runtime_image_write_mask_words != 0 ||
        std::ranges::any_of(info->image_descriptors, is_written) ||
        std::ranges::any_of(info->image_buffer_descriptors, is_written)) {
        mask |= FRAG_STORAGE_IMAGE_WRITE_BIT;
    }
    return mask;
}

struct RecordedEnvQueries {
    Shader::ProgramHeader sph{};
    std::array<uint32_t, 8> gp_passthrough{};
    Shader::Stage stage{};
    uint32_t start_address{};
    bool is_proprietary_driver{};
    std::optional<uint32_t> local_memory_size;
    std::optional<uint32_t> texture_bound;
    std::optional<uint32_t> shared_memory_size;
    std::optional<std::array<uint32_t, 3>> workgroup_size;
    std::optional<uint32_t> viewport_transform_state;
    std::optional<bool> has_hle_state;
    std::optional<uint32_t> texture_table_size;
    bool queried_texture_pool{};
    std::optional<Shader::TexturePoolInfo> texture_pool;
    struct RecordedTextureQuery {
        Shader::TextureHandleSource source;
        Shader::TextureQueryKind kind{};
        uint32_t answer{};
    };
    std::vector<RecordedTextureQuery> texture_queries;
    std::vector<std::pair<uint64_t, uint32_t>> cbuf_values;
    std::vector<std::pair<uint32_t, uint32_t>> cbuf_sizes;
    std::vector<std::pair<uint32_t, Shader::TextureType>> texture_types;
    std::vector<std::pair<uint32_t, Shader::TexturePixelFormat>> texture_pixel_formats;
    std::vector<std::pair<uint32_t, bool>> texture_is_integer;
    std::vector<std::pair<uint64_t, std::optional<Shader::ReplaceConstant>>> cbuf_replacements;

    [[nodiscard]] bool MatchesAndReplay(Shader::Environment& env) const {
        if (env.ShaderStage() != stage || env.StartAddress() != start_address ||
            env.GpPassthroughMask() != gp_passthrough ||
            env.IsProprietaryDriver() != is_proprietary_driver ||
            std::memcmp(&env.SPH(), &sph, sizeof(sph)) != 0) {
            return false;
        }
        if (local_memory_size && env.LocalMemorySize() != *local_memory_size) {
            return false;
        }
        if (texture_bound && env.TextureBoundBuffer() != *texture_bound) {
            return false;
        }
        if (shared_memory_size && env.SharedMemorySize() != *shared_memory_size) {
            return false;
        }
        if (workgroup_size && env.WorkgroupSize() != *workgroup_size) {
            return false;
        }
        if (has_hle_state && env.HasHLEMacroState() != *has_hle_state) {
            return false;
        }
        if (viewport_transform_state &&
            env.ReadViewportTransformState() != *viewport_transform_state) {
            return false;
        }
        for (const RecordedEnvQueries::RecordedTextureQuery& q : texture_queries) {
            if (env.ReadTextureQuery(q.source, q.kind) != q.answer) {
                return false;
            }
        }
        for (const auto& [key, expected] : cbuf_values) {
            const uint32_t bank = static_cast<uint32_t>(key >> 32);
            const uint32_t offset = static_cast<uint32_t>(key & 0xFFFFFFFFu);
            if (env.ReadCbufValue(bank, offset) != expected) {
                return false;
            }
        }
        for (const auto& [handle, expected] : texture_types) {
            if (env.ReadTextureType(handle) != expected) {
                return false;
            }
        }
        for (const auto& [handle, expected] : texture_pixel_formats) {
            if (env.ReadTexturePixelFormat(handle) != expected) {
                return false;
            }
        }
        for (const auto& [handle, expected] : texture_is_integer) {
            if (env.IsTexturePixelFormatInteger(handle) != expected) {
                return false;
            }
        }
        for (const auto& [key, expected] : cbuf_replacements) {
            const uint32_t bank = static_cast<uint32_t>(key >> 32);
            const uint32_t offset = static_cast<uint32_t>(key & 0xFFFFFFFFu);
            if (env.GetReplaceConstBuffer(bank, offset) != expected) {
                return false;
            }
        }
        for (const auto& [bank, expected] : cbuf_sizes) {
            if (env.ReadCbufSize(bank) != expected) {
                return false;
            }
        }
        if (texture_table_size && env.ReadTextureTableSize() != *texture_table_size) {
            return false;
        }
        if (queried_texture_pool) {
            const std::optional<Shader::TexturePoolInfo> live_pool = env.ReadTexturePoolInfo();
            if (live_pool.has_value() != texture_pool.has_value()) {
                return false;
            }
            if (live_pool && (live_pool->num_textures != texture_pool->num_textures ||
                              live_pool->num_samplers != texture_pool->num_samplers ||
                              live_pool->linked_samplers != texture_pool->linked_samplers)) {
                return false;
            }
        }
        return true;
    }
};

class RecordingEnvironment final : public Shader::Environment {
public:
    explicit RecordingEnvironment(Shader::Environment& inner_) : inner{inner_} {
        sph = inner.SPH();
        gp_passthrough_mask = inner.GpPassthroughMask();
        stage = inner.ShaderStage();
        start_address = inner.StartAddress();
        is_proprietary_driver = inner.IsProprietaryDriver();
        recorded.sph = sph;
        recorded.gp_passthrough = gp_passthrough_mask;
        recorded.stage = stage;
        recorded.start_address = start_address;
        recorded.is_proprietary_driver = is_proprietary_driver;
    }

    uint64_t ReadInstruction(uint32_t address) override {
        return inner.ReadInstruction(address);
    }

    uint32_t ReadTextureQuery(const Shader::TextureHandleSource& source,
                         Shader::TextureQueryKind kind) override {
        const uint32_t val = inner.ReadTextureQuery(source, kind);
        const bool seen = std::ranges::any_of(recorded.texture_queries, [&](const auto& q) {
            return q.source == source && q.kind == kind;
        });
        if (!seen) {
            recorded.texture_queries.push_back({source, kind, val});
        }
        return val;
    }

    uint32_t ReadCbufValue(uint32_t cbuf_index, uint32_t cbuf_offset) override {
        const uint32_t val = inner.ReadCbufValue(cbuf_index, cbuf_offset);
        const uint64_t key = (static_cast<uint64_t>(cbuf_index) << 32) | cbuf_offset;
        if (seen_cbuf_values.insert(key).second) {
            recorded.cbuf_values.emplace_back(key, val);
        }
        return val;
    }

    uint32_t ReadCbufSize(uint32_t cbuf_index) override {
        const uint32_t val = inner.ReadCbufSize(cbuf_index);
        if (seen_cbuf_sizes.insert(cbuf_index).second) {
            recorded.cbuf_sizes.emplace_back(cbuf_index, val);
        }
        return val;
    }

    uint32_t ReadTextureTableSize() override {
        const uint32_t val = inner.ReadTextureTableSize();
        if (!recorded.texture_table_size) {
            recorded.texture_table_size = val;
        }
        return val;
    }

    std::optional<Shader::TexturePoolInfo> ReadTexturePoolInfo() override {
        const std::optional<Shader::TexturePoolInfo> val = inner.ReadTexturePoolInfo();
        if (!recorded.queried_texture_pool) {
            recorded.queried_texture_pool = true;
            recorded.texture_pool = val;
        }
        return val;
    }

    Shader::TextureType ReadTextureType(uint32_t raw_handle) override {
        const Shader::TextureType val = inner.ReadTextureType(raw_handle);
        if (seen_tex_types.insert(raw_handle).second) {
            recorded.texture_types.emplace_back(raw_handle, val);
        }
        return val;
    }

    Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t raw_handle) override {
        const Shader::TexturePixelFormat val = inner.ReadTexturePixelFormat(raw_handle);
        if (seen_tex_formats.insert(raw_handle).second) {
            recorded.texture_pixel_formats.emplace_back(raw_handle, val);
        }
        return val;
    }

    bool IsTexturePixelFormatInteger(uint32_t raw_handle) override {
        const bool val = inner.IsTexturePixelFormatInteger(raw_handle);
        if (seen_tex_int.insert(raw_handle).second) {
            recorded.texture_is_integer.emplace_back(raw_handle, val);
        }
        return val;
    }

    // Asked through ReadTextureQuery, which records the answer.
    uint32_t ReadTextureSamples(uint32_t raw_handle) override {
        return inner.ReadTextureSamples(raw_handle);
    }

    Shader::TextureNumericType ReadTextureNumericType(uint32_t raw_handle) override {
        return inner.ReadTextureNumericType(raw_handle);
    }

    uint32_t ReadViewportTransformState() override {
        const uint32_t val = inner.ReadViewportTransformState();
        if (!recorded.viewport_transform_state) {
            recorded.viewport_transform_state = val;
        }
        return val;
    }

    uint32_t TextureBoundBuffer() const override {
        const uint32_t val = inner.TextureBoundBuffer();
        if (!recorded.texture_bound) {
            recorded.texture_bound = val;
        }
        return val;
    }

    uint32_t LocalMemorySize() const override {
        const uint32_t val = inner.LocalMemorySize();
        if (!recorded.local_memory_size) {
            recorded.local_memory_size = val;
        }
        return val;
    }

    uint32_t SharedMemorySize() const override {
        const uint32_t val = inner.SharedMemorySize();
        if (!recorded.shared_memory_size) {
            recorded.shared_memory_size = val;
        }
        return val;
    }

    std::array<uint32_t, 3> WorkgroupSize() const override {
        const std::array<uint32_t, 3> val = inner.WorkgroupSize();
        if (!recorded.workgroup_size) {
            recorded.workgroup_size = val;
        }
        return val;
    }

    bool HasHLEMacroState() const override {
        const bool val = inner.HasHLEMacroState();
        if (!recorded.has_hle_state) {
            recorded.has_hle_state = val;
        }
        return val;
    }

    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t bank, uint32_t offset) override {
        const std::optional<Shader::ReplaceConstant> val = inner.GetReplaceConstBuffer(bank, offset);
        const uint64_t key = (static_cast<uint64_t>(bank) << 32) | offset;
        if (seen_cbuf_replacements.insert(key).second) {
            recorded.cbuf_replacements.emplace_back(key, val);
        }
        return val;
    }

    void Dump(uint64_t pipeline_hash, uint64_t shader_hash) override {
        inner.Dump(pipeline_hash, shader_hash);
    }

    [[nodiscard]] RecordedEnvQueries TakeQueries() {
        return std::move(recorded);
    }

private:
    Shader::Environment& inner;
    mutable RecordedEnvQueries recorded;
    std::unordered_set<uint64_t> seen_cbuf_values;
    std::unordered_set<uint32_t> seen_cbuf_sizes;
    std::unordered_set<uint32_t> seen_tex_types;
    std::unordered_set<uint32_t> seen_tex_formats;
    std::unordered_set<uint32_t> seen_tex_int;
    std::unordered_set<uint64_t> seen_cbuf_replacements;
};

struct StageCacheKey {
    uint64_t unique_hash{};
    uint64_t runtime_hash{};
    uint32_t start_address{};
    uint32_t stage{};

    bool operator==(const StageCacheKey&) const noexcept = default;
};

struct StageCacheKeyHash {
    size_t operator()(const StageCacheKey& k) const noexcept {
        return static_cast<size_t>(k.unique_hash ^ (k.runtime_hash * 0x9E3779B97F4A7C15ull) ^
                                   (static_cast<uint64_t>(k.start_address) << 17) ^
                                   (static_cast<uint64_t>(k.stage) * 0xBF58476D1CE4E5B9ull));
    }
};

struct CachedGraphicsStage {
    MslShader msl;
    Shader::Info info;
    Bindings binding_out{};
    uint32_t screen_position_generics{};
    RecordedEnvQueries queries;
};

struct CachedComputeStage {
    std::vector<uint32_t> spirv;
    Shader::Info info;
    std::array<uint32_t, 3> workgroup_size{};
    RecordedEnvQueries queries;
};

template <typename T>
void HashBytes(uint64_t& h, const T& value) {
    static_assert(std::is_trivially_copyable_v<T>,
                  "HashBytes requires a trivially copyable value");
    const uint64_t chunk = Common::CityHash64(reinterpret_cast<const char*>(&value), sizeof(T));
    h ^= chunk + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
}

uint64_t HashVertexStageRuntime(const FixedPipelineState& state, const Bindings& binding_in,
                           bool reads_color_attachments) {
    uint64_t h = 0x123456789ABCDEF0ull;
    const bool draws_points = state.topology_class == MTL::PrimitiveTopologyClassPoint;
    HashBytes(h, draws_points);
    if (draws_points) {
        HashBytes(h, state.point_size);
    }
    HashBytes(h, state.ndc_minus_one_to_one);
    HashBytes(h, state.y_direction_negate);
    HashBytes(h, state.attribute_types);
    HashBytes(h, binding_in);
    HashBytes(h, reads_color_attachments);
    return h;
}

uint64_t HashFragmentStageRuntime(const FixedPipelineState& state, const Bindings& binding_in,
                             const Shader::Info* prev_info, bool reads_color_attachments,
                             uint32_t screen_position_generics) {
    uint64_t h = 0x0FEDCBA987654321ull;
    const bool has_prev = prev_info != nullptr;
    HashBytes(h, has_prev);
    if (prev_info != nullptr) {
        HashBytes(h, prev_info->stores.mask);
        const uint64_t mapping_count = static_cast<uint64_t>(prev_info->legacy_stores_mapping.size());
        HashBytes(h, mapping_count);
        for (const auto& [src_attr, dst_attr] : prev_info->legacy_stores_mapping) {
            HashBytes(h, src_attr);
            HashBytes(h, dst_attr);
        }
    }
    HashBytes(h, state.alpha_test_func);
    HashBytes(h, state.alpha_test_ref);
    HashBytes(h, state.alpha_to_coverage);
    HashBytes(h, state.alpha_to_coverage_dither);
    HashBytes(h, state.sample_count);
    HashBytes(h, state.force_early_z);
    HashBytes(h, state.depth_equal_readonly);
    HashBytes(h, state.dual_source_blend);
    HashBytes(h, state.guest_depth_d24);
    HashBytes(h, state.d24_frag_depth_equal);
    HashBytes(h, state.color_output_types);
    uint8_t unorm8_mask{};
    uint8_t pixel_local_mask{};
    for (size_t i = 0; i < state.color_attachments.size(); ++i) {
        const MTL::PixelFormat fmt = state.color_attachments[i].format;
        if (fmt == MTL::PixelFormatRGBA8Unorm || fmt == MTL::PixelFormatRGBA8Unorm_sRGB ||
            fmt == MTL::PixelFormatBGRA8Unorm || fmt == MTL::PixelFormatBGRA8Unorm_sRGB ||
            fmt == MTL::PixelFormatR8Unorm || fmt == MTL::PixelFormatRG8Unorm) {
            unorm8_mask |= static_cast<uint8_t>(1u << i);
        }
        if (fmt != MTL::PixelFormatInvalid && state.color_output_types[i] == 0) {
            pixel_local_mask |= static_cast<uint8_t>(1u << i);
        }
    }
    HashBytes(h, unorm8_mask);
    HashBytes(h, reads_color_attachments);
    if (reads_color_attachments) {
        HashBytes(h, screen_position_generics);
        HashBytes(h, pixel_local_mask);
    }
    HashBytes(h, binding_in);
    return h;
}

// Flags that Vulkan sets are false here on purpose: each one selects an emulation path the
// recompiler already has for older GPUs.
Shader::Profile MakeProfile(const Device& device) {
    Shader::Profile profile{};

    // SPIR-V 1.3 matches what host_shaders is built against, and it's the
    // highest version SPIRV-Cross takes cleanly for what we need.
    profile.supported_spirv = 0x00010300;

    // Argument buffers dislike aliasing distinct descriptors onto one slot.
    profile.support_descriptor_aliasing = false;

    profile.support_int8 = true;
    profile.support_int16 = true;
    profile.support_int64 = device.SupportsMetal3();

    // MSL has no gl_VertexIndex/gl_InstanceIndex distinction, the recompiler
    // emulates it with base vertex and base instance.
    profile.support_vertex_instance_id = false;

    // No SPV_KHR_float_controls analogue, MSL fixes rounding and denormal
    // behaviour instead of letting the shader pick.
    profile.support_float_controls = false;

    profile.support_vote = true;
    // Fragment and compute only, those are the stages where MSL exposes the
    // SIMD-group functions a subgroup vote lowers to. Claim more and the
    // recompiler emits a vote in a vertex shader, which won't compile.
    profile.support_subgroup_in_vertex_stages = false;
    profile.support_subgroup_in_geometry_stage = false;

    // Apple GPUs are 32 wide, matching the guest, but discrete AMD parts are
    // 64. The recompiler masks ballot results down only when told to.
    profile.warp_size_potentially_larger_than_guest = device.GetSubgroupSize() > 32;

    // [[render_target_array_index]] is writable from a vertex shader on Apple
    // GPUs, so layered rendering doesn't need a geometry stage.
    profile.support_viewport_index_layer_non_geometry = true;
    profile.support_multi_viewport = true;

    // Apple Silicon (Read-Write Texture Tier 2) supports reading storage textures
    // without an explicit format qualifier in MSL (matching Vulkan's
    // shaderStorageImageReadWithoutFormat). Leaving this false replaces every
    // typeless image read (e.g. RE Engine / Monster Hunter Rise) with 0.
    profile.support_typeless_image_loads =
        device.GetDevice()->readWriteTextureSupport() >= MTL::ReadWriteTextureTier2;

    profile.support_demote_to_helper_invocation = true;
    profile.support_int64_atomics = false;
    profile.support_derivative_control = false;

    // Metal has neither geometry shaders nor their passthrough extension.
    // Geometry stages are handled at the IR level via FindForwardedLayerAttribute
    // and VtgVertexToCompute + VtgGeometryToCompute.
    profile.support_geometry_shader_passthrough = false;
    profile.support_geometry_streams = false;

    // Metal clip space is 0..1 only, so we have to emit the depth range fixup.
    profile.support_native_ndc = false;
    profile.lower_left_origin_mode = false;

    // Tier 2 argument buffers let us index a resource array with a value that
    // varies across the quad. All four kinds need it, leave any false and the
    // recompiler emits a scalar fallback loop.
    const bool nonuniform_indexing = device.SupportsArgumentBuffersTier2();
    profile.support_sampled_image_array_nonuniform_indexing = nonuniform_indexing;
    profile.support_storage_image_array_nonuniform_indexing = nonuniform_indexing;
    profile.support_uniform_texel_buffer_array_nonuniform_indexing = nonuniform_indexing;

    // No NV_viewport_array2 equivalent, a vertex shader can write one viewport
    // index and not a mask.
    profile.support_viewport_mask = false;

    // Apple GPUs round the gather coordinate the way Maxwell does, so the
    // half-texel correction some desktop GPUs need would shift every gather.
    profile.need_gather_subpixel_offset = false;

    // MSL wants a complete fragment output struct, undeclared colour outputs
    // read as undefined otherwise.
    profile.need_declared_frag_colors = true;

    // Fast math changes NaN and infinity handling in ways guest shaders notice.
    profile.need_fastmath_off = true;

    // Apple GPU behaviour NxEmu already measured through MoltenVK: unorm8
    // render targets round half up, NoContraction in fragment shaders makes the
    // Metal compiler slow, inlined global memory helpers make compute builds
    // pathological, and Metal refuses kernels over its shared memory limit.
    profile.has_unorm8_round_half_up = true;
    profile.has_slow_fragment_no_contraction = true;
    profile.avoid_global_memory_helper_inlining = true;
    profile.max_compute_shared_memory_size = 32768;

    // Two views per texel buffer, see BufferCacheRuntime::BindTextureBuffer.
    profile.texel_buffer_size_view = true;

    profile.min_ssbo_alignment = 16;
    profile.max_user_clip_distances = 8;
    profile.max_subgroup_size = device.GetSubgroupSize();

    return profile;
}

Shader::HostTranslateInfo MakeHostTranslateInfo(const Device& device) {
    return Shader::HostTranslateInfo{
        .support_float64 = false, // MSL has no double precision at all.
        .support_float16 = true,  // half is native and fast on Apple GPUs.
        .support_int64 = device.SupportsMetal3(),
        .needs_demote_reorder = false,
        .support_snorm_render_buffer = true,
        .support_viewport_index_layer = true,
        .min_ssbo_alignment = 16,
        .support_geometry_shader_passthrough = false,
        // Apple Silicon / Metal supports threadgroup_barrier inside loops and uniform
        // conditional branches (matching Vulkan/MoltenVK). Leaving this false runs
        // ConditionalBarrierPass, which deletes Barrier instructions inside loops/ifs
        // and causes threadgroup memory races (flickering/corrupted tiles).
        .support_conditional_barrier = true,
        // Tier 2 argument buffers support 500,000+ textures/samplers/buffers in a
        // single argument buffer; capping at 64 rejected RE Engine's bindless
        // texture arrays (e.g. Monster Hunter Rise: 929-2644 descriptors/stage).
        .max_bindless_descriptors_per_stage =
            device.SupportsArgumentBuffersTier2() ? 500000u : 64u,
        .max_storage_images_per_stage =
            device.SupportsArgumentBuffersTier2() ? 500000u : 64u,
        // Metal backs NULL_IMAGE_VIEW_ID with resident 1x1x1 ShaderRead|ShaderWrite dummy
        // textures whose out-of-bounds writes are discarded by hardware, matching Vulkan's
        // nullDescriptor semantics for runtime storage image tables.
        .support_null_descriptor = true,
        .support_separate_sampler = true,
        .support_compute_direct_textures = true,
    };
}

// The recompiler's spelling of a Maxwell comparison, for the alpha test it bakes
// into the fragment shader.
Shader::CompareFunction MaxwellToCompareFunction(
    Tegra::Engines::Maxwell3D::Regs::ComparisonOp comparison) {
    using Op = Tegra::Engines::Maxwell3D::Regs::ComparisonOp;
    switch (comparison) {
    case Op::Never_D3D:
    case Op::Never_GL:
        return Shader::CompareFunction::Never;
    case Op::Less_D3D:
    case Op::Less_GL:
        return Shader::CompareFunction::Less;
    case Op::Equal_D3D:
    case Op::Equal_GL:
        return Shader::CompareFunction::Equal;
    case Op::LessEqual_D3D:
    case Op::LessEqual_GL:
        return Shader::CompareFunction::LessThanEqual;
    case Op::Greater_D3D:
    case Op::Greater_GL:
        return Shader::CompareFunction::Greater;
    case Op::NotEqual_D3D:
    case Op::NotEqual_GL:
        return Shader::CompareFunction::NotEqual;
    case Op::GreaterEqual_D3D:
    case Op::GreaterEqual_GL:
        return Shader::CompareFunction::GreaterThanEqual;
    case Op::Always_D3D:
    case Op::Always_GL:
        return Shader::CompareFunction::Always;
    default:
        return Shader::CompareFunction::Always;
    }
}

// Everything the recompiler needs that isn't in the guest bytecode. Taken from
// the pipeline key and never from live Maxwell registers, so a pipeline can be
// rebuilt outside the draw that first wanted it, which is what the disk shader
// cache is for. Every value here has to be in the key too, they all change the
// compiled shader.
/// Declares the float color attachments a fragment shader reads at its own pixel as
/// input attachments, which SPIRV-Cross turns into framebuffer fetch.
void FindColorAttachmentReads(Shader::IR::Program& program, const FixedPipelineState& state,
                              uint32_t screen_position_generics) {
    if (!Shader::Optimization::FindPixelLocalTextureReads(program, screen_position_generics)) {
        return;
    }
    uint32_t mask{};
    for (size_t index = 0; index < state.color_attachments.size(); ++index) {
        if (state.color_attachments[index].format != MTL::PixelFormatInvalid &&
            state.color_output_types[index] == 0) {
            mask |= 1U << index;
        }
    }
    if (mask == 0) {
        for (Shader::TextureDescriptor& desc : program.info.texture_descriptors) {
            desc.pixel_local_read = Shader::PixelLocalRead::None;
        }
        return;
    }
    program.info.input_attachment_mask = mask;
}

Shader::InputTopology MaxwellToInputTopology(
    Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology) {
    using Topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
    switch (topology) {
    case Topology::Points:
        return Shader::InputTopology::Points;
    case Topology::Lines:
    case Topology::LineLoop:
    case Topology::LineStrip:
        return Shader::InputTopology::Lines;
    case Topology::Triangles:
    case Topology::TriangleStrip:
    case Topology::TriangleFan:
    case Topology::Quads:
    case Topology::QuadStrip:
    case Topology::Polygon:
    case Topology::Patches:
        return Shader::InputTopology::Triangles;
    case Topology::LinesAdjacency:
    case Topology::LineStripAdjacency:
        return Shader::InputTopology::LinesAdjacency;
    case Topology::TrianglesAdjacency:
    case Topology::TriangleStripAdjacency:
        return Shader::InputTopology::TrianglesAdjacency;
    }
    return Shader::InputTopology::Triangles;
}

std::optional<Shader::VtgTopology> MaxwellToVtgTopology(
    Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology) {
    using Topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
    switch (topology) {
    case Topology::Points:
        return Shader::VtgTopology::Points;
    case Topology::Lines:
        return Shader::VtgTopology::Lines;
    case Topology::LineLoop:
        return Shader::VtgTopology::LineLoop;
    case Topology::LineStrip:
        return Shader::VtgTopology::LineStrip;
    case Topology::Triangles:
        return Shader::VtgTopology::Triangles;
    case Topology::TriangleStrip:
        return Shader::VtgTopology::TriangleStrip;
    case Topology::TriangleFan:
    case Topology::Polygon:
        return Shader::VtgTopology::TriangleFan;
    case Topology::Quads:
        return Shader::VtgTopology::Quads;
    case Topology::QuadStrip:
        return Shader::VtgTopology::QuadStrip;
    case Topology::LinesAdjacency:
        return Shader::VtgTopology::LinesAdjacency;
    case Topology::LineStripAdjacency:
        return Shader::VtgTopology::LineStripAdjacency;
    case Topology::TrianglesAdjacency:
        return Shader::VtgTopology::TrianglesAdjacency;
    case Topology::TriangleStripAdjacency:
        return Shader::VtgTopology::TriangleStripAdjacency;
    case Topology::Patches:
        break;
    }
    return std::nullopt;
}

Shader::VtgVertexInputs MakeVtgVertexInputs(const FixedPipelineState& state) {
    Shader::VtgVertexInputs inputs{};
    for (size_t index = 0; index < inputs.size(); ++index) {
        const FixedPipelineState::VertexAttribute& attribute = state.attributes[index];
        const MTL::VertexFormat format = attribute.format;
        const Shader::AttributeType attr_type = static_cast<Shader::AttributeType>(state.attribute_types[index]);
        if (format == MTL::VertexFormatInvalid || attr_type == Shader::AttributeType::Disabled) {
            continue;
        }
        Shader::VtgVertexAttribute& input = inputs[index];
        input.buffer = static_cast<uint8_t>(attribute.buffer_index);
        const bool is_float = attr_type == Shader::AttributeType::Float ||
                              attr_type == Shader::AttributeType::UnsignedScaled ||
                              attr_type == Shader::AttributeType::SignedScaled;
        const auto set = [&](Shader::VtgComponentType type, uint8_t components, uint8_t bits) {
            input.type = type;
            input.components = components;
            input.bits = bits;
        };
        const Shader::VtgComponentType uint_type =
            is_float ? Shader::VtgComponentType::UScaled : Shader::VtgComponentType::UInt;
        const Shader::VtgComponentType sint_type =
            is_float ? Shader::VtgComponentType::SScaled : Shader::VtgComponentType::SInt;

        switch (format) {
        case MTL::VertexFormatUCharNormalized: set(Shader::VtgComponentType::UNorm, 1, 8); break;
        case MTL::VertexFormatUChar2Normalized: set(Shader::VtgComponentType::UNorm, 2, 8); break;
        case MTL::VertexFormatUChar3Normalized: set(Shader::VtgComponentType::UNorm, 3, 8); break;
        case MTL::VertexFormatUChar4Normalized: set(Shader::VtgComponentType::UNorm, 4, 8); break;
        case MTL::VertexFormatCharNormalized: set(Shader::VtgComponentType::SNorm, 1, 8); break;
        case MTL::VertexFormatChar2Normalized: set(Shader::VtgComponentType::SNorm, 2, 8); break;
        case MTL::VertexFormatChar3Normalized: set(Shader::VtgComponentType::SNorm, 3, 8); break;
        case MTL::VertexFormatChar4Normalized: set(Shader::VtgComponentType::SNorm, 4, 8); break;
        case MTL::VertexFormatUChar: set(uint_type, 1, 8); break;
        case MTL::VertexFormatUChar2: set(uint_type, 2, 8); break;
        case MTL::VertexFormatUChar3: set(uint_type, 3, 8); break;
        case MTL::VertexFormatUChar4: set(uint_type, 4, 8); break;
        case MTL::VertexFormatChar: set(sint_type, 1, 8); break;
        case MTL::VertexFormatChar2: set(sint_type, 2, 8); break;
        case MTL::VertexFormatChar3: set(sint_type, 3, 8); break;
        case MTL::VertexFormatChar4: set(sint_type, 4, 8); break;

        case MTL::VertexFormatUShortNormalized: set(Shader::VtgComponentType::UNorm, 1, 16); break;
        case MTL::VertexFormatUShort2Normalized: set(Shader::VtgComponentType::UNorm, 2, 16); break;
        case MTL::VertexFormatUShort3Normalized: set(Shader::VtgComponentType::UNorm, 3, 16); break;
        case MTL::VertexFormatUShort4Normalized: set(Shader::VtgComponentType::UNorm, 4, 16); break;
        case MTL::VertexFormatShortNormalized: set(Shader::VtgComponentType::SNorm, 1, 16); break;
        case MTL::VertexFormatShort2Normalized: set(Shader::VtgComponentType::SNorm, 2, 16); break;
        case MTL::VertexFormatShort3Normalized: set(Shader::VtgComponentType::SNorm, 3, 16); break;
        case MTL::VertexFormatShort4Normalized: set(Shader::VtgComponentType::SNorm, 4, 16); break;
        case MTL::VertexFormatUShort: set(uint_type, 1, 16); break;
        case MTL::VertexFormatUShort2: set(uint_type, 2, 16); break;
        case MTL::VertexFormatUShort3: set(uint_type, 3, 16); break;
        case MTL::VertexFormatUShort4: set(uint_type, 4, 16); break;
        case MTL::VertexFormatShort: set(sint_type, 1, 16); break;
        case MTL::VertexFormatShort2: set(sint_type, 2, 16); break;
        case MTL::VertexFormatShort3: set(sint_type, 3, 16); break;
        case MTL::VertexFormatShort4: set(sint_type, 4, 16); break;
        case MTL::VertexFormatHalf: set(Shader::VtgComponentType::Float, 1, 16); break;
        case MTL::VertexFormatHalf2: set(Shader::VtgComponentType::Float, 2, 16); break;
        case MTL::VertexFormatHalf3: set(Shader::VtgComponentType::Float, 3, 16); break;
        case MTL::VertexFormatHalf4: set(Shader::VtgComponentType::Float, 4, 16); break;

        case MTL::VertexFormatUInt: set(uint_type, 1, 32); break;
        case MTL::VertexFormatUInt2: set(uint_type, 2, 32); break;
        case MTL::VertexFormatUInt3: set(uint_type, 3, 32); break;
        case MTL::VertexFormatUInt4: set(uint_type, 4, 32); break;
        case MTL::VertexFormatInt: set(sint_type, 1, 32); break;
        case MTL::VertexFormatInt2: set(sint_type, 2, 32); break;
        case MTL::VertexFormatInt3: set(sint_type, 3, 32); break;
        case MTL::VertexFormatInt4: set(sint_type, 4, 32); break;
        case MTL::VertexFormatFloat: set(Shader::VtgComponentType::Float, 1, 32); break;
        case MTL::VertexFormatFloat2: set(Shader::VtgComponentType::Float, 2, 32); break;
        case MTL::VertexFormatFloat3: set(Shader::VtgComponentType::Float, 3, 32); break;
        case MTL::VertexFormatFloat4: set(Shader::VtgComponentType::Float, 4, 32); break;

        case MTL::VertexFormatUInt1010102Normalized:
            set(Shader::VtgComponentType::UNorm, 4, 0);
            input.packed_offsets = {0, 10, 20, 30};
            input.packed_bits = {10, 10, 10, 2};
            break;
        case MTL::VertexFormatInt1010102Normalized:
            set(Shader::VtgComponentType::SNorm, 4, 0);
            input.packed_offsets = {0, 10, 20, 30};
            input.packed_bits = {10, 10, 10, 2};
            break;
        case MTL::VertexFormatFloatRG11B10:
            set(Shader::VtgComponentType::Float, 3, 0);
            input.packed_offsets = {0, 11, 22, 0};
            input.packed_bits = {11, 11, 10, 0};
            break;
        default:
            break;
        }
    }
    return inputs;
}

Shader::RuntimeInfo MakeRuntimeInfo(
    const FixedPipelineState& state, const Shader::IR::Program& program,
    const Shader::IR::Program* previous_program, bool has_geometry,
    std::optional<Shader::IR::Attribute> forwarded_layer = std::nullopt,
    const std::array<Shader::TransformFeedbackVarying, 256>* xfb_varyings = nullptr,
    uint32_t xfb_count = 0) {
    using Maxwell = Tegra::Engines::Maxwell3D::Regs;
    Shader::RuntimeInfo info;
    if (previous_program != nullptr) {
        info.previous_stage_stores = previous_program->info.stores;
        info.previous_stage_legacy_stores_mapping = previous_program->info.legacy_stores_mapping;
        if (previous_program->is_geometry_passthrough) {
            info.previous_stage_stores.mask |= previous_program->info.passthrough.mask;
        }
    } else {
        info.previous_stage_stores.mask.set();
    }

    const float point_size = std::bit_cast<float>(state.point_size);
    const bool draws_points = state.topology_class == MTL::PrimitiveTopologyClassPoint;

    switch (program.stage) {
    case Shader::Stage::VertexB:
        if (!has_geometry) {
            if (draws_points) {
                info.fixed_state_point_size = point_size;
            }
            // Metal clip space is 0..1 only, so a guest using OpenGL-style -1..1
            // NDC needs the depth conversion emitted into the shader.
            info.convert_depth_mode = state.ndc_minus_one_to_one;
            // The constant the guest's shaders read as YDirection.
            info.y_negate = state.y_direction_negate;
            info.forwarded_layer_attribute = forwarded_layer;
        }
        // Every vertex input has to be declared with the type the vertex
        // descriptor actually delivers. A mismatch reads an integer attribute as
        // a float, or the other way round, and says nothing.
        for (size_t index = 0; index < state.attribute_types.size(); ++index) {
            info.generic_input_types[index] =
                static_cast<Shader::AttributeType>(state.attribute_types[index]);
        }
        break;
    case Shader::Stage::TessellationEval:
        // Domain, spacing and winding are execution modes on the evaluation
        // program so the recompiler needs them up front. This doesn't make
        // tessellation work, both stages are still dropped below, it only makes
        // the SPIR-V describe the guest's actual domain.
        info.tess_clockwise = state.tessellation_clockwise != 0;
        info.tess_primitive = [&state] {
            switch (static_cast<Maxwell::Tessellation::DomainType>(state.tessellation_domain)) {
            case Maxwell::Tessellation::DomainType::Isolines:
                return Shader::TessPrimitive::Isolines;
            case Maxwell::Tessellation::DomainType::Triangles:
                return Shader::TessPrimitive::Triangles;
            case Maxwell::Tessellation::DomainType::Quads:
                return Shader::TessPrimitive::Quads;
            }
            return Shader::TessPrimitive::Triangles;
        }();
        info.tess_spacing = [&state] {
            switch (static_cast<Maxwell::Tessellation::Spacing>(state.tessellation_spacing)) {
            case Maxwell::Tessellation::Spacing::Integer:
                return Shader::TessSpacing::Equal;
            case Maxwell::Tessellation::Spacing::FractionalOdd:
                return Shader::TessSpacing::FractionalOdd;
            case Maxwell::Tessellation::Spacing::FractionalEven:
                return Shader::TessSpacing::FractionalEven;
            }
            return Shader::TessSpacing::Equal;
        }();
        break;
    case Shader::Stage::Geometry:
        info.input_topology =
            MaxwellToInputTopology(static_cast<Maxwell::PrimitiveTopology>(state.topology));
        if (program.output_topology == Shader::OutputTopology::PointList) {
            info.fixed_state_point_size = point_size;
        }
        // Geometry is the last stage before rasterisation, so the -1..1 -> 0..1
        // clip space conversion belongs here and not in the vertex shader.
        // EmitEmitVertex applies it per emitted vertex.
        info.convert_depth_mode = state.ndc_minus_one_to_one;
        // The constant the guest's shaders read as YDirection.
        info.y_negate = state.y_direction_negate;
        break;
    case Shader::Stage::Fragment: {
        // Early-Z is an execution mode baked into the shader so it's part of the
        // key. Force it ONLY where it can't change results. Under
        // EarlyFragmentTests a discarding shader still writes depth for the
        // texels it threw away, and that geometry then occludes everything
        // behind it.
        //
        // The discard test has to include the alpha test. The SPIR-V backend
        // emits that as an OpKill after collect_shader_info_pass has run, so
        // uses_demote_to_helper_invocation is false for exactly the alpha-tested
        // surfaces that make this dangerous. Saying no costs nothing, the
        // hardware may apply early-Z anyway.
        const Tegra::Engines::Maxwell3D::Regs::ComparisonOp alpha_op =
            static_cast<Tegra::Engines::Maxwell3D::Regs::ComparisonOp>(state.alpha_test_func);
        const bool alpha_test_discards =
            alpha_op != Tegra::Engines::Maxwell3D::Regs::ComparisonOp::Always_GL &&
            alpha_op != Tegra::Engines::Maxwell3D::Regs::ComparisonOp::Always_D3D;
        info.alpha_to_coverage_dither = state.EmulatesAlphaToCoverageDither();
        const bool dither_discards =
            info.alpha_to_coverage_dither && program.info.stores_frag_alpha[0];
        const bool alpha_to_coverage_discards =
            state.alpha_to_coverage != 0 && program.info.stores_frag_alpha[0];
        const bool may_discard = program.info.uses_demote_to_helper_invocation ||
                                 alpha_test_discards || dither_discards ||
                                 alpha_to_coverage_discards || program.info.stores_sample_mask;
        // Apple Silicon TBDR enables Early-Z automatically for side-effect-free
        // fragment shaders, but forces Late-Z when a shader writes to a storage
        // image without [[early_fragment_tests]]. On M-series GPUs, Late-Z depth
        // interpolation can differ by ~0.5 ULP from the Z-prepass's Early-Z/HSR
        // depth, causing read-only Equal depth passes to reject pixels in a moire
        // pattern (e.g. Immortals Fenyx Rising virtual-texturing rocks).
        // Scope this strictly to storage-image writes on read-only depth-Equal
        // passes: forcing [[early_fragment_tests]] on SSBO-writing G-buffer and
        // deferred passes (such as TOTK's tile-classification / title mural
        // shaders) suppresses their SSBO writes and breaks tiled shading.
        const bool has_storage_image_writes =
            program.info.runtime_image_write_mask_words != 0 ||
            std::ranges::any_of(program.info.image_descriptors,
                                [](const auto& desc) { return desc.is_written; }) ||
            std::ranges::any_of(program.info.image_buffer_descriptors,
                                [](const auto& desc) { return desc.is_written; });
        info.force_early_z =
            (state.force_early_z || (state.depth_equal_readonly && has_storage_image_writes)) &&
            !may_discard && !program.info.stores_frag_depth;
        // Alpha test is fixed function on Maxwell and Metal has no equivalent,
        // so the recompiler emits it. Without this every alpha-tested surface
        // draws as a solid quad.
        info.alpha_test_func = MaxwellToCompareFunction(
            static_cast<Tegra::Engines::Maxwell3D::Regs::ComparisonOp>(state.alpha_test_func));
        info.alpha_test_reference = std::bit_cast<float>(state.alpha_test_ref);

        info.dual_source_blend = state.dual_source_blend != 0;
        info.quantize_d24_frag_depth = state.guest_depth_d24 && program.info.stores_frag_depth;

        // MSL wants a fragment output's type to match its attachment's format.
        // Writing float4 into an integer attachment is a hard compilation error,
        // not a conversion.
        for (size_t index = 0; index < info.color_output_types.size(); ++index) {
            info.color_output_types[index] =
                static_cast<Shader::AttributeType>(state.color_output_types[index]);
            const MTL::PixelFormat fmt = state.color_attachments[index].format;
            info.color_output_unorm8[index] =
                fmt == MTL::PixelFormatRGBA8Unorm || fmt == MTL::PixelFormatRGBA8Unorm_sRGB ||
                fmt == MTL::PixelFormatBGRA8Unorm || fmt == MTL::PixelFormatBGRA8Unorm_sRGB ||
                fmt == MTL::PixelFormatR8Unorm || fmt == MTL::PixelFormatRG8Unorm;
        }
        break;
    }
    default:
        break;
    }

    // How many vertices one geometry shader invocation reads.
    using Topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
    switch (static_cast<Topology>(state.topology)) {
    case Topology::Points:
        info.input_topology = Shader::InputTopology::Points;
        break;
    case Topology::Lines:
    case Topology::LineLoop:
    case Topology::LineStrip:
        info.input_topology = Shader::InputTopology::Lines;
        break;
    case Topology::LinesAdjacency:
    case Topology::LineStripAdjacency:
        info.input_topology = Shader::InputTopology::LinesAdjacency;
        break;
    case Topology::TrianglesAdjacency:
    case Topology::TriangleStripAdjacency:
        info.input_topology = Shader::InputTopology::TrianglesAdjacency;
        break;
    default:
        info.input_topology = Shader::InputTopology::Triangles;
        break;
    }

    // No caller passes these right now, see the note in the stage loop on why the
    // capture path translates without xfb decorations on purpose.
    if (xfb_varyings != nullptr && program.stage == Shader::Stage::VertexB) {
        info.xfb_varyings = *xfb_varyings;
        info.xfb_count = xfb_count;
    }
    return info;
}

} // Anonymous namespace

// How the shader has to declare a vertex input, given what the vertex
// descriptor will hand it. MUST agree with VertexFormat() in ir_to_mtl, a
// disagreement isn't a validation error, the attribute just reads as the wrong
// thing. Scaled types are approximated, Metal has no *_USCALED equivalent so we
// deliver and declare the integer, and a shader wanting the widened float value
// gets an unscaled integer.
Shader::AttributeType AttributeTypeOf(const IR::VertexInputBlock::Attribute& attribute) {
    if (attribute.enable == 0) {
        // Attributes without a buffer are fed from the zero-filled null buffer, but the
        // shader has to declare them Disabled the same way Vulkan does
        // (vk_pipeline_cache.cpp CastAttributeType, off the enabled bit).
        //
        // Declare Float instead and it reads the null buffer and gives
        // (0,0,0,0). Disabled makes the recompiler substitute the architectural
        // default (0,0,0,1) at EmitGetAttribute. A mesh whose blend-weight
        // stream is constant collapses toward the origin on the w=0 form.
        return Shader::AttributeType::Disabled;
    }
    switch (attribute.numeric) {
    case IR::VertexNumeric::UInt:
        return Shader::AttributeType::UnsignedInt;
    case IR::VertexNumeric::SInt:
        return Shader::AttributeType::SignedInt;
    case IR::VertexNumeric::UScaled:
        // Scaled isn't integer. The data is integer in memory but the shader
        // reads a float carrying its value, and the recompiler only does that
        // conversion if we tell it the attribute is scaled.
        return Shader::AttributeType::UnsignedScaled;
    case IR::VertexNumeric::SScaled:
        return Shader::AttributeType::SignedScaled;
    default:
        return Shader::AttributeType::Float;
    }
}

// Dual-source blending makes the fragment shader declare a second output for
// index 1 instead of a second attachment. That changes the shader's signature so
// it belongs in the pipeline key.
bool ComputeAttachment0DualSourceBlend(const IR::TargetsBlock& targets,
                                       const IR::BlendBlock& blend) {
    const VideoCore::Surface::PixelFormat format = targets.output_formats[0];
    const IR::BlendBlock::Target& target = blend.targets[0];
    if (target.enable == 0 || format == VideoCore::Surface::PixelFormat::Invalid ||
        VideoCore::Surface::IsPixelFormatInteger(format)) {
        return false;
    }
    return IR::UsesSecondSource(target);
}


size_t GraphicsPipelineCacheKey::Hash() const noexcept {
    const uint64_t hash = Common::CityHash64(reinterpret_cast<const char*>(this), sizeof(*this));
    return static_cast<size_t>(hash);
}

size_t ComputePipelineCacheKey::Hash() const noexcept {
    const uint64_t hash = Common::CityHash64(reinterpret_cast<const char*>(this), sizeof(*this));
    return static_cast<size_t>(hash);
}

namespace {

template <typename T>
size_t VectorBytes(const std::vector<T>& vector) {
    return vector.capacity() * sizeof(T);
}

size_t QueryBytes(const RecordedEnvQueries& queries) {
    return VectorBytes(queries.texture_queries) + VectorBytes(queries.cbuf_values) +
           VectorBytes(queries.cbuf_sizes) + VectorBytes(queries.texture_types) +
           VectorBytes(queries.texture_pixel_formats) + VectorBytes(queries.texture_is_integer) +
           VectorBytes(queries.cbuf_replacements);
}

size_t EntryBytes(const CachedGraphicsStage& entry) {
    // Shader::Info alone is ~15 KiB; the MSL source is usually the larger part.
    return sizeof(entry) + entry.msl.source.capacity() + entry.msl.entry_point.capacity() +
           QueryBytes(entry.queries);
}

size_t EntryBytes(const CachedComputeStage& entry) {
    return sizeof(entry) + VectorBytes(entry.spirv) + QueryBytes(entry.queries);
}

/// Least recently used translations, bounded by their host memory as well as their count.
template <typename Entry>
class StageLru {
public:
    StageLru(size_t max_entries_, size_t max_bytes_)
        : max_entries{max_entries_}, max_bytes{max_bytes_} {}

    [[nodiscard]] std::shared_ptr<const Entry> Find(const StageCacheKey& key) {
        std::scoped_lock lock{mutex};
        const typename std::unordered_map<StageCacheKey, Slot, StageCacheKeyHash>::iterator it = slots.find(key);
        if (it == slots.end()) {
            return {};
        }
        order.splice(order.end(), order, it->second.position);
        return it->second.entry;
    }

    void Store(const StageCacheKey& key, std::shared_ptr<const Entry> entry) {
        const size_t bytes = EntryBytes(*entry);
        std::scoped_lock lock{mutex};
        if (const typename std::unordered_map<StageCacheKey, Slot, StageCacheKeyHash>::iterator it = slots.find(key); it != slots.end()) {
            used_bytes = used_bytes - it->second.bytes + bytes;
            it->second.entry = std::move(entry);
            it->second.bytes = bytes;
            order.splice(order.end(), order, it->second.position);
        } else {
            order.push_back(key);
            slots.emplace(key, Slot{std::move(entry), std::prev(order.end()), bytes});
            used_bytes += bytes;
        }
        // The entry just stored stays even when it alone is over the budget.
        while ((used_bytes > max_bytes || slots.size() > max_entries) && order.size() > 1) {
            const typename std::unordered_map<StageCacheKey, Slot, StageCacheKeyHash>::iterator victim = slots.find(order.front());
            used_bytes -= victim->second.bytes;
            slots.erase(victim);
            order.pop_front();
        }
    }

private:
    struct Slot {
        std::shared_ptr<const Entry> entry;
        std::list<StageCacheKey>::iterator position;
        size_t bytes;
    };

    std::mutex mutex;
    std::unordered_map<StageCacheKey, Slot, StageCacheKeyHash> slots;
    std::list<StageCacheKey> order;
    size_t used_bytes{};
    const size_t max_entries;
    const size_t max_bytes;
};

namespace Profile = VideoCommon::ShaderProfile;

// Dynamic-state projection matching Metal's baked vs dynamic pipeline state.
// Recipes in recipes.nxr still keep all 278 full guest words; these bits only
// select which dynamic fields are masked when pairing recipes with vulkan.nxc.
constexpr Vulkan::DynamicFeatures METAL_RECORDING_FEATURES{
    .has_extended_dynamic_state = true,
    .has_extended_dynamic_state_2 = true,
    .has_extended_dynamic_state_2_extra = true,
    .has_extended_dynamic_state_3_blend = false,
    .has_extended_dynamic_state_3_enables = true,
    .has_dynamic_vertex_input = false,
    .has_vertex_stride_workaround = true,
};

struct PortableGraphicsPrefix {
    std::array<uint64_t, 6> unique_hashes{};
    std::array<std::array<uint32_t, 18>, 5> cbuf_sizes{};
    std::array<uint32_t, 2> texture_pool{};
};
static_assert(sizeof(PortableGraphicsPrefix) == 104 * sizeof(uint32_t));

struct PortableGraphicsKey {
    std::array<uint64_t, 6> unique_hashes{};
    std::array<std::array<uint32_t, 18>, 5> cbuf_sizes{};
    std::array<uint32_t, 2> texture_pool{};
    Vulkan::FixedPipelineState state{};
};
static_assert(sizeof(PortableGraphicsKey) == 1400);
static_assert(std::has_unique_object_representations_v<PortableGraphicsKey>);

struct PortableComputeKey {
    uint64_t unique_hash{};
    uint32_t shared_memory_size{};
    std::array<uint32_t, 3> workgroup_size{};
    std::array<uint32_t, 8> cbuf_sizes{};
    uint32_t texture_table_size{};
    uint32_t reserved{};
};
static_assert(sizeof(PortableComputeKey) == Profile::Journal::ComputeWords * sizeof(uint32_t));
static_assert(std::has_unique_object_representations_v<PortableComputeKey>);

constexpr size_t PORTABLE_RECORD_ID_BYTES = 32;

std::string ReadSmallFile(const std::filesystem::path& path, size_t max_bytes) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        throw std::runtime_error("Cannot open NXShader file");
    }
    const size_t size = static_cast<size_t>(in.tellg());
    if (size > max_bytes) {
        throw std::runtime_error("NXShader file exceeds size limit");
    }
    in.seekg(0, std::ios::beg);
    std::string out(size, '\0');
    if (size > 0 && !in.read(out.data(), static_cast<std::streamsize>(size))) {
        throw std::runtime_error("Cannot read NXShader file");
    }
    return out;
}

GraphicsPipelineCacheKey ProjectImportedGraphics(const Device& device, const Profile::Recipe& recipe) {
    using Maxwell = Tegra::Engines::Maxwell3D::Regs;
    using EngineHint = Tegra::Engines::Maxwell3D::EngineHint;
    using namespace Profile::GuestState;

    std::array<uint32_t, RegisterCount> words{};
    Maxwell::PrimitiveTopology topology{};
    EngineHint engine_hint{};
    for (const auto& [address, value] : *recipe.guest_registers) {
        if (address < words.size()) {
            words[address] = value;
        } else if (address == TopologyKey) {
            topology = static_cast<Maxwell::PrimitiveTopology>(value);
        } else if (address == EngineHintKey) {
            engine_hint = static_cast<EngineHint>(value);
        }
    }
    Maxwell regs;
    static_assert(sizeof(regs) == sizeof(words));
    std::memcpy(&regs, words.data(), sizeof(regs));

    IR::TargetsBlock targets{};
    IR::RasterBlock raster{};
    IR::DepthStencilBlock depth_stencil{};
    IR::BlendBlock blend{};
    IR::VertexInputBlock vertex_input{};
    IR::VertexBuffersBlock vertex_buffers{};
    IR::Lower(regs, targets);
    IR::Lower(regs, raster);
    IR::Lower(regs, depth_stencil);
    IR::Lower(regs, blend);
    IR::Lower(regs, vertex_input);
    IR::Lower(regs, vertex_buffers);

    PipelineAttachments attachments;
    for (uint32_t index = 0; index < targets.output_formats.size(); ++index) {
        const VideoCore::Surface::PixelFormat guest = targets.output_formats[index];
        if (guest != VideoCore::Surface::PixelFormat::Invalid) {
            attachments.formats[index] = SurfaceFormat(device, guest).format;
            attachments.num_color = index + 1;
        }
    }
    const Tegra::Texture::MsaaMode samples = regs.tir_mode == Maxwell::TIRMode::RasterNTargetM
                             ? static_cast<Tegra::Texture::MsaaMode>(regs.anti_alias_raster)
                             : regs.anti_alias_samples_mode;
    attachments.sample_count = std::min(static_cast<uint32_t>(VideoCommon::NumSamples(samples)),
                                        device.GetMaxSampleCount());
    attachments.assume_readable_depth_2d = regs.zeta_enable && attachments.sample_count == 1;
    return {
        .unique_hashes = recipe.shader_hashes,
        .state = BuildFixedPipelineState(device.SupportsDepth24Stencil8(),
                                         PipelineBlocks{
                                             .targets = targets,
                                             .raster = raster,
                                             .depth_stencil = depth_stencil,
                                             .blend = blend,
                                             .vertex_input = vertex_input,
                                             .vertex_buffers = vertex_buffers,
                                             .topology = static_cast<IR::Topology>(topology),
                                             .captures_outputs =
                                                 regs.transform_feedback_enabled != 0,
                                             .has_geometry_stage = recipe.shader_hashes[4] != 0,
                                         },
                                         attachments),
        .hle_replacements = engine_hint == EngineHint::OnHLEMacro ? 1u : 0u,
        .cbuf_sizes = recipe.cbuf_sizes,
        .texture_pool = recipe.texture_pool,
    };
}

// A portable recipe describes the guest programs and recorded values. Framebuffer
// details and environment reads must agree with the live draw before its PSO can
// enter the native cache.
GraphicsPipelineCacheKey ImportedLookupKey(GraphicsPipelineCacheKey key) {
    // The mask names every replacement in a live draw. The compilation proof
    // checks which replacements the translated shader actually queried.
    key.hle_replacements = 0;
    key.cbuf_sizes = {};
    key.texture_pool = {};
    if (key.unique_hashes[4] == 0) {
        key.state.topology = 0;
        if (key.state.topology_class != MTL::PrimitiveTopologyClassPoint) {
            key.state.point_size = 0;
        }
    }
    key.state.guest_depth_d24 = false;
    key.state.d24_frag_depth_equal = false;
    key.state.depth_equal_readonly = false;
    return key;
}

ComputePipelineCacheKey ImportedLookupKey(ComputePipelineCacheKey key) {
    key.cbuf_sizes = {};
    key.texture_table_size = 0;
    return key;
}

VideoCommon::FileEnvironment DecodeEnvironment(const VideoCommon::SharedShaderBytes& bytes,
                                               std::shared_ptr<const std::vector<uint64_t>> shared) {
    VideoCommon::FileEnvironment environment;
    std::istringstream input(bytes.String(), std::ios::binary);
    environment.Deserialize(input, std::move(shared));
    return environment;
}
} // Anonymous namespace

struct PipelineCache::StageTranslationCache {
    StageLru<CachedGraphicsStage> graphics{4096, 64ULL << 20};
    StageLru<CachedComputeStage> compute{1024, 16ULL << 20};

    [[nodiscard]] std::shared_ptr<const CachedGraphicsStage> FindGraphics(
        const StageCacheKey& key) {
        return graphics.Find(key);
    }

    void StoreGraphics(const StageCacheKey& key, std::shared_ptr<const CachedGraphicsStage> entry) {
        graphics.Store(key, std::move(entry));
    }

    [[nodiscard]] std::shared_ptr<const CachedComputeStage> FindCompute(const StageCacheKey& key) {
        return compute.Find(key);
    }

    void StoreCompute(const StageCacheKey& key, std::shared_ptr<const CachedComputeStage> entry) {
        compute.Store(key, std::move(entry));
    }
};

struct PipelineCache::ImportedPipelines {
    struct Graphics {
        std::unique_ptr<GraphicsPipeline> pipeline;
        std::vector<VideoCommon::FileEnvironment> environments;
        std::string portable_record_id;
        bool guest_depth_d24{};
        bool d24_frag_depth_equal{};
        bool depth_equal_readonly{};
        bool needs_frag_depth{};
        bool needs_storage_image_write{};
    };
    struct Compute {
        std::unique_ptr<ComputePipeline> pipeline;
        VideoCommon::FileEnvironment environment;
        std::string portable_record_id;
    };
    std::unordered_map<GraphicsPipelineCacheKey, std::vector<Graphics>> graphics;
    std::unordered_map<ComputePipelineCacheKey, std::vector<Compute>> compute;
    Profile::ProgramEquivalence programs;
    /// Memory the proofs of the prepared pipelines hold, limited by CandidateWarmupBudget.
    std::atomic<size_t> proof_bytes{0};
    size_t prepared{};

    /// Accounts for one more pipeline, unless its proof does not fit in the budget.
    [[nodiscard]] bool Retain(size_t bytes) {
        const size_t used = proof_bytes.load(std::memory_order_relaxed);
        if (bytes > Profile::CandidateWarmupBudget::MaxBytes - used) {
            return false;
        }
        proof_bytes.store(used + bytes, std::memory_order_relaxed);
        ++prepared;
        return true;
    }
};

/// What the player left to the background from the loading screen. A build runs on the worker pool,
/// but only the GPU thread may touch the caches: it publishes what is ready between two draws.
struct PipelineCache::BackgroundWarmup {
    std::mutex mutex;
    std::deque<StoredBuild> builds;
    std::vector<Publish> ready;
    std::atomic<bool> has_ready{false};
    bool stopping{false};
};

PipelineCache::PipelineCache(Tegra::MaxwellDeviceMemoryManager& device_memory_,
                             const Device& device_, Scheduler& scheduler_,
                             VideoCore::ShaderNotify& shader_notify_)
    : VideoCommon::ShaderCache{device_memory_}, device{device_}, scheduler{scheduler_},
      shader_notify{shader_notify_},
      use_asynchronous_shaders{videoSettings.use_asynchronous_shaders},
      profile{MakeProfile(device_)}, host_info{MakeHostTranslateInfo(device_)},
      stage_cache{std::make_unique<StageTranslationCache>()},
      depth_stencil_cache{device_},
      serialization_thread{1, "MtlPipelineSerialization", {}, Common::ThreadPriority::Low} {
    graphics_profile = profile;
    graphics_profile.avoid_global_memory_helper_inlining = false;
    graphics_host_info = host_info;
    // The window base and size reach the shader through the push constants, as on Vulkan
    graphics_host_info.support_pointer_windows = host_info.support_int64;
    const size_t hw_threads = std::max<size_t>(1, std::thread::hardware_concurrency());
    const size_t num_workers = std::max<size_t>(1, hw_threads - 1);
    live_background_workers = std::max<size_t>(2, hw_threads / 2);
    workers = std::make_unique<ShaderWorkerPool>(num_workers, "MetalShaderBuilder");
    // Cap background async builds during live gameplay so guest CPU, GPU, and real-time
    // audio threads always keep ample uncontended cores; LoadDiskResources temporarily
    // lifts this cap to all workers for maximum warm-cache preload throughput.
    workers->SetMaxBackgroundWorkers(live_background_workers);
    last_archive_flush = std::chrono::steady_clock::now();
}

void PipelineCache::MaybeFlushMetal4Archive(bool graphics_added, bool compute_added) {
    // ~PipelineCache used to be the only writer, so any hard kill, crash or
    // force-quit left the archive at zero bytes and the next session rebuilt
    // every pipeline from MSL.
    //
    // serializeAsArchiveAndFlushToURL rewrites the archive under an exclusive
    // per-stage compiler lock, so keep mid-session flushes infrequent AND only run
    // them when the worker pool is idle (zero stalls during shader bursts).
    constexpr uint32_t PIPELINES_PER_FLUSH = 128;
    constexpr std::chrono::seconds MIN_FLUSH_INTERVAL = std::chrono::seconds{120};

    if (graphics_added) {
        ++graphics_pipelines_since_archive_flush;
    }
    if (compute_added) {
        ++compute_pipelines_since_archive_flush;
    }
    const uint32_t total_pending =
        graphics_pipelines_since_archive_flush + compute_pipelines_since_archive_flush;
    if (total_pending < PIPELINES_PER_FLUSH) {
        return;
    }
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if (last_archive_flush != std::chrono::steady_clock::time_point{} &&
        now - last_archive_flush < MIN_FLUSH_INTERVAL) {
        return;
    }
    // Defer while shader workers are actively compiling a burst; keep the counters
    // armed so the flush runs as soon as the pool goes idle (or at shutdown).
    if (workers && !workers->IsIdle()) {
        return;
    }
    const bool save_graphics = graphics_pipelines_since_archive_flush > 0;
    const bool save_compute = compute_pipelines_since_archive_flush > 0;
    graphics_pipelines_since_archive_flush = 0;
    compute_pipelines_since_archive_flush = 0;
    last_archive_flush = now;
    device.SaveMetal4Archive(save_graphics, save_compute);
}

PipelineCache::~PipelineCache() {
    // Destroy the recorder before draining serialization_thread so its final flush
    // finishes while the worker and its mutex are still alive.
    guest_recipe_recorder.reset();
    if (background_warmup) {
        std::scoped_lock lock{background_warmup->mutex};
        background_warmup->stopping = true;
    }
    // Drain the pool before any pipeline is destroyed. The workers abandon queued
    // work on stop_requested(), so an unbuilt pipeline never signals completion
    // and ~GraphicsPipeline waits for exactly that signal.
    if (workers) {
        workers->WaitForRequests();
    }
    background_warmup.reset();
    serialization_thread.WaitForRequests();
    // After the drain, so everything this session compiled is in the serializer
    // before it gets written out.
    device.SaveMetal4Archive();
    ClearLibraryCache(device.GetDevice() ? device.GetDevice()->registryID() : 0);
}

void PipelineCache::StartBackgroundWarmup(std::deque<StoredBuild> builds) {
    // Few at a time: the pool takes requests in order, so what the game itself needs waits for these
    // builds only, not for the whole backlog.
    constexpr size_t MAX_BUILDS_IN_FLIGHT = 2;
    shader_notify.AddBackgroundWarmup(static_cast<uint32_t>(builds.size()));
    background_warmup = std::make_unique<BackgroundWarmup>();
    background_warmup->builds = std::move(builds);
    for (size_t index = 0; index < MAX_BUILDS_IN_FLIGHT; ++index) {
        QueueBackgroundBuild();
    }
}

void PipelineCache::QueueBackgroundBuild() {
    workers->QueueWork([this] {
        BackgroundWarmup& warmup = *background_warmup;
        StoredBuild build;
        {
            std::scoped_lock lock{warmup.mutex};
            if (warmup.stopping || warmup.builds.empty()) {
                return;
            }
            build = std::move(warmup.builds.front());
            warmup.builds.pop_front();
        }
        if (Publish publish = build()) {
            std::scoped_lock lock{warmup.mutex};
            warmup.ready.push_back(std::move(publish));
            warmup.has_ready.store(true, std::memory_order_release);
        }
        shader_notify.MarkBackgroundWarmupDone();
        QueueBackgroundBuild();
    });
}

void PipelineCache::PublishBackgroundBuilds() {
    if (!background_warmup || !background_warmup->has_ready.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<Publish> ready;
    {
        std::scoped_lock lock{background_warmup->mutex};
        ready.swap(background_warmup->ready);
        background_warmup->has_ready.store(false, std::memory_order_release);
    }
    for (const Publish& publish : ready) {
        publish();
    }
}

void PipelineCache::EndFrame() noexcept {
    if (guest_recipe_recorder) {
        guest_recipe_recorder->EndFrame();
    }
}

std::string PipelineCache::CapturePortableGraphicsKey(
    const GraphicsPipelineCacheKey& key,
    Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology) const {
    if (!recording_enabled || maxwell3d == nullptr) {
        return {};
    }
    const Vulkan::GuestPipelineState guest = Vulkan::GuestPipelineState::Capture(maxwell3d->regs, topology,
                                                           maxwell3d->engine_state);
    PortableGraphicsKey portable{
        .unique_hashes = key.unique_hashes,
        .cbuf_sizes = key.cbuf_sizes,
        .texture_pool = key.texture_pool,
        .state = guest.Project(METAL_RECORDING_FEATURES),
    };
    return std::string(reinterpret_cast<const char*>(&portable), sizeof(portable));
}

void PipelineCache::AssociatePortableRecord(const std::string& record_id) {
    if (!recording_enabled || record_id.size() != PORTABLE_RECORD_ID_BYTES ||
        portable_cache_filename.empty() || capture_context.empty()) {
        return;
    }
    serialization_thread.QueueWork(
        [path = portable_cache_filename, context = capture_context, record_id]() {
            try {
                VideoCommon::CacheStore::AssociateContext(
                    path, VideoCommon::CacheStore::VulkanShaderAbi, record_id, context);
            } catch (const std::exception& error) {
                LOG_DEBUG(Render_Metal, "Could not associate portable shader record: {}",
                          error.what());
            }
        });
}

void PipelineCache::AliasPortableRecord(std::shared_ptr<std::string> source_id,
                                        std::string new_key) {
    if (!recording_enabled || !source_id || new_key.size() != sizeof(PortableGraphicsKey) ||
        portable_cache_filename.empty() || capture_context.empty()) {
        return;
    }
    serialization_thread.QueueWork([path = portable_cache_filename, context = capture_context,
                                    source_id = std::move(source_id),
                                    new_key = std::move(new_key)]() {
        if (source_id->size() != PORTABLE_RECORD_ID_BYTES) {
            return;
        }
        try {
            VideoCommon::CacheStore::AliasRecord(path, VideoCommon::CacheStore::VulkanShaderAbi,
                                                 *source_id, new_key, context);
        } catch (const std::exception& error) {
            LOG_DEBUG(Render_Metal, "Could not alias portable shader record: {}", error.what());
        }
    });
}

void PipelineCache::ImportProfile(const std::filesystem::path& store,
                                  const std::filesystem::path& base_dir, uint64_t title_id,
                                  std::string_view content_identity, std::string_view game_path,
                                  std::string_view game_context, std::stop_token stop_loading,
                                  const VideoCore::DiskResourceLoadCallback& callback,
                                  VideoCore::ShaderImportRequest& request) try {
    using namespace VideoCore;
    if (stop_loading.stop_requested()) {
        return;
    }
    if (game_path.empty()) {
        throw std::runtime_error("Local game resource directory is required");
    }
    std::filesystem::path root = std::filesystem::path(Common::FS::ToU8String(game_path)).parent_path();
    if (root.empty()) {
        root = std::filesystem::current_path();
    }
    if (const char* override_root = std::getenv("NXEMU_SHADER_GAME_ROOT"); override_root && *override_root) {
        root = std::filesystem::path(Common::FS::ToU8String(override_root));
    }
    const std::string context = Profile::ValidContext(content_identity) ? std::string(content_identity)
                                                                  : Profile::UnidentifiedContext(title_id);
    const std::string import_context =
        Profile::ValidContext(content_identity) && Profile::ValidContext(game_context)
            ? std::string(game_context)
            : context;
    const bool keep_export_metadata = Profile::ValidContext(content_identity);
    Profile::MissingProgramResolver find_missing;
    if (request.loader) {
        find_missing = [&](const std::set<std::string>& missing, const Profile::ResourceProgress& progress) {
            return Profile::FindActiveRomfsPrograms(*request.loader, title_id, missing, progress);
        };
    }
    Profile::ImportReport report;
    callback(LoadCallbackStage::ReadProfile, 0, 0);
    std::vector<VideoCommon::ShaderProfile::Recipe> recipes = Profile::Read(std::filesystem::path(Common::FS::ToU8String(request.file)), root, title_id, nullptr,
                                 nullptr, [&](size_t done, size_t total) {
                                     if (stop_loading.stop_requested()) {
                                         return false;
                                     }
                                     callback(LoadCallbackStage::ReadProfile, done, total);
                                     return true;
                                 }, &report, context, nullptr, nullptr, true, find_missing, true);

    using JournalEntry = Profile::Journal::Entry;
    const uint32_t feature_bits = Vulkan::GuestPipelineRecorder::FeatureBits(METAL_RECORDING_FEATURES);
    std::map<std::string, std::vector<JournalEntry>> imported_entries;

    struct PendingImport {
        VideoCommon::CacheStore::Record metal_record;
        VideoCommon::CacheStore::Record portable_record;
        std::string target_context;
        bool generated{};
        bool compute{};
    };
    std::vector<PendingImport> pending;
    pending.reserve(recipes.size());

    size_t saved{}, saved_compute{};
    callback(LoadCallbackStage::ImportProfile, 0, recipes.size());
    Profile::SyntheticSetBudget synthetic_budget;
    for (size_t index = 0; index < recipes.size(); ++index) {
        if (stop_loading.stop_requested()) {
            return;
        }
        VideoCommon::ShaderProfile::Recipe& recipe = recipes[index];
        PendingImport item;
        item.compute = recipe.compute;
        item.target_context = recipe.requires_validation ? recipe.source_context : import_context;
        item.generated = !recipe.requires_validation && recipe.synthetic;
        JournalEntry journal_entry{};
        bool have_journal_entry{};
        if (recipe.compute) {
            const ComputePipelineCacheKey key{
                .unique_hash = recipe.shader_hashes[0],
                .shared_memory_size = recipe.shared_memory_size,
                .workgroup_size = recipe.workgroup_size,
                .cbuf_sizes = recipe.compute_cbuf_sizes,
                // Vulkan records a TIC count. Metal's native key folds the whole
                // pool, which is checked against the live environment at dispatch.
            };
            item.metal_record.key.assign(reinterpret_cast<const char*>(&key), sizeof(key));
            const PortableComputeKey portable_key{
                .unique_hash = recipe.shader_hashes[0],
                .shared_memory_size = recipe.shared_memory_size,
                .workgroup_size = recipe.workgroup_size,
                .cbuf_sizes = recipe.compute_cbuf_sizes,
                .texture_table_size = recipe.texture_table_size,
            };
            item.portable_record.key.assign(reinterpret_cast<const char*>(&portable_key),
                                            sizeof(portable_key));
            journal_entry[0] = Profile::Journal::ComputeFlag;
            std::memcpy(journal_entry.data() + 1, &portable_key, sizeof(portable_key));
            have_journal_entry = true;
        } else if (recipe.guest_registers && recipe.shader_hashes[1] != 0) {
            const GraphicsPipelineCacheKey key = ProjectImportedGraphics(device, recipe);
            // The native transform-feedback path reads live guest registers.
            if (!key.state.xfb_enabled) {
                item.metal_record.key.assign(reinterpret_cast<const char*>(&key), sizeof(key));
                const std::string_view shaders(reinterpret_cast<const char*>(key.unique_hashes.data()),
                                               sizeof(key.unique_hashes));
                if (!synthetic_budget.Admit(shaders, item.metal_record.key,
                                            recipe.synthetic && !recipe.played)) {
                    item.metal_record.key.clear();
                }
            }
            if ((!item.metal_record.key.empty() || key.state.xfb_enabled) &&
                !recipe.guest_words.empty()) {
                if (const std::optional<Vulkan::GuestPipelineState> guest = Vulkan::GuestPipelineState::FromWords(recipe.guest_words)) {
                    const PortableGraphicsKey portable_key{
                        .unique_hashes = recipe.shader_hashes,
                        .cbuf_sizes = recipe.cbuf_sizes,
                        .texture_pool = recipe.texture_pool,
                        .state = guest->Project(METAL_RECORDING_FEATURES),
                    };
                    item.portable_record.key.assign(reinterpret_cast<const char*>(&portable_key),
                                                    sizeof(portable_key));
                    const std::vector<uint32_t> words = guest->Words();
                    journal_entry[0] = feature_bits;
                    std::copy_n(words.begin(), Vulkan::GuestPipelineState::WordCount,
                                journal_entry.begin() + 1);
                    std::memcpy(journal_entry.data() + 1 + Vulkan::GuestPipelineState::WordCount,
                                &portable_key, sizeof(PortableGraphicsPrefix));
                    have_journal_entry = true;
                }
            }
        }
        if (!item.metal_record.key.empty() || !item.portable_record.key.empty()) {
            if (!item.portable_record.key.empty() && !portable_cache_filename.empty()) {
                item.portable_record.environments = recipe.environments;
                if (keep_export_metadata && have_journal_entry) {
                    imported_entries[item.target_context].push_back(journal_entry);
                }
            }
            if (!item.metal_record.key.empty()) {
                item.metal_record.environments = recipe.environments;
            }
            pending.push_back(std::move(item));
        }
    }
    // Two separate passes so CacheStore's single writer never alternates between
    // vulkan.nxc and metal-imported.nxc (which would re-parse each store per recipe).
    VideoCommon::CacheStore::AppendSession append_session;
    const size_t total_steps = pending.size() * 2;
    size_t completed_steps{};
    for (PendingImport& item : pending) {
        if (stop_loading.stop_requested()) {
            return;
        }
        if (!item.portable_record.key.empty() && !portable_cache_filename.empty()) {
            std::string portable_id;
            VideoCommon::CacheStore::Append(portable_cache_filename,
                                            VideoCommon::CacheStore::VulkanShaderAbi,
                                            item.portable_record, &portable_id, item.target_context,
                                            item.generated);
            if (!item.metal_record.key.empty() && portable_id.size() == PORTABLE_RECORD_ID_BYTES) {
                item.metal_record.key.append(portable_id);
            }
            item.portable_record.environments.clear();
        }
        ++completed_steps;
        if (completed_steps % 64 == 0 || completed_steps == total_steps) {
            callback(LoadCallbackStage::ImportProfile, completed_steps / 2, pending.size());
        }
    }
    std::unordered_set<std::string> seen_metal_records;
    for (PendingImport& item : pending) {
        if (stop_loading.stop_requested()) {
            return;
        }
        if (!item.metal_record.key.empty()) {
            // Deduplicate on the Metal key + environment identities (ignoring portable_id,
            // which varies across Vulkan-only dynamic/topology states that share one Metal PSO).
            const size_t base_key_size =
                item.compute ? sizeof(ComputePipelineCacheKey) : sizeof(GraphicsPipelineCacheKey);
            std::string dedup(item.metal_record.key.data(),
                              std::min(item.metal_record.key.size(), base_key_size));
            for (const VideoCommon::SharedShaderBytes& env : item.metal_record.environments) {
                const std::string env_bytes = env.String();
                const std::array<unsigned char, SHA256::DIGEST_SIZE> digest = Profile::ResourceDigest(env_bytes);
                dedup.append(reinterpret_cast<const char*>(digest.data()), digest.size());
            }
            if (seen_metal_records.insert(std::move(dedup)).second) {
                VideoCommon::CacheStore::Append(store, CACHE_VERSION, item.metal_record);
                ++saved;
                saved_compute += item.compute;
            }
            item.metal_record.environments.clear();
        }
        ++completed_steps;
        if (completed_steps % 64 == 0 || completed_steps == total_steps) {
            callback(LoadCallbackStage::ImportProfile, completed_steps / 2, pending.size());
        }
    }
    if (saved == 0) {
        throw std::runtime_error("No recipes can be used by the Metal renderer");
    }
    for (const auto& [entry_context, entries] : imported_entries) {
        try {
            const std::filesystem::path path = Profile::ImportedRecordingPath(
                Profile::VersionDirectory(base_dir, entry_context));
            VideoCommon::ShaderProfile::Journal::Contents saved_journal = Profile::Journal::Read(path);
            if (saved_journal.incomplete_tail) {
                std::filesystem::resize_file(path, saved_journal.valid_bytes);
            }
            std::unordered_set<JournalEntry, Profile::Journal::EntryHash> known(
                saved_journal.entries.begin(), saved_journal.entries.end());
            std::vector<JournalEntry> added;
            for (const VideoCommon::ShaderProfile::Journal::Entry& entry : entries) {
                if (known.size() < Profile::Journal::MaxEntries && known.insert(entry).second) {
                    added.push_back(entry);
                }
            }
            Profile::Journal::AppendBatch(path, added);
        } catch (const std::exception& error) {
            LOG_WARNING(Render_Metal, "Imported recipes cannot be exported again: {}", error.what());
        }
    }
    if (!imported_entries.empty()) {
        try {
            const JsonValue decoded = Profile::DecodeCompact(
                Profile::Unpack(ReadSmallFile(std::filesystem::u8path(request.file),
                                              Profile::MaxProfileFileBytes)),
                title_id);
            for (const auto& [entry_context, entries] : imported_entries) {
                if (entry_context == game_context || !decoded["versions"].isMember(entry_context)) {
                    continue;
                }
                const JsonValue& numbers = decoded["versions"][entry_context];
                try {
                    if (const JsonValue version = Profile::ImportedVersion(
                            title_id, entry_context, numbers["base"].asString(),
                            numbers["update"].asString());
                        !version.isNull()) {
                        Profile::SaveImportedVersion(base_dir, version);
                    }
                } catch (const std::exception& error) {
                    LOG_WARNING(Render_Metal, "Imported version not named: {}", error.what());
                }
            }
            const JsonValue& shaders = decoded["shaders"];
            std::map<std::string, JsonValue> references;
            std::unordered_set<const void*> seen_programs;
            for (const VideoCommon::ShaderProfile::Recipe& recipe : recipes) {
                for (const VideoCommon::SharedShaderBytes& env : recipe.environments) {
                    if (!env.ProgramIdentity() ||
                        !seen_programs.insert(env.ProgramIdentity()).second) {
                        continue;
                    }
                    const std::string& code = env.ProgramBytes();
                    const std::string prog_key = Profile::ProgramKey(code);
                    if (shaders.isMember(prog_key) && !shaders[prog_key]["references"].empty()) {
                        references.emplace(Profile::ResourceSha256(code),
                                           shaders[prog_key]["references"][int32_t{0}]);
                    }
                }
            }
            for (const auto& [entry_context, entries] : imported_entries) {
                Profile::SeedDiscoveryIndex(
                    Profile::VersionDirectory(base_dir, entry_context) / "export-index.json",
                    references);
            }
        } catch (const std::exception& error) {
            LOG_WARNING(Render_Metal,
                        "Shader locations of the import not kept; export will search the game: {}",
                        error.what());
        }
    }
    request.imported = !stop_loading.stop_requested();
    LOG_INFO(Render_Metal, "NXShader imported {} recipes ({} graphics, {} compute); skipped={} missing_resources={} incompatible_resources={}",
             saved, saved - saved_compute, saved_compute, recipes.size() - saved + report.skipped, report.missing_resources,
             report.incompatible_resources);
} catch (const std::exception& error) {
    if (!stop_loading.stop_requested()) {
        request.error = error.what();
        LOG_ERROR(Render_Metal, "NXShader import failed: {}", error.what());
    }
}

void PipelineCache::LoadDiskResources(uint64_t title_id, std::stop_token stop_loading,
                                      const VideoCore::DiskResourceLoadCallback& callback,
                                      std::string_view content_identity, std::string_view game_path,
                                      std::string_view game_context,
                                      VideoCore::ShaderImportRequest* import) {
    // The player can start the game before the stored pipelines are built (loading screen). The
    // builds not started yet then go to the background warmup.
    shader_notify.ResetBackgroundWarmup();
    if (title_id == 0) {
        return;
    }
    const std::filesystem::path shader_dir = Common::FS::GetYuzuPath(Common::FS::YuzuPath::ShaderDir);
    const std::filesystem::path base_dir = shader_dir / fmt::format("{:016x}", title_id);
    if (!Common::FS::CreateDir(shader_dir) || !Common::FS::CreateDir(base_dir)) {
        LOG_ERROR(Common_Filesystem, "Failed to create the pipeline cache directories");
        if (import) {
            import->error = "Failed to create the pipeline cache directories";
        }
        return;
    }
    portable_cache_filename = base_dir / "vulkan.nxc";
    capture_context = Profile::ValidContext(content_identity) ? std::string(content_identity)
                                                            : std::string{};
    const bool modded = content_identity != game_context;
    recording_enabled = !capture_context.empty() && !modded && videoSettings.record_shader_recipes;
    const std::filesystem::path imported_store = base_dir / "metal-imported.nxc";
    if (import && !import->file.empty()) {
        ImportProfile(imported_store, base_dir, title_id, content_identity, game_path, game_context,
                      stop_loading, callback, *import);
        if (import->import_only) {
            return;
        }
    }
    if (recording_enabled) {
        try {
            guest_recipe_recorder = std::make_unique<Vulkan::GuestPipelineRecorder>(
                Profile::RecordingPath(base_dir, capture_context), serialization_thread);
        } catch (const std::exception& error) {
            Vulkan::GuestPipelineRecorder::MarkFailed(
                Profile::RecordingPath(base_dir, capture_context));
            LOG_WARNING(Render_Metal, "Automatic guest recipe recorder disabled: {}", error.what());
            recording_enabled = false;
        }
    }
    // Return temporary warmup heap pages (SPIR-V/IR/MSL) to the OS once loading finishes,
    // matching Vulkan's PipelineCache::LoadDiskResources without running on live gameplay frames.
    if (workers) {
        // Preload runs before gameplay: all workers, at the default class (Utility would keep
        // most of it on efficiency cores and lengthen loading).
        workers->SetMaxBackgroundWorkers(
            std::max<size_t>(1, std::thread::hardware_concurrency()));
        workers->SetBackgroundPriority(Common::ThreadPriority::Normal);
    }
    SCOPE_EXIT {
        if (workers) {
            workers->SetBackgroundPriority(Common::ThreadPriority::Low);
            workers->SetMaxBackgroundWorkers(live_background_workers);
        }
        Common::PurgeHostHeap();
    };
    // Two caches doing different jobs. The Metal 4 archive makes *recompiling* a
    // pipeline cheap (handed back through the compiler task options), the file
    // below remembers *which* pipelines the title needs, key plus guest
    // bytecode, so we can rebuild them before the game asks.
    device.LoadMetal4Archive(title_id);

    pipeline_cache_filename = base_dir / "metal.bin";

    // Shared with the builds: a cancelled load returns while some of them still run.
    struct LoadState {
        std::mutex cache_mutex;
        std::mutex callback_mutex;
        VideoCore::DiskResourceLoadCallback callback;
        std::chrono::steady_clock::time_point last_callback{};
        size_t total{};
        std::atomic<size_t> built{0};
        std::atomic<bool> has_loaded{false};
        std::atomic<bool> compiling{false};
        VideoCore::CompileDetector detector;
        std::deque<StoredBuild> background_builds;

        // Expects callback_mutex.
        void Report(size_t done) {
            callback(compiling.load(std::memory_order_relaxed) ? VideoCore::LoadCallbackStage::Compile
                                                               : VideoCore::LoadCallbackStage::Build,
                     done, total);
        }

        void ReportBuilt() {
            const size_t done = built.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (!has_loaded.load(std::memory_order_acquire)) {
                return;
            }
            // Non-blocking try_lock + 60 Hz throttle so UI progress notifications never
            // serialize shader builder workers or hold cache_mutex.
            if (std::unique_lock cb_lock{callback_mutex, std::try_to_lock}; cb_lock.owns_lock()) {
                const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
                if (done >= total || now - last_callback >= std::chrono::milliseconds{16}) {
                    last_callback = now;
                    Report(done);
                }
            }
        }
    };
    const std::shared_ptr<LoadState> state = std::make_shared<LoadState>();
    state->callback = callback;

    const auto queue_build = [this, &state](StoredBuild stored) {
        ++state->total;
        workers->QueueWork([this, state, build = std::move(stored)]() mutable {
            if (shader_notify.BackgroundWarmupRequested()) {
                std::scoped_lock lock{state->cache_mutex};
                state->background_builds.push_back(std::move(build));
            } else {
                VideoCore::native_build_time = {};
                const Publish publish = build();
                std::scoped_lock lock{state->cache_mutex};
                state->detector.Add(VideoCore::native_build_time);
                state->compiling.store(state->detector.Compiling(), std::memory_order_relaxed);
                if (publish) {
                    publish();
                }
            }
            state->ReportBuilt();
        });
    };

    std::unordered_set<ComputePipelineCacheKey> seen_preload_compute;
    const auto load_compute = [&](std::istream& file, VideoCommon::FileEnvironment env) {
        ComputePipelineCacheKey key;
        file.read(reinterpret_cast<char*>(&key), sizeof(key));

        if ((env.CbufSizeMask() & VideoCommon::TEXTURE_POOL_SIZE_BIT) == 0) {
            key.texture_table_size = 0;
        }
        if (!seen_preload_compute.insert(key).second) {
            return true;
        }

        queue_build([this, key, env_ = std::move(env)]() mutable -> Publish {
            // Reused per worker thread to avoid 8192-inst ObjectPool churn on every pipeline.
            thread_local ShaderPools pools;
            std::unique_ptr<ComputePipeline> built = CreateComputePipeline(pools, key, env_, false);
            if (!built) {
                return {};
            }
            return [this, key, env_ = std::move(env_), pipeline = std::move(built)]() mutable {
                cbuf_size_dependencies.Observe(key.unique_hash, env_.CbufSizeMask());
                const uint32_t observed_mask = cbuf_size_dependencies.Mask(key.unique_hash);
                Vulkan::CbufSizeDependencies::Normalize(key.cbuf_sizes, observed_mask);
                if ((observed_mask & VideoCommon::TEXTURE_POOL_SIZE_BIT) == 0) {
                    key.texture_table_size = 0;
                }
                const auto [it, inserted] = compute_cache.try_emplace(key, std::move(pipeline));
                if (inserted && it->second && recording_enabled &&
                    !portable_cache_filename.empty() && !capture_context.empty()) {
                    preloaded_compute_envs.emplace(it->second.get(), std::move(env_));
                }
            };
        });
        return true;
    };

    std::unordered_set<GraphicsPipelineCacheKey> seen_preload_graphics;
    const auto load_graphics = [&](std::istream& file,
                                   std::vector<VideoCommon::FileEnvironment> envs) {
        GraphicsPipelineCacheKey key;
        file.read(reinterpret_cast<char*>(&key), sizeof(key));

        // Canonicalize geometry-only fields up front so duplicate topology/point-size twins
        // from earlier caches are skipped before queueing any compilation work.
        if (key.unique_hashes[4] == 0) {
            key.state.topology = 0;
            if (key.state.topology_class != MTL::PrimitiveTopologyClassPoint) {
                key.state.point_size = 0;
            }
        }
        if (!seen_preload_graphics.insert(key).second) {
            return true;
        }

        queue_build([this, key, envs_ = std::move(envs)]() mutable -> Publish {
            // Reused per worker thread to avoid 8192-inst ObjectPool churn on every pipeline.
            thread_local ShaderPools pools;

            // Densely packed and not indexed by stage. GraphicsEnvironments::Span
            // stops at the first null entry so a gap would truncate it. The
            // consumer re-pairs entries with stages by walking unique_hashes in
            // serialization order.
            GraphicsEnvironments environments;
            const size_t num_envs = std::min(envs_.size(), environments.env_ptrs.size());
            for (size_t index = 0; index < num_envs; ++index) {
                environments.env_ptrs[index] = &envs_[index];
            }
            std::unique_ptr<GraphicsPipeline> built = CreateGraphicsPipeline(pools, key, environments, false);
            if (!built) {
                return {};
            }
            return [this, key, envs_ = std::move(envs_), pipeline = std::move(built)]() mutable {
                size_t env_idx = 0;
                for (size_t stage_idx = 0; stage_idx < key.unique_hashes.size(); ++stage_idx) {
                    if (key.unique_hashes[stage_idx] != 0 && env_idx < envs_.size()) {
                        uint32_t mask = envs_[env_idx++].CbufSizeMask();
                        if (stage_idx == 5) {
                            mask |= FragmentDependencies(*pipeline);
                        }
                        cbuf_size_dependencies.Observe(key.unique_hashes[stage_idx], mask);
                    }
                }
                NormalizeGraphicsCbufSizes(key);
                const auto [it, inserted] = graphics_cache.try_emplace(key, std::move(pipeline));
                if (inserted && it->second && recording_enabled &&
                    !portable_cache_filename.empty() && !capture_context.empty()) {
                    preloaded_graphics_envs.emplace(it->second.get(), std::move(envs_));
                }
            };
        });
        return true;
    };

    VideoCommon::LoadPipelines(stop_loading, pipeline_cache_filename, CACHE_VERSION, load_compute,
                               load_graphics);
    if (std::filesystem::exists(imported_store) && !stop_loading.stop_requested()) {
        try {
            std::vector<VideoCommon::CacheStore::Record> records = VideoCommon::CacheStore::Read(imported_store, CACHE_VERSION);
            if (!records.empty()) {
                imported_pipelines = std::make_unique<ImportedPipelines>();
            }
            std::unordered_map<const void*, std::shared_ptr<const std::vector<uint64_t>>>
                decoded_programs;
            const auto shared_program_for =
                [&decoded_programs](const VideoCommon::SharedShaderBytes& bytes)
                -> std::shared_ptr<const std::vector<uint64_t>> {
                const void* const identity = bytes.ProgramIdentity();
                if (identity == nullptr) {
                    return {};
                }
                if (const std::unordered_map<const void*, std::shared_ptr<const std::vector<uint64_t>>>::iterator it = decoded_programs.find(identity); it != decoded_programs.end()) {
                    return it->second;
                }
                const std::string& raw = bytes.ProgramBytes();
                if (raw.empty() || raw.size() % sizeof(uint64_t) != 0) {
                    return {};
                }
                std::shared_ptr<std::vector<uint64_t>> instructions = std::make_shared<std::vector<uint64_t>>(raw.size() / sizeof(uint64_t));
                std::memcpy(instructions->data(), raw.data(), raw.size());
                decoded_programs.emplace(identity, instructions);
                return instructions;
            };
            for (VideoCommon::CacheStore::Record& record : records) {
                if (stop_loading.stop_requested()) {
                    break;
                }
                const size_t min_proof_bytes =
                    record.environments.size() *
                    Profile::CandidateWarmupBudget::BaseProofUnits *
                    Profile::CandidateWarmupBudget::ProofUnitBytes;
                if (imported_pipelines->proof_bytes.load(std::memory_order_relaxed) + min_proof_bytes >
                    Profile::CandidateWarmupBudget::MaxBytes) {
                    break;
                }
                std::vector<std::shared_ptr<const std::vector<uint64_t>>> shared_programs;
                shared_programs.reserve(record.environments.size());
                for (const VideoCommon::SharedShaderBytes& env_bytes : record.environments) {
                    shared_programs.push_back(shared_program_for(env_bytes));
                }
                queue_build([this, record = std::move(record),
                             shared_programs = std::move(shared_programs),
                             min_proof_bytes]() mutable -> Publish {
                    if (imported_pipelines->proof_bytes.load(std::memory_order_relaxed) +
                            min_proof_bytes >
                        Profile::CandidateWarmupBudget::MaxBytes) {
                        return {};
                    }
                    try {
                        thread_local ShaderPools pools;
                        thread_local Profile::ProgramEquivalence programs;
                        if ((record.key.size() == sizeof(ComputePipelineCacheKey) ||
                             record.key.size() ==
                                 sizeof(ComputePipelineCacheKey) + PORTABLE_RECORD_ID_BYTES) &&
                            record.environments.size() == 1) {
                            ComputePipelineCacheKey key{};
                            std::memcpy(&key, record.key.data(), sizeof(key));
                            std::string portable_id;
                            if (record.key.size() ==
                                sizeof(ComputePipelineCacheKey) + PORTABLE_RECORD_ID_BYTES) {
                                portable_id = record.key.substr(sizeof(ComputePipelineCacheKey),
                                                                PORTABLE_RECORD_ID_BYTES);
                            }
                            VideoCommon::FileEnvironment env =
                                DecodeEnvironment(record.environments.front(), std::move(shared_programs[0]));
                            env.BeginReuseProof(false);
                            std::unique_ptr<ComputePipeline> pipeline = CreateComputePipeline(pools, key, env, false);
                            if (pipeline && pipeline->IsValid() && env.HasReusableProgramLayout()) {
                                env.SealReuseProof(programs.CanRebase(env.ProgramStorage(),
                                                                      env.ShaderStage(),
                                                                      env.StartAddress(),
                                                                      env.StartAddress()));
                                const size_t bytes = env.ReuseProofBytes();
                                return [this, key, bytes,
                                        prepared = ImportedPipelines::Compute{
                                            std::move(pipeline), std::move(env),
                                            std::move(portable_id)}]() mutable {
                                    if (imported_pipelines->Retain(bytes)) {
                                        imported_pipelines->compute[ImportedLookupKey(key)].push_back(
                                            std::move(prepared));
                                    }
                                };
                            }
                            return {};
                        }
                        if (record.key.size() != sizeof(GraphicsPipelineCacheKey) &&
                            record.key.size() !=
                                sizeof(GraphicsPipelineCacheKey) + PORTABLE_RECORD_ID_BYTES) {
                            return {};
                        }
                        GraphicsPipelineCacheKey key{};
                        std::memcpy(&key, record.key.data(), sizeof(key));
                        std::string portable_id;
                        if (record.key.size() ==
                            sizeof(GraphicsPipelineCacheKey) + PORTABLE_RECORD_ID_BYTES) {
                            portable_id = record.key.substr(sizeof(GraphicsPipelineCacheKey),
                                                            PORTABLE_RECORD_ID_BYTES);
                        }
                        const std::ptrdiff_t stages = std::ranges::count_if(key.unique_hashes, [](uint64_t hash) { return hash != 0; });
                        if (static_cast<size_t>(stages) != record.environments.size() ||
                            !key.unique_hashes[1] || key.state.xfb_enabled) {
                            return {};
                        }
                        GraphicsEnvironments environments;
                        std::vector<VideoCommon::FileEnvironment> files;
                        files.reserve(record.environments.size());
                        bool is_hle = key.hle_replacements != 0;
                        for (size_t index = 0; index < record.environments.size(); ++index) {
                            files.push_back(DecodeEnvironment(record.environments[index],
                                                   std::move(shared_programs[index])));
                            is_hle = is_hle || files.back().HasHLEMacroState();
                        }
                        for (size_t index = 0; index < files.size(); ++index) {
                            files[index].BeginReuseProof(is_hle);
                            environments.env_ptrs[index] = &files[index];
                        }
                        std::unique_ptr<GraphicsPipeline> pipeline = CreateGraphicsPipeline(pools, key, environments, false);
                        if (!pipeline || !pipeline->IsValid()) {
                            return {};
                        }
                        size_t bytes{};
                        for (VideoCommon::FileEnvironment& env : files) {
                            if (!env.HasReusableProgramLayout()) {
                                return {};
                            }
                            env.SealReuseProof(programs.CanRebase(env.ProgramStorage(),
                                                                  env.ShaderStage(),
                                                                  env.StartAddress(),
                                                                  env.StartAddress()));
                            bytes += env.ReuseProofBytes();
                        }
                        const uint32_t dependencies = FragmentDependencies(*pipeline);
                        return [this, key, bytes,
                                prepared = ImportedPipelines::Graphics{
                                    .pipeline = std::move(pipeline),
                                    .environments = std::move(files),
                                    .portable_record_id = std::move(portable_id),
                                    .guest_depth_d24 = key.state.guest_depth_d24,
                                    .d24_frag_depth_equal = key.state.d24_frag_depth_equal,
                                    .depth_equal_readonly = key.state.depth_equal_readonly,
                                    .needs_frag_depth = (dependencies & FRAG_STORES_DEPTH_BIT) != 0,
                                    .needs_storage_image_write =
                                        (dependencies & FRAG_STORAGE_IMAGE_WRITE_BIT) != 0,
                                }]() mutable {
                            if (imported_pipelines->Retain(bytes)) {
                                imported_pipelines->graphics[ImportedLookupKey(key)].push_back(
                                    std::move(prepared));
                            }
                        };
                    } catch (const std::exception& error) {
                        LOG_DEBUG(Render_Metal, "Could not prepare an imported NXShader recipe: {}", error.what());
                    }
                    return {};
                });
            }
        } catch (const std::exception& error) {
            LOG_WARNING(Render_Metal, "Could not load imported NXShader recipes: {}", error.what());
        }
    }
    LOG_INFO(Render_Metal, "Preloading {} pipelines from the shader cache", state->total);
    const std::chrono::steady_clock::time_point preload_started = std::chrono::steady_clock::now();
    {
        std::scoped_lock cb_lock{state->callback_mutex};
        state->last_callback = preload_started;
        state->Report(0);
        state->has_loaded.store(true, std::memory_order_release);
    }

    workers->WaitForRequests(stop_loading);
    {
        std::scoped_lock cb_lock{state->callback_mutex};
        state->has_loaded.store(false, std::memory_order_release);
        state->Report(state->built.load(std::memory_order_acquire));
    }

    // The only way to tell a warm boot that reused compiled code from one that
    // quietly recompiled the lot.
    const std::chrono::milliseconds::rep elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - preload_started)
                             .count();
    // A cancelled load may still have builds running.
    std::scoped_lock lock{state->cache_mutex};
    LOG_INFO(Render_Metal, "{} {} pipelines in {} ms",
             state->detector.Compiling() ? "Compiled" : "Preloaded",
             state->total - state->background_builds.size(), elapsed);
    if (imported_pipelines) {
        LOG_INFO(Render_Metal, "Prepared {} NXShader pipelines for validation against live draws",
                 imported_pipelines->prepared);
    }
    if (!state->background_builds.empty() && !stop_loading.stop_requested()) {
        LOG_INFO(Render_Metal, "Game started from the loading screen, {} pipelines left to the background",
                 state->background_builds.size());
        StartBackgroundWarmup(std::move(state->background_builds));
    }
}

bool PipelineCache::CanSkipCurrentDraw() const noexcept {
    if (wait_for_current_draw || !use_asynchronous_shaders || ir_draw == nullptr) {
        return false;
    }
    // A transform feedback draw fills a buffer the next draws read as vertices. Skipping it
    // leaves whatever an earlier capture put there, so those draws come out as spikes.
    if (ir_draw->transform_feedback->enable != 0) {
        return false;
    }
    // The same goes for a draw writing buffers from its vertex or geometry shader.
    if (geometry_stages_write_memory) {
        return false;
    }
    // All other draws are queued asynchronously first; RasterizerMetal::DrawImpl decides
    // whether to skip the draw or call WaitForCurrentGraphicsPipeline() based on whether
    // the bound render targets are continuous/scene targets vs one-shot bakes.
    return true;
}

void PipelineCache::SerializeGraphicsPipeline(const GraphicsPipelineCacheKey& key,
                                              GraphicsEnvironments& environments,
                                              std::string portable_key,
                                              std::shared_ptr<std::string> portable_id) {
    const bool write_metal = !pipeline_cache_filename.empty() && !key.state.xfb_enabled;
    const bool write_portable = recording_enabled && portable_key.size() == sizeof(PortableGraphicsKey) &&
                                !portable_cache_filename.empty() && !capture_context.empty();
    if (!write_metal && !write_portable) {
        return;
    }
    if (write_portable) {
        PortableGraphicsPrefix prefix{
            .unique_hashes = key.unique_hashes,
            .cbuf_sizes = key.cbuf_sizes,
            .texture_pool = key.texture_pool,
        };
        std::memcpy(portable_key.data(), &prefix, sizeof(prefix));
    }
    for (VideoCommon::GraphicsEnvironment& env : environments.envs) {
        env.ReleaseSnapshot();
    }
    serialization_thread.QueueWork([this, key, envs = std::move(environments.envs),
                                    portable_key = std::move(portable_key),
                                    portable_id = std::move(portable_id), write_metal,
                                    write_portable, portable_path = portable_cache_filename,
                                    context = capture_context]() mutable {
        boost::container::static_vector<const VideoCommon::GenericEnvironment*, 5> env_ptrs;
        for (size_t index = 0; index < envs.size(); ++index) {
            if (key.unique_hashes[index] != 0) {
                env_ptrs.push_back(&envs[index]);
            }
        }
        if (write_metal) {
            VideoCommon::SerializePipeline(key, env_ptrs, pipeline_cache_filename, CACHE_VERSION);
            MaybeFlushMetal4Archive(/*graphics_added=*/true, /*compute_added=*/false);
        }
        if (write_portable &&
            std::ranges::all_of(env_ptrs, &VideoCommon::GenericEnvironment::CanBeSerialized)) {
            VideoCommon::CacheStore::Record record;
            record.key = std::move(portable_key);
            for (const VideoCommon::GenericEnvironment* env : env_ptrs) {
                std::ostringstream bytes(std::ios::binary);
                env->Serialize(bytes);
                record.environments.push_back(bytes.str());
            }
            try {
                VideoCommon::CacheStore::Append(portable_path,
                                                VideoCommon::CacheStore::VulkanShaderAbi, record,
                                                portable_id.get(), context);
            } catch (const std::exception& error) {
                LOG_ERROR(Common_Filesystem, "Cannot append local shader cache: {}", error.what());
            }
        }
    });
}

void PipelineCache::NormalizeGraphicsCbufSizes(GraphicsPipelineCacheKey& key) const {
    for (size_t stage = 0; stage < key.cbuf_sizes.size(); ++stage) {
        const uint32_t mask = cbuf_size_dependencies.Mask(key.unique_hashes[stage + 1]) |
                         (stage == 0 ? cbuf_size_dependencies.Mask(key.unique_hashes[0]) : 0);
        Vulkan::CbufSizeDependencies::Normalize(key.cbuf_sizes[stage], mask);
    }
    if (std::ranges::none_of(key.unique_hashes, [this](uint64_t hash) {
            return (cbuf_size_dependencies.Mask(hash) & VideoCommon::TEXTURE_POOL_SIZE_BIT) != 0;
        })) {
        key.texture_pool = {};
    }
    if (key.unique_hashes[4] == 0) {
        key.state.topology = 0;
        if (key.state.topology_class != MTL::PrimitiveTopologyClassPoint) {
            key.state.point_size = 0;
        }
    }
    if (cbuf_size_dependencies.IsKnown(key.unique_hashes[5])) {
        const uint32_t frag_mask = cbuf_size_dependencies.Mask(key.unique_hashes[5]);
        if ((frag_mask & FRAG_STORES_DEPTH_BIT) == 0) {
            key.state.guest_depth_d24 = false;
            key.state.d24_frag_depth_equal = false;
        }
        if ((frag_mask & FRAG_STORAGE_IMAGE_WRITE_BIT) == 0) {
            key.state.depth_equal_readonly = false;
        }
    }
}

void PipelineCache::ObserveGraphicsEnvironments(const GraphicsPipelineCacheKey& key,
                                                const GraphicsEnvironments& environments,
                                                const GraphicsPipeline* pipeline) {
    for (size_t index = 0; index < key.unique_hashes.size(); ++index) {
        if (key.unique_hashes[index] != 0) {
            uint32_t mask = environments.envs[index].CbufSizeMask();
            if (index == 5 && pipeline != nullptr) {
                mask |= FragmentDependencies(*pipeline);
            }
            cbuf_size_dependencies.Observe(key.unique_hashes[index], mask);
        }
    }
}

bool PipelineCache::HasUnknownDependencies(const GraphicsPipelineCacheKey& key) const {
    return std::ranges::any_of(
        key.unique_hashes, [this](uint64_t hash) { return !cbuf_size_dependencies.IsKnown(hash); });
}

GraphicsPipelineCacheKey PipelineCache::WithoutUnknownDependencies(GraphicsPipelineCacheKey key) {
    for (std::array<uint32_t, 18>& sizes : key.cbuf_sizes) {
        sizes.fill(0);
    }
    key.texture_pool = {};
    if (key.unique_hashes[4] == 0) {
        key.state.topology = 0;
        if (key.state.topology_class != MTL::PrimitiveTopologyClassPoint) {
            key.state.point_size = 0;
        }
    }
    key.state.guest_depth_d24 = false;
    key.state.d24_frag_depth_equal = false;
    key.state.depth_equal_readonly = false;
    return key;
}

void PipelineCache::FinishPendingGraphics(GraphicsPipelineCacheKey key) {
    const std::unordered_map<GraphicsPipelineCacheKey, std::shared_ptr<PendingGraphicsPipeline>>::iterator it = pending_graphics.find(key);
    if (it == pending_graphics.end()) {
        return;
    }
    std::shared_ptr<PendingGraphicsPipeline> job = std::move(it->second);
    pending_graphics.erase(it);
    if (const std::unordered_map<GraphicsPipelineCacheKey, std::shared_ptr<PendingGraphicsPipeline>>::iterator uit = pending_unknown_sizes.find(WithoutUnknownDependencies(key));
        uit != pending_unknown_sizes.end() && uit->second == job) {
        pending_unknown_sizes.erase(uit);
    }
    if (job->pipeline) {
        ObserveGraphicsEnvironments(key, job->environments, job->pipeline.get());
    }
    GraphicsPipelineCacheKey normalized = key;
    NormalizeGraphicsCbufSizes(normalized);
    std::unique_ptr<GraphicsPipeline>& entry = graphics_cache[normalized];
    if (!entry) {
        entry = std::move(job->pipeline);
        if (entry) {
            std::shared_ptr<std::string> portable_id;
            if (recording_enabled && job->portable_key.size() == sizeof(PortableGraphicsKey)) {
                portable_id = std::make_shared<std::string>();
                entry->SetPortableRecordId(portable_id);
            }
            SerializeGraphicsPipeline(normalized, job->environments, std::move(job->portable_key),
                                      std::move(portable_id));
        }
    }
}

void PipelineCache::DrainCompletedGraphicsPipelines() {
    if (!has_completed_graphics.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<GraphicsPipelineCacheKey> finished;
    {
        std::scoped_lock lock{completed_graphics_mutex};
        finished.swap(completed_graphics);
        has_completed_graphics.store(false, std::memory_order_release);
    }
    for (const GraphicsPipelineCacheKey& key : finished) {
        FinishPendingGraphics(key);
    }
}

bool PipelineCache::QueueGraphicsPipeline(const GraphicsPipelineCacheKey& key,
                                          std::string portable_key) {
    constexpr size_t MAX_PENDING_GRAPHICS = 512;
    if (pending_graphics.size() >= MAX_PENDING_GRAPHICS || maxwell3d == nullptr ||
        gpu_memory == nullptr) {
        return false;
    }
    uint32_t stage_mask{};
    for (size_t index = 0; index < key.unique_hashes.size(); ++index) {
        if (key.unique_hashes[index] != 0) {
            stage_mask |= 1u << (index == 0 ? 0 : index - 1);
        }
    }
    std::shared_ptr<const VideoCommon::GraphicsEnvironment::Snapshot> snapshot = VideoCommon::GraphicsEnvironment::CaptureSnapshot(
        *maxwell3d, *gpu_memory, *ir_draw, stage_mask, snapshot_cache);
    if (!snapshot) {
        return false;
    }
    std::shared_ptr<PendingGraphicsPipeline> job = std::make_shared<PendingGraphicsPipeline>();
    job->key = key;
    job->portable_key = std::move(portable_key);
    GetGraphicsEnvironments(job->environments, key.unique_hashes);
    for (size_t index = 0; index < key.unique_hashes.size(); ++index) {
        if (key.unique_hashes[index] != 0) {
            job->environments.envs[index].SetSnapshot(snapshot);
        }
    }
    if (HasUnknownDependencies(key)) {
        pending_unknown_sizes.try_emplace(WithoutUnknownDependencies(key), job);
    }
    pending_graphics.emplace(key, job);
    shader_notify.MarkShaderBuilding();
    workers->QueueWork([this, key, job]() mutable {
        // Published before the claim, so a draw that finds the job claimed can boost this
        // worker while it waits for it.
        job->builder.store(pthread_self(), std::memory_order_relaxed);
        if (job->claimed.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        thread_local ShaderPools pools;
        job->pipeline = CreateGraphicsPipeline(pools, key, job->environments, false);
        for (VideoCommon::GraphicsEnvironment& env : job->environments.envs) {
            env.ReleaseSnapshot();
        }
        {
            std::scoped_lock lock{job->mutex};
            job->done = true;
        }
        job->cv.notify_all();
        {
            std::scoped_lock lock{completed_graphics_mutex};
            completed_graphics.push_back(key);
            has_completed_graphics.store(true, std::memory_order_release);
        }
        shader_notify.MarkShaderComplete();
    });
    return true;
}

GraphicsPipeline* PipelineCache::WaitForCurrentGraphicsPipeline() {
    if (!skipped_unfinished) {
        return nullptr;
    }
    skipped_unfinished = false;
    wait_for_current_draw = true;
    SCOPE_EXIT {
        wait_for_current_draw = false;
    };
    return CurrentGraphicsPipeline();
}

bool PipelineCache::CanReuseLastLookup(
    Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology,
    uint32_t hle_replacements) const noexcept {
    const Tegra::Engines::Maxwell3D::DirtyState& dirty = maxwell3d->dirty;
    // The Shaders flag tells every other program of this channel, and fast_lookup_engine
    // detects channel switches.
    return !dirty.pipeline_key_changed && !dirty.flags[VideoCommon::Dirty::Shaders] &&
           !shader_infos_stale.load(std::memory_order_relaxed) &&
           fast_lookup_pipeline != nullptr && fast_lookup_pipeline == current_graphics_pipeline &&
           looked_up_generation == graphics_state_generation && fast_lookup_engine == maxwell3d &&
           fast_lookup_topology == topology &&
           fast_lookup_hle_replacements == hle_replacements &&
           fast_lookup_revision == cbuf_size_dependencies.Revision();
}

bool PipelineCache::TryImportedGraphics(const GraphicsPipelineCacheKey& key) {
    if (!imported_pipelines || imported_pipelines->graphics.empty()) {
        return false;
    }
    GraphicsPipelineCacheKey lookup = key;
    lookup.state = graphics_state;
    const std::unordered_map<GraphicsPipelineCacheKey, std::vector<ImportedPipelines::Graphics>>::iterator found = imported_pipelines->graphics.find(ImportedLookupKey(lookup));
    if (found == imported_pipelines->graphics.end()) {
        return false;
    }
    GraphicsEnvironments live;
    GetGraphicsEnvironments(live, key.unique_hashes);
    for (std::vector<ImportedPipelines::Graphics>::iterator cand_it = found->second.begin(); cand_it != found->second.end(); ++cand_it) {
        ImportedPipelines::Graphics& candidate = *cand_it;
        if (candidate.needs_frag_depth &&
            (candidate.guest_depth_d24 != graphics_state.guest_depth_d24 ||
             candidate.d24_frag_depth_equal != graphics_state.d24_frag_depth_equal)) {
            continue;
        }
        if (candidate.needs_storage_image_write &&
            candidate.depth_equal_readonly != graphics_state.depth_equal_readonly) {
            continue;
        }
        size_t index{};
        bool matches = true;
        try {
            for (size_t slot = 0; slot < key.unique_hashes.size(); ++slot) {
                if (!key.unique_hashes[slot]) {
                    continue;
                }
                const VideoCommon::FileEnvironment& source = candidate.environments.at(index++);
                VideoCommon::GraphicsEnvironment& target = live.envs[slot];
                target.SetQueryRecording(false);
                if (!source.HasReusableProgramLayout() ||
                    !imported_pipelines->programs.MatchDigest(
                        source.ProgramDigest(), source.ProgramBytes(), target.CachedProgram()) ||
                    !source.ReuseProof().Matches(target,
                                                 source.StartAddress() != target.StartAddress() &&
                                                     source.ReusableAt(target.StartAddress()))) {
                    matches = false;
                    break;
                }
            }
            matches = matches && index == candidate.environments.size();
        } catch (const std::exception&) {
            matches = false;
        }
        if (!matches) {
            continue;
        }
        size_t env_idx{};
        for (size_t slot = 0; slot < key.unique_hashes.size(); ++slot) {
            if (key.unique_hashes[slot] != 0) {
                uint32_t mask = candidate.environments[env_idx++].CbufSizeMask();
                if (slot == 5) {
                    if (candidate.needs_frag_depth) {
                        mask |= FRAG_STORES_DEPTH_BIT;
                    }
                    if (candidate.needs_storage_image_write) {
                        mask |= FRAG_STORAGE_IMAGE_WRITE_BIT;
                    }
                }
                cbuf_size_dependencies.Observe(key.unique_hashes[slot], mask);
            }
        }
        NormalizeGraphicsCbufSizes(graphics_key);
        if (candidate.portable_record_id.size() == PORTABLE_RECORD_ID_BYTES) {
            candidate.pipeline->SetPortableRecordId(
                std::make_shared<std::string>(candidate.portable_record_id));
        }
        graphics_cache.try_emplace(graphics_key, std::move(candidate.pipeline));
        AssociatePortableRecord(candidate.portable_record_id);
        found->second.erase(cand_it);
        if (found->second.empty()) {
            imported_pipelines->graphics.erase(found);
        }
        LOG_DEBUG(Render_Metal, "Reused imported NXShader graphics pipeline {:016x}",
                  graphics_key.Hash());
        return true;
    }
    return false;
}

ComputePipeline* PipelineCache::TryImportedCompute(const VideoCommon::IR::ComputeCommand& qmd,
                                                   const ComputePipelineCacheKey& key,
                                                   const VideoCommon::ShaderInfo& shader) {
    if (!imported_pipelines || imported_pipelines->compute.empty()) {
        return nullptr;
    }
    const std::unordered_map<ComputePipelineCacheKey, std::vector<ImportedPipelines::Compute>>::iterator found = imported_pipelines->compute.find(ImportedLookupKey(key));
    if (found == imported_pipelines->compute.end()) {
        return nullptr;
    }
    VideoCommon::ComputeEnvironment live{qmd, *gpu_memory, qmd.program_base, qmd.program_start};
    live.SetCachedCode(shader.code, shader.size_bytes);
    live.SetQueryRecording(false);
    for (std::vector<ImportedPipelines::Compute>::iterator cand_it = found->second.begin(); cand_it != found->second.end(); ++cand_it) {
        ImportedPipelines::Compute& candidate = *cand_it;
        bool matches{};
        try {
            const VideoCommon::FileEnvironment& source = candidate.environment;
            matches =
                source.HasReusableProgramLayout() &&
                imported_pipelines->programs.MatchDigest(source.ProgramDigest(),
                                                         source.ProgramBytes(),
                                                         live.CachedProgram()) &&
                source.ReuseProof().Matches(live, source.StartAddress() != live.StartAddress() &&
                                                      source.ReusableAt(live.StartAddress()));
        } catch (const std::exception&) {
            matches = false;
        }
        if (!matches) {
            continue;
        }
        cbuf_size_dependencies.Observe(key.unique_hash, candidate.environment.CbufSizeMask());
        ComputePipelineCacheKey normalized = key;
        const uint32_t observed_mask = cbuf_size_dependencies.Mask(key.unique_hash);
        Vulkan::CbufSizeDependencies::Normalize(normalized.cbuf_sizes, observed_mask);
        if ((observed_mask & VideoCommon::TEXTURE_POOL_SIZE_BIT) == 0) {
            normalized.texture_table_size = 0;
        }
        const std::unordered_map<ComputePipelineCacheKey, std::unique_ptr<ComputePipeline>>::iterator it = compute_cache.try_emplace(normalized, std::move(candidate.pipeline)).first;
        AssociatePortableRecord(candidate.portable_record_id);
        found->second.erase(cand_it);
        if (found->second.empty()) {
            imported_pipelines->compute.erase(found);
        }
        LOG_DEBUG(Render_Metal, "Reused imported NXShader compute pipeline {:016x}",
                  normalized.Hash());
        return it->second.get();
    }
    return nullptr;
}

GraphicsPipeline* PipelineCache::CurrentGraphicsPipeline(CanSkipDrawFn can_skip_fn,
                                                         void* can_skip_ctx) {
    skipped_unfinished = false;
    PublishBackgroundBuilds();
    DrainCompletedGraphicsPipelines();

    // Without this a pipeline built outside a macro draw is reused inside one, where the base
    // vertex it reads from the constant buffer was never written, and the reverse.
    uint32_t hle_replacements = 0;
    if (maxwell3d->engine_state == Tegra::Engines::Maxwell3D::EngineHint::OnHLEMacro) {
        for (const auto& [address, type] : maxwell3d->replace_table) {
            hle_replacements |= 1u << static_cast<uint32_t>(type);
        }
    }

    const auto observe_recipe = [&](GraphicsPipeline* pipeline) {
        if (!guest_recipe_recorder) {
            return;
        }
        Vulkan::FixedPipelineState recorded_state{};
        const bool recorded = guest_recipe_recorder->ObservePrefix(
            *maxwell3d,
            [&](std::array<uint32_t, 104>& out) {
                const PortableGraphicsPrefix prefix{
                    .unique_hashes = graphics_key.unique_hashes,
                    .cbuf_sizes = graphics_key.cbuf_sizes,
                    .texture_pool = graphics_key.texture_pool,
                };
                static_assert(sizeof(prefix) == sizeof(out));
                std::memcpy(out.data(), &prefix, sizeof(out));
            },
            METAL_RECORDING_FEATURES, pipeline != nullptr ? pipeline->RecipePrefixPtr() : nullptr,
            &recorded_state);
        if (recorded && pipeline != nullptr) {
            PortableGraphicsKey portable_key{
                .unique_hashes = graphics_key.unique_hashes,
                .cbuf_sizes = graphics_key.cbuf_sizes,
                .texture_pool = graphics_key.texture_pool,
                .state = recorded_state,
            };
            if (const std::shared_ptr<std::string>& source_id = pipeline->PortableRecordId()) {
                AliasPortableRecord(source_id,
                                    std::string(reinterpret_cast<const char*>(&portable_key),
                                                sizeof(portable_key)));
            } else if (recording_enabled && !portable_cache_filename.empty() &&
                       !capture_context.empty()) {
                if (std::unordered_map<const GraphicsPipeline*, std::vector<VideoCommon::FileEnvironment>>::node_type node = preloaded_graphics_envs.extract(pipeline); !node.empty()) {
                    std::shared_ptr<std::string> portable_id = std::make_shared<std::string>();
                    pipeline->SetPortableRecordId(portable_id);
                    serialization_thread.QueueWork(
                        [portable_key, envs = std::move(node.mapped()),
                         portable_path = portable_cache_filename, context = capture_context,
                         portable_id = std::move(portable_id)]() mutable {
                            VideoCommon::CacheStore::Record record;
                            record.key.assign(reinterpret_cast<const char*>(&portable_key),
                                              sizeof(portable_key));
                            record.environments.reserve(envs.size());
                            for (const VideoCommon::FileEnvironment& env : envs) {
                                std::ostringstream bytes(std::ios::binary);
                                env.Serialize(bytes);
                                record.environments.push_back(bytes.str());
                            }
                            try {
                                VideoCommon::CacheStore::Append(
                                    portable_path, VideoCommon::CacheStore::VulkanShaderAbi, record,
                                    portable_id.get(), context);
                            } catch (const std::exception& error) {
                                LOG_ERROR(Common_Filesystem, "Cannot append local shader cache: {}",
                                          error.what());
                            }
                        });
                }
            }
        }
    };

    const Tegra::Engines::PrimitiveTopology topology =
        static_cast<Tegra::Engines::PrimitiveTopology>(ir_draw->command.args.topology);
    if (CanReuseLastLookup(topology, hle_replacements)) {
        observe_recipe(current_graphics_pipeline);
        return BuiltPipeline(current_graphics_pipeline, can_skip_fn, can_skip_ctx);
    }
    fast_lookup_pipeline = nullptr;
    maxwell3d->dirty.pipeline_key_changed = false;

    const auto finish_lookup = [&](GraphicsPipeline* pipeline) -> GraphicsPipeline* {
        if (pipeline != nullptr && pipeline == current_graphics_pipeline) {
            fast_lookup_pipeline = pipeline;
            fast_lookup_engine = maxwell3d;
            fast_lookup_topology = topology;
            fast_lookup_hle_replacements = hle_replacements;
            fast_lookup_revision = cbuf_size_dependencies.Revision();
        }
        return pipeline;
    };

    // RefreshStages can also replace invalidated shader code at unchanged addresses.
    const std::array<uint64_t, 6> previous_hashes = graphics_key.unique_hashes;
    if (!RefreshStages(graphics_key.unique_hashes)) {
        current_graphics_pipeline = nullptr;
        looked_up_generation = 0;
        return nullptr;
    }
    const std::array<std::array<uint32_t, 18>, 5> prev_cbuf_sizes = graphics_key.cbuf_sizes;
    const std::array<uint32_t, 2> prev_texture_pool = graphics_key.texture_pool;
    graphics_cbuf_size_state.Refresh(
        graphics_key.cbuf_sizes, graphics_key.unique_hashes, cbuf_size_dependencies,
        [&](size_t stage, size_t bank) {
            const Tegra::Engines::ConstBufferInfo& buffer = maxwell3d->state.shader_stages[stage].const_buffers[bank];
            return buffer.enabled ? static_cast<uint32_t>(buffer.size) : 0u;
        });
    graphics_key.texture_pool = {};
    if ((graphics_cbuf_size_state.ExtraMask() & VideoCommon::TEXTURE_POOL_SIZE_BIT) != 0) {
        const Shader::TexturePoolInfo pool = VideoCommon::GraphicsTexturePoolInfo(*ir_draw->resource_tables);
        graphics_key.texture_pool = {pool.num_textures,
                                     pool.linked_samplers ? 0U : pool.num_samplers};
    }
    if (previous_hashes == graphics_key.unique_hashes &&
        looked_up_generation == graphics_state_generation &&
        hle_replacements == graphics_key.hle_replacements &&
        prev_cbuf_sizes == graphics_key.cbuf_sizes &&
        prev_texture_pool == graphics_key.texture_pool && last_graphics_entry != nullptr) {
        // Same key as the last lookup: same pipeline, which may have finished building since.
        const std::unique_ptr<GraphicsPipeline>& entry =
            *static_cast<const std::unique_ptr<GraphicsPipeline>*>(last_graphics_entry);
        current_graphics_pipeline = entry && entry->IsValid() ? entry.get() : nullptr;
        observe_recipe(current_graphics_pipeline);
        return finish_lookup(BuiltPipeline(current_graphics_pipeline, can_skip_fn, can_skip_ctx));
    }
    looked_up_generation = graphics_state_generation;
    graphics_key.state = graphics_state;
    graphics_key.hle_replacements = hle_replacements;
    NormalizeGraphicsCbufSizes(graphics_key);

    std::vector<GraphicsTransition>* transitions = nullptr;
    std::unique_ptr<GraphicsPipeline>* cached = nullptr;
    if (last_graphics_entry != nullptr) {
        transitions = &graphics_transitions[last_graphics_entry];
        for (const GraphicsTransition& transition : *transitions) {
            if (*transition.key == graphics_key) {
                cached = transition.pipeline;
                break;
            }
        }
    }
    if (cached != nullptr) {
        last_graphics_entry = cached;
        current_graphics_pipeline = *cached && (*cached)->IsValid() ? cached->get() : nullptr;
        observe_recipe(current_graphics_pipeline);
        return finish_lookup(BuiltPipeline(current_graphics_pipeline, can_skip_fn, can_skip_ctx));
    }

    const auto record_transition = [&](const GraphicsPipelineCacheKey* key_ptr,
                                       std::unique_ptr<GraphicsPipeline>* pipe_ptr) {
        if (transitions != nullptr) {
            constexpr size_t MAX_TRANSITIONS = 8;
            if (transitions->size() >= MAX_TRANSITIONS) {
                transitions->erase(transitions->begin());
            }
            transitions->push_back({key_ptr, pipe_ptr});
        }
        last_graphics_entry = pipe_ptr;
    };

    std::unordered_map<GraphicsPipelineCacheKey, std::unique_ptr<GraphicsPipeline>>::iterator cached_entry = graphics_cache.find(graphics_key);
    if (cached_entry == graphics_cache.end() && TryImportedGraphics(graphics_key)) {
        cached_entry = graphics_cache.find(graphics_key);
    }
    if (const std::unordered_map<GraphicsPipelineCacheKey, std::unique_ptr<GraphicsPipeline>>::iterator it = cached_entry; it != graphics_cache.end()) {
        record_transition(&it->first, &it->second);
        current_graphics_pipeline =
            it->second && it->second->IsValid() ? it->second.get() : nullptr;
        observe_recipe(current_graphics_pipeline);
        return finish_lookup(BuiltPipeline(current_graphics_pipeline, can_skip_fn, can_skip_ctx));
    }

    // Evaluate skip eligibility once on a cache miss, BEFORE queueing any worker job,
    // so non-skippable draws never race a background worker into a blocking PSO wait.
    const auto can_skip_now = [&]() -> bool {
        return CanSkipCurrentDraw() && (!can_skip_fn || can_skip_fn(can_skip_ctx));
    };

    const auto handle_pending = [&](const GraphicsPipelineCacheKey& pending_key,
                                    const std::shared_ptr<PendingGraphicsPipeline>& job,
                                    bool exact_match) -> GraphicsPipeline* {
        if (can_skip_now()) {
            skipped_unfinished = true;
            last_graphics_entry = nullptr;
            current_graphics_pipeline = nullptr;
            return nullptr;
        }
        if (!job->claimed.exchange(true, std::memory_order_acq_rel)) {
            job->pipeline = CreateGraphicsPipeline(main_pools, pending_key, job->environments,
                                                   /*build_in_parallel=*/true);
            for (VideoCommon::GraphicsEnvironment& env : job->environments.envs) {
                env.ReleaseSnapshot();
            }
            {
                std::scoped_lock lock{job->mutex};
                job->done = true;
            }
            job->cv.notify_all();
            shader_notify.MarkShaderComplete();
        } else {
            // A background worker claimed it first: it runs at Utility QoS, which a draw that
            // cannot be skipped must not wait behind. Check job->done first so a completed
            // worker is not boosted unnecessarily while running a later background task.
            std::unique_lock lock{job->mutex};
            if (!job->done) {
                const ScopedQosBoost boost{job->builder.load(std::memory_order_relaxed)};
                job->cv.wait(lock, [&job] { return job->done; });
            }
        }
        FinishPendingGraphics(pending_key);
        GraphicsPipelineCacheKey normalized = graphics_key;
        NormalizeGraphicsCbufSizes(normalized);
        if (const std::unordered_map<GraphicsPipelineCacheKey, std::unique_ptr<GraphicsPipeline>>::iterator it = graphics_cache.find(normalized); it != graphics_cache.end()) {
            graphics_key = normalized;
            record_transition(&it->first, &it->second);
            current_graphics_pipeline =
                it->second && it->second->IsValid() ? it->second.get() : nullptr;
            if (current_graphics_pipeline != nullptr) {
                current_graphics_pipeline->MarkRequiredForDraw();
            }
            observe_recipe(current_graphics_pipeline);
            return finish_lookup(current_graphics_pipeline);
        }
        if (exact_match) {
            last_graphics_entry = nullptr;
            current_graphics_pipeline = nullptr;
        }
        return nullptr;
    };

    if (const std::unordered_map<GraphicsPipelineCacheKey, std::shared_ptr<PendingGraphicsPipeline>>::iterator pit = pending_graphics.find(graphics_key); pit != pending_graphics.end()) {
        return handle_pending(pit->first, pit->second, /*exact_match=*/true);
    }

    if (!pending_unknown_sizes.empty()) {
        if (const std::unordered_map<GraphicsPipelineCacheKey, std::shared_ptr<PendingGraphicsPipeline>>::iterator uit = pending_unknown_sizes.find(WithoutUnknownDependencies(graphics_key));
            uit != pending_unknown_sizes.end()) {
            GraphicsPipelineCacheKey candidate = uit->second->key;
            NormalizeGraphicsCbufSizes(candidate);
            if (HasUnknownDependencies(graphics_key) || candidate == graphics_key) {
                if (GraphicsPipeline* resolved =
                        handle_pending(uit->second->key, uit->second, /*exact_match=*/false)) {
                    return resolved;
                }
                if (skipped_unfinished) {
                    return nullptr;
                }
            }
        }
    }

    if (!graphics_key.state.xfb_enabled && can_skip_now() &&
        QueueGraphicsPipeline(graphics_key, CapturePortableGraphicsKey(graphics_key, topology))) {
        observe_recipe(nullptr);
        skipped_unfinished = true;
        last_graphics_entry = nullptr;
        current_graphics_pipeline = nullptr;
        return nullptr;
    }

    std::string portable_key = CapturePortableGraphicsKey(graphics_key, topology);
    GraphicsEnvironments environments;
    GetGraphicsEnvironments(environments, graphics_key.unique_hashes);
    std::unique_ptr<GraphicsPipeline> built = CreateGraphicsPipeline(main_pools, graphics_key, environments);
    if (built) {
        built->MarkRequiredForDraw();
        ObserveGraphicsEnvironments(graphics_key, environments, built.get());
    }
    GraphicsPipelineCacheKey normalized = graphics_key;
    NormalizeGraphicsCbufSizes(normalized);
    graphics_key = normalized;
    const auto [pair, is_new] = graphics_cache.try_emplace(normalized);
    std::unique_ptr<GraphicsPipeline>& pipeline = pair->second;
    if (is_new || !pipeline) {
        pipeline = std::move(built);
        if (pipeline) {
            std::shared_ptr<std::string> portable_id;
            if (recording_enabled && portable_key.size() == sizeof(PortableGraphicsKey)) {
                portable_id = std::make_shared<std::string>();
                pipeline->SetPortableRecordId(portable_id);
            }
            SerializeGraphicsPipeline(normalized, environments, std::move(portable_key),
                                      std::move(portable_id));
        }
    }
    record_transition(&pair->first, &pipeline);

    current_graphics_pipeline = pipeline && pipeline->IsValid() ? pipeline.get() : nullptr;
    observe_recipe(current_graphics_pipeline);
    return finish_lookup(current_graphics_pipeline);
}

GraphicsPipeline* PipelineCache::BuiltPipeline(GraphicsPipeline* pipeline,
                                               CanSkipDrawFn can_skip_fn,
                                               void* can_skip_ctx) const noexcept {
    if (pipeline == nullptr || pipeline->IsBuilt() || pipeline->IsRequiredForDraw()) {
        return pipeline;
    }
    if (!CanSkipCurrentDraw() || (can_skip_fn != nullptr && !can_skip_fn(can_skip_ctx))) {
        pipeline->MarkRequiredForDraw();
        return pipeline;
    }
    skipped_unfinished = true;
    // Counted, the object is missing until its pipeline is ready, so look here
    // if a title shows constant pop-in.
    static std::atomic<uint64_t> skipped{0};
    const uint64_t count = skipped.fetch_add(1, std::memory_order_relaxed) + 1;
    if (std::has_single_bit(count)) {
        LOG_DEBUG(Render_Metal, "Skipped {} draw(s) whose pipeline was still compiling", count);
    }
    return nullptr;
}

ComputePipeline* PipelineCache::CurrentComputePipeline(const VideoCommon::IR::ComputeCommand& command) {
    PublishBackgroundBuilds();
    const VideoCommon::ShaderInfo* const shader = ComputeShader(command);
    if (shader == nullptr) {
        return nullptr;
    }

    // The key has to carry the launch geometry and not just the shader hash. The
    // same kernel dispatched with a different threadgroup size or shared memory
    // allocation is a different Metal pipeline.
    const auto compute_pool_key = [&]() -> uint32_t {
        const Shader::TexturePoolInfo pool = VideoCommon::ComputeTexturePoolInfo(command);
        // Fold texture/sampler pool sizes and linked flag into 32 bits without changing
        // ComputePipelineCacheKey's on-disk layout or CACHE_VERSION.
        uint64_t h = (static_cast<uint64_t>(pool.num_textures) << 17) |
                (static_cast<uint64_t>(pool.linked_samplers ? 0u : pool.num_samplers) << 1) |
                (pool.linked_samplers ? 1ull : 0ull);
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ull;
        h ^= h >> 27;
        h *= 0x94d049bb133111ebull;
        h ^= h >> 31;
        return static_cast<uint32_t>(h ^ (h >> 32));
    };
    const uint32_t cbuf_mask = cbuf_size_dependencies.Mask(shader->unique_hash);
    compute_key = ComputePipelineCacheKey{
        .unique_hash = shader->unique_hash,
        .shared_memory_size = command.shared_memory_size,
        .workgroup_size = command.workgroup,
        .cbuf_sizes = command.PipelineSizes(cbuf_mask),
        .texture_table_size =
            (cbuf_mask & VideoCommon::TEXTURE_POOL_SIZE_BIT) != 0 ? compute_pool_key() : 0U,
    };
    const uint32_t portable_texture_table_size = command.texture_table_size;
    const auto MakeLive = [&](ComputePipelineCacheKey& out_key) -> std::unique_ptr<ComputePipeline> {
        const GPUVAddr program_base{command.program_base};
        VideoCommon::ComputeEnvironment env{command, *gpu_memory, program_base,
                                            command.program_start};
        env.SetCachedSize(shader->size_bytes);
        std::unique_ptr<ComputePipeline> built =
            CreateComputePipeline(main_pools, compute_key, env, true, &command);
        if (built) {
            cbuf_size_dependencies.Observe(compute_key.unique_hash, env.CbufSizeMask());
            const uint32_t observed_mask = cbuf_size_dependencies.Mask(compute_key.unique_hash);
            Vulkan::CbufSizeDependencies::Normalize(out_key.cbuf_sizes, observed_mask);
            out_key.texture_table_size =
                (observed_mask & VideoCommon::TEXTURE_POOL_SIZE_BIT) != 0 ? compute_pool_key() : 0U;
        }
        // Recorded so the next run preloads it instead of compiling it again.
        if (built && (!pipeline_cache_filename.empty() ||
                      (recording_enabled && !portable_cache_filename.empty() &&
                       !capture_context.empty()))) {
            const bool write_metal = !pipeline_cache_filename.empty();
            const bool write_portable = recording_enabled && !portable_cache_filename.empty() &&
                                        !capture_context.empty();
            const PortableComputeKey portable_key{
                .unique_hash = out_key.unique_hash,
                .shared_memory_size = out_key.shared_memory_size,
                .workgroup_size = out_key.workgroup_size,
                .cbuf_sizes = out_key.cbuf_sizes,
                .texture_table_size = portable_texture_table_size,
            };
            serialization_thread.QueueWork(
                [this, key = out_key, portable_key, env_ = std::move(env), write_metal,
                 write_portable, portable_path = portable_cache_filename,
                 context = capture_context]() mutable {
                    const std::array<const VideoCommon::GenericEnvironment*, 1> env_ptrs{&env_};
                    if (write_metal) {
                        VideoCommon::SerializePipeline(key, env_ptrs, pipeline_cache_filename,
                                                       CACHE_VERSION);
                        MaybeFlushMetal4Archive(/*graphics_added=*/false, /*compute_added=*/true);
                    }
                    if (write_portable) {
                        VideoCommon::SerializePipeline(portable_key, env_ptrs, portable_path,
                                                       VideoCommon::CacheStore::VulkanShaderAbi,
                                                       context);
                    }
                });
        }
        return built;
    };

    const auto record_compute = [&](ComputePipeline* pipeline,
                                    const ComputePipelineCacheKey& key) -> ComputePipeline* {
        if (pipeline && guest_recipe_recorder) {
            ComputePipelineCacheKey recorded_key = key;
            recorded_key.texture_table_size = portable_texture_table_size;
            if (recorded_compute_keys.insert(recorded_key).second) {
                const PortableComputeKey portable_key{
                    .unique_hash = key.unique_hash,
                    .shared_memory_size = key.shared_memory_size,
                    .workgroup_size = key.workgroup_size,
                    .cbuf_sizes = key.cbuf_sizes,
                    .texture_table_size = portable_texture_table_size,
                };
                std::array<uint32_t, Profile::Journal::ComputeWords> words{};
                std::memcpy(words.data(), &portable_key, sizeof(portable_key));
                guest_recipe_recorder->ObserveCompute(words);
                if (recording_enabled && !portable_cache_filename.empty() &&
                    !capture_context.empty()) {
                    if (std::unordered_map<const ComputePipeline*, VideoCommon::FileEnvironment>::node_type node = preloaded_compute_envs.extract(pipeline); !node.empty()) {
                        serialization_thread.QueueWork(
                            [portable_key, env_ = std::move(node.mapped()),
                             portable_path = portable_cache_filename,
                             context = capture_context]() mutable {
                                VideoCommon::CacheStore::Record record;
                                record.key.assign(reinterpret_cast<const char*>(&portable_key),
                                                  sizeof(portable_key));
                                std::ostringstream bytes(std::ios::binary);
                                env_.Serialize(bytes);
                                record.environments.push_back(bytes.str());
                                try {
                                    VideoCommon::CacheStore::Append(
                                        portable_path, VideoCommon::CacheStore::VulkanShaderAbi,
                                        record, nullptr, context);
                                } catch (const std::exception& error) {
                                    LOG_ERROR(Common_Filesystem,
                                              "Cannot append local shader cache: {}", error.what());
                                }
                            });
                    }
                }
            }
        }
        return pipeline;
    };

    if (const std::unordered_map<ComputePipelineCacheKey, std::unique_ptr<ComputePipeline>>::iterator it = compute_cache.find(compute_key); it != compute_cache.end()) {
        std::unique_ptr<ComputePipeline>& pipeline = it->second;
        if (pipeline == nullptr) {
            constexpr uint32_t MAX_RETRIES = 3;
            uint32_t& attempts = compute_failures[compute_key];
            if (attempts < MAX_RETRIES) {
                ++attempts;
                ComputePipelineCacheKey normalized = compute_key;
                std::unique_ptr<ComputePipeline> built = MakeLive(normalized);
                if (built) {
                    std::unique_ptr<ComputePipeline>& target = compute_cache[normalized];
                    if (!target) {
                        target = std::move(built);
                    }
                    return record_compute(target && target->IsValid() ? target.get() : nullptr,
                                          normalized);
                }
            }
        }
        return record_compute(pipeline && pipeline->IsValid() ? pipeline.get() : nullptr,
                              compute_key);
    }

    if (ComputePipeline* imported = TryImportedCompute(command, compute_key, *shader)) {
        return record_compute(imported, compute_key);
    }

    ComputePipelineCacheKey normalized = compute_key;
    std::unique_ptr<ComputePipeline> built = MakeLive(normalized);
    std::unique_ptr<ComputePipeline>& target = compute_cache[normalized];
    if (!target) {
        target = std::move(built);
    }
    return record_compute(target && target->IsValid() ? target.get() : nullptr, normalized);
}

std::unique_ptr<GraphicsPipeline> PipelineCache::CreateGraphicsPipeline(
    ShaderPools& pools, const GraphicsPipelineCacheKey& key,
    const GraphicsEnvironments& environments, bool build_in_parallel,
    bool is_numeric_variant) try {
    using Maxwell = Tegra::Engines::Maxwell3D::Regs;

    // No guest-register access from here down, and the pools are a parameter
    // because the disk cache rebuilds pipelines on several threads at once.
    pools.ReleaseContents();
    const auto attach_numeric_variants = [&](GraphicsPipeline& pipeline) {
        if (!pipeline.HasNumericTypeBindings()) {
            return;
        }
        if (is_numeric_variant) {
            pipeline.MarkNumericVariant();
        } else {
            pipeline.SetNumericVariantBuilder([this, key]() {
                return BuildGraphicsNumericVariant(key);
            });
        }
    };

    std::span<Shader::Environment* const> envs = environments.Span();

    // --- Guest bytecode -> IR --------------------------------------------
    const bool uses_vertex_a{key.unique_hashes[0] != 0};
    const bool uses_vertex_b{key.unique_hashes[1] != 0};
    const bool has_fragment{key.unique_hashes[5] != 0};
    const bool is_simple_vs_fs =
        stage_cache != nullptr && !uses_vertex_a && uses_vertex_b && key.unique_hashes[2] == 0 &&
        key.unique_hashes[3] == 0 && key.unique_hashes[4] == 0 &&
        (!key.state.xfb_enabled || maxwell3d == nullptr);
    const size_t expected_simple_envs = has_fragment ? 2u : 1u;

    if (is_simple_vs_fs && envs.size() >= expected_simple_envs) {
        constexpr size_t VERTEX = static_cast<size_t>(PipelineStage::Vertex);
        constexpr size_t FRAGMENT = static_cast<size_t>(PipelineStage::Fragment);
        const bool rasterizes_points =
            key.state.topology_class == MTL::PrimitiveTopologyClassPoint;
        const BindingMap binding_map{};
        Shader::Backend::Bindings binding{};

        std::array<const Shader::Info*, NUM_PIPELINE_STAGES> infos{};
        std::array<MslShader, NUM_PIPELINE_STAGES> shaders{};
        std::array<const MslShader*, NUM_PIPELINE_STAGES> shader_ptrs{};
        std::shared_ptr<const CachedGraphicsStage> cached_vs;
        std::shared_ptr<const CachedGraphicsStage> cached_fs;
        uint32_t screen_position_generics{};

        // --- Vertex stage (cached IR -> SPIR-V -> MSL) ---
        Shader::Environment& env_vs{*envs[0]};
        const StageCacheKey vs_cache_key{
            key.unique_hashes[1],
            HashVertexStageRuntime(key.state, binding, /*reads_color_attachments=*/true),
            env_vs.StartAddress(),
            static_cast<uint32_t>(Shader::Stage::VertexB),
        };
        if (std::shared_ptr<const CachedGraphicsStage> hit = stage_cache->FindGraphics(vs_cache_key);
            hit && hit->queries.MatchesAndReplay(env_vs)) {
            cached_vs = std::move(hit);
            shaders[VERTEX] = cached_vs->msl;
            infos[VERTEX] = &cached_vs->info;
            shader_ptrs[VERTEX] = &shaders[VERTEX];
            binding = cached_vs->binding_out;
            screen_position_generics = cached_vs->screen_position_generics;
        } else {
            RecordingEnvironment rec_vs{env_vs};
            const uint32_t cfg_offset{
                static_cast<uint32_t>(rec_vs.StartAddress() + sizeof(Shader::ProgramHeader))};
            Shader::Maxwell::Flow::CFG cfg(rec_vs, pools.flow_block, cfg_offset, false);
            Shader::IR::Program program =
                Shader::Maxwell::TranslateProgram(pools.inst, pools.block, rec_vs, cfg, graphics_host_info);
            const Shader::RuntimeInfo runtime_info =
                MakeRuntimeInfo(key.state, program, nullptr, /*has_geometry=*/false);
            Shader::Maxwell::ConvertLegacyToGeneric(program, runtime_info);
            screen_position_generics = Shader::Optimization::FindScreenPositionGenerics(program);
            const std::vector<uint32_t> code{
                Shader::Backend::SPIRV::EmitSPIRV(graphics_profile, runtime_info, program, binding)};
            std::shared_ptr<CachedGraphicsStage> entry = std::make_shared<CachedGraphicsStage>();
            entry->msl = RunOnLargeStack([&]() {
                return TranslateSpirvToMsl(device, code, program.stage, program.info, binding_map,
                                           rasterizes_points, key.state.d24_frag_depth_equal);
            });
            entry->info = program.info;
            entry->binding_out = binding;
            entry->screen_position_generics = screen_position_generics;
            entry->queries = rec_vs.TakeQueries();
            stage_cache->StoreGraphics(vs_cache_key, entry);
            cached_vs = std::move(entry);
            shaders[VERTEX] = cached_vs->msl;
            infos[VERTEX] = &cached_vs->info;
            shader_ptrs[VERTEX] = &shaders[VERTEX];
        }

        // --- Fragment stage (cached IR -> SPIR-V -> MSL) ---
        if (has_fragment) {
            Shader::Environment& env_fs{*envs[1]};
            const StageCacheKey fs_cache_key{
                key.unique_hashes[5],
                HashFragmentStageRuntime(key.state, binding, infos[VERTEX],
                                         /*reads_color_attachments=*/true,
                                         screen_position_generics),
                env_fs.StartAddress(),
                static_cast<uint32_t>(Shader::Stage::Fragment),
            };
            if (std::shared_ptr<const CachedGraphicsStage> hit = stage_cache->FindGraphics(fs_cache_key);
                hit && hit->queries.MatchesAndReplay(env_fs)) {
                cached_fs = std::move(hit);
                shaders[FRAGMENT] = cached_fs->msl;
                infos[FRAGMENT] = &cached_fs->info;
                shader_ptrs[FRAGMENT] = &shaders[FRAGMENT];
                binding = cached_fs->binding_out;
            } else {
                pools.ReleaseContents();
                RecordingEnvironment rec_fs{env_fs};
                const uint32_t cfg_offset{
                    static_cast<uint32_t>(rec_fs.StartAddress() + sizeof(Shader::ProgramHeader))};
                Shader::Maxwell::Flow::CFG cfg(rec_fs, pools.flow_block, cfg_offset, false);
                Shader::IR::Program program = Shader::Maxwell::TranslateProgram(pools.inst, pools.block, rec_fs,
                                                                 cfg, graphics_host_info);
                Shader::IR::Program prev_stub{};
                prev_stub.info.stores = infos[VERTEX]->stores;
                prev_stub.info.legacy_stores_mapping = infos[VERTEX]->legacy_stores_mapping;
                const Shader::RuntimeInfo runtime_info =
                    MakeRuntimeInfo(key.state, program, &prev_stub, /*has_geometry=*/false);
                Shader::Maxwell::ConvertLegacyToGeneric(program, runtime_info);
                FindColorAttachmentReads(program, key.state, screen_position_generics);
                if (program.info.loads[Shader::IR::Attribute::PositionY]) {
                    program.info.uses_render_area = true;
                }
                const std::vector<uint32_t> code{Shader::Backend::SPIRV::EmitSPIRV(
                    graphics_profile, runtime_info, program, binding)};
                std::shared_ptr<CachedGraphicsStage> entry = std::make_shared<CachedGraphicsStage>();
                entry->msl = RunOnLargeStack([&]() {
                    return TranslateSpirvToMsl(device, code, program.stage, program.info,
                                               binding_map, rasterizes_points,
                                               key.state.d24_frag_depth_equal);
                });
                entry->info = program.info;
                entry->binding_out = binding;
                entry->queries = rec_fs.TakeQueries();
                stage_cache->StoreGraphics(fs_cache_key, entry);
                cached_fs = std::move(entry);
                shaders[FRAGMENT] = cached_fs->msl;
                infos[FRAGMENT] = &cached_fs->info;
                shader_ptrs[FRAGMENT] = &shaders[FRAGMENT];
            }
        }

        std::unique_ptr<GraphicsPipeline> pipeline = std::make_unique<GraphicsPipeline>(
            device, scheduler, build_in_parallel ? workers.get() : nullptr, key.state, infos,
            shader_ptrs, &shader_notify);
        if (pipeline) {
            attach_numeric_variants(*pipeline);
        }
        LOG_DEBUG(Render_Metal, "Queued graphics pipeline {:016x}", key.Hash());
        return pipeline;
    }

    std::array<Shader::IR::Program, Maxwell::MaxShaderProgram> programs;

    size_t env_index{0};
    for (size_t index = 0; index < Maxwell::MaxShaderProgram; ++index) {
        if (key.unique_hashes[index] == 0) {
            continue;
        }
        if (env_index >= envs.size()) {
            // The key names a stage with no environment. Live draws build both
            // together, but an older shader cache file can land here and
            // dereferencing past the span takes the process with it.
            LOG_WARNING(Render_Metal, "Pipeline {:016x} is missing stage {}", key.Hash(), index);
            return nullptr;
        }
        Shader::Environment& env{*envs[env_index]};
        ++env_index;

        const uint32_t cfg_offset{static_cast<uint32_t>(env.StartAddress() + sizeof(Shader::ProgramHeader))};
        Shader::Maxwell::Flow::CFG cfg(env, pools.flow_block, cfg_offset, index == 0);

        if (!uses_vertex_a || index != 1) {
            programs[index] = Shader::Maxwell::TranslateProgram(pools.inst, pools.block,
                                                                env, cfg, graphics_host_info);
        } else {
            Shader::IR::Program& program_va{programs[0]};
            Shader::IR::Program program_vb{Shader::Maxwell::TranslateProgram(pools.inst, pools.block,
                                                              env, cfg, graphics_host_info)};
            programs[index] = Shader::Maxwell::MergeDualVertexPrograms(program_va, program_vb, env);
        }
        if (!VideoCommon::FitsTextureBufferLimit(programs[index].info)) {
            LOG_WARNING(Render_Metal, "Skipping pipeline {:016x}: stage {} has more than {} buffers",
                        key.Hash(), index, VideoCommon::NUM_TEXTURE_BUFFERS);
            return nullptr;
        }
    }

    // The xfb capture kernel binds no push constants, so its stages do without the pointer
    // windows, as on Vulkan
    if (key.state.xfb_enabled) {
        for (Shader::IR::Program& program : programs) {
            Shader::DropPointerWindows(program.info);
        }
    }

    // --- IR -> SPIR-V -> MSL ---------------------------------------------

    // Maxwell program index of the geometry stage. Not the index the buffer cache
    // or our own per-stage arrays use for it.
    constexpr size_t GEOMETRY_PROGRAM = 4;

    // Without host geometry shaders, a geometry shader that only forwards a
    // triangle and copies a generic attribute into gl_Layer (e.g. UE4's
    // FWriteToSliceGS for 3D LUTs / volumetric passes) is folded directly into
    // the vertex shader via [[render_target_array_index]].
    std::optional<Shader::IR::Attribute> forwarded_layer;
    if (key.unique_hashes[GEOMETRY_PROGRAM] != 0 && key.unique_hashes[2] == 0 &&
        key.unique_hashes[3] == 0 && uses_vertex_b) {
        const Shader::InputTopology input_topology = MaxwellToInputTopology(
            static_cast<Maxwell::PrimitiveTopology>(key.state.topology));
        const uint32_t input_vertices = Shader::InputTopologyVertices::vertices(input_topology);
        forwarded_layer = Shader::Optimization::FindForwardedLayerAttribute(
            programs[GEOMETRY_PROGRAM], input_vertices);
        if (forwarded_layer) {
            programs[1].info.stores.Set(Shader::IR::Attribute::Layer);
            LOG_INFO(Render_Metal,
                     "Folding layer-forwarding geometry shader {:016x} into vertex shader {:016x}",
                     key.unique_hashes[GEOMETRY_PROGRAM], key.unique_hashes[1]);
        }
    }

    // Metal has no stream-out stage so transform feedback rides the capture
    // kernel. The guest vertex program runs as compute and a gather kernel moves
    // each varying into the guest's buffers, while the draw still renders
    // through the real vertex function.
    //
    // The XFB layout is read from the state of the draw and not the key, so ir_draw
    // has to be non-null. It isn't during the disk-cache preload, which is why
    // we never serialize preloaded xfb pipelines (see CurrentGraphicsPipeline).
    const bool want_xfb_capture = key.state.xfb_enabled && ir_draw != nullptr;

    // Read from the draw here and handed to GeometryEmulation below, the
    // gather kernel needs them to place each varying in the guest's layout.
    std::array<Shader::TransformFeedbackVarying, 256> xfb_varyings{};
    uint32_t xfb_varying_count = 0;
    if (want_xfb_capture) {
        VideoCommon::TransformFeedbackState xfb_state{};
        VideoCommon::RefreshTransformFeedbackState(xfb_state, *ir_draw->transform_feedback);
        std::tie(xfb_varyings, xfb_varying_count) =
            VideoCommon::MakeTransformFeedbackVaryings(xfb_state);
    }

    std::array<const Shader::Info*, NUM_PIPELINE_STAGES> infos{};
    std::array<MslShader, NUM_PIPELINE_STAGES> shaders{};
    std::array<const MslShader*, NUM_PIPELINE_STAGES> shader_ptrs{};

    const Shader::IR::Program* previous_stage{};
    Shader::Backend::Bindings binding;
    const BindingMap binding_map{};

    // IR-level VTG compute emulation (shared with Vulkan/MoltenVK): runs guest
    // vertex and geometry stages as compute kernels and feeds emitted primitives
    // to a generated passthrough vertex shader.
    std::unique_ptr<VtgEmulation> vtg_emulation;
    Shader::IR::Program vtg_passthrough;
    Shader::Info vtg_vertex_guest_info;
    Shader::Info vtg_geometry_guest_info;
    const std::optional<Shader::VtgTopology> vtg_topology =
        MaxwellToVtgTopology(static_cast<Maxwell::PrimitiveTopology>(key.state.topology));
    if (Metal::Options::GeometryEmulation() && !forwarded_layer && vtg_topology &&
        key.unique_hashes[GEOMETRY_PROGRAM] != 0 && key.unique_hashes[2] == 0 &&
        key.unique_hashes[3] == 0 && uses_vertex_b) {
        Shader::IR::Program& vertex = programs[1];
        Shader::IR::Program& geometry = programs[GEOMETRY_PROGRAM];
        const Shader::RuntimeInfo vertex_runtime =
            MakeRuntimeInfo(key.state, vertex, nullptr, /*has_geometry=*/true);
        Shader::Maxwell::ConvertLegacyToGeneric(vertex, vertex_runtime);
        Shader::RuntimeInfo geometry_runtime =
            MakeRuntimeInfo(key.state, geometry, &vertex, /*has_geometry=*/true);
        // Clip-space depth conversion and Y-negate happen in the generated
        // passthrough vertex stage, not inside the compute geometry kernel.
        geometry_runtime.convert_depth_mode = false;
        geometry_runtime.y_negate = false;
        Shader::Maxwell::ConvertLegacyToGeneric(geometry, geometry_runtime);

        const Shader::VaryingState geometry_stores = geometry.info.stores;
        const Shader::VtgVaryingLayout vertex_layout{vertex.info.stores};
        const Shader::VtgVaryingLayout geometry_layout{geometry_stores};
        const uint32_t input_vertices =
            Shader::InputTopologyVertices::vertices(geometry_runtime.input_topology);
        const Shader::OutputTopology geometry_topology = geometry.output_topology;

        std::unique_ptr<VtgEmulation> vtg = std::make_unique<VtgEmulation>();
        if (Shader::Optimization::VtgVertexToCompute(
                pools.inst, pools.block, vertex, MakeVtgVertexInputs(key.state), vertex_layout,
                vtg->vertex_bindings)) {
            if (Shader::Optimization::VtgGeometryToCompute(
                    pools.inst, pools.block, geometry, *vtg_topology, input_vertices, vertex_layout,
                    geometry_layout, vtg->geometry_bindings)) {
                Shader::Backend::Bindings vertex_compute_binding{};
                const std::vector<uint32_t> vertex_spv = Shader::Backend::SPIRV::EmitSPIRV(
                    graphics_profile, vertex_runtime, vertex, vertex_compute_binding);
                vtg->vertex_kernel = RunOnLargeStack([&]() {
                    return TranslateSpirvToMsl(device, vertex_spv, Shader::Stage::Compute,
                                               vertex.info, binding_map, false);
                });

                Shader::Backend::Bindings geometry_compute_binding{};
                const std::vector<uint32_t> geometry_spv = Shader::Backend::SPIRV::EmitSPIRV(
                    graphics_profile, geometry_runtime, geometry, geometry_compute_binding);
                vtg->geometry_kernel = RunOnLargeStack([&]() {
                    return TranslateSpirvToMsl(device, geometry_spv, Shader::Stage::Compute,
                                               geometry.info, binding_map, false);
                });

                vtg_vertex_guest_info = vertex.info;
                vtg_vertex_guest_info.storage_buffers_descriptors.resize(
                    vtg->vertex_bindings.base);
                vtg_geometry_guest_info = geometry.info;
                vtg_geometry_guest_info.storage_buffers_descriptors.resize(
                    vtg->geometry_bindings.base);

                vtg->topology = *vtg_topology;
                vtg->vertex_stride = vertex_layout.stride;
                vtg->geometry_stride = geometry_layout.stride;
                vtg->uses_constant_attributes = key.state.uses_constant_attributes;
                vtg->constant_binding = key.state.constant_binding;
                if (want_xfb_capture) {
                    vtg->xfb_enabled = true;
                    vtg->geometry_layout = geometry_layout;
                }

                vtg_passthrough = Shader::Maxwell::GenerateVtgPassthroughVertex(
                    pools.inst, pools.block, geometry, geometry_stores, geometry_layout);
                Shader::RuntimeInfo passthrough_runtime =
                    MakeRuntimeInfo(key.state, vtg_passthrough, nullptr, /*has_geometry=*/false);
                passthrough_runtime.convert_depth_mode = key.state.ndc_minus_one_to_one;
                passthrough_runtime.y_negate = key.state.y_direction_negate;
                if (geometry_topology == Shader::OutputTopology::PointList) {
                    passthrough_runtime.fixed_state_point_size =
                        std::bit_cast<float>(key.state.point_size);
                }
                const std::vector<uint32_t> passthrough_spv = Shader::Backend::SPIRV::EmitSPIRV(
                    graphics_profile, passthrough_runtime, vtg_passthrough, binding);
                const bool rasterizes_points =
                    geometry_topology == Shader::OutputTopology::PointList;
                constexpr size_t VERTEX_SLOT = static_cast<size_t>(PipelineStage::Vertex);
                constexpr size_t GEOMETRY_SLOT = static_cast<size_t>(PipelineStage::Geometry);
                shaders[VERTEX_SLOT] = RunOnLargeStack([&]() {
                    return TranslateSpirvToMsl(device, passthrough_spv, Shader::Stage::VertexB,
                                               vtg_passthrough.info, binding_map,
                                               rasterizes_points);
                });
                shader_ptrs[VERTEX_SLOT] = &shaders[VERTEX_SLOT];
                infos[VERTEX_SLOT] = &vtg_vertex_guest_info;
                infos[GEOMETRY_SLOT] = &vtg_geometry_guest_info;
                previous_stage = &vtg_passthrough;
                vtg_emulation = std::move(vtg);
                if (vtg_emulation->xfb_enabled) {
                    LOG_INFO(Render_Metal,
                             "Running vertex shader {:016x} and geometry shader {:016x} as "
                             "compute (with XFB)",
                             key.unique_hashes[1], key.unique_hashes[GEOMETRY_PROGRAM]);
                } else {
                    LOG_INFO(Render_Metal,
                             "Running vertex shader {:016x} and geometry shader {:016x} as compute",
                             key.unique_hashes[1], key.unique_hashes[GEOMETRY_PROGRAM]);
                }
            } else {
                LOG_WARNING(Render_Metal, "Geometry shader {:016x} cannot run as compute",
                            key.unique_hashes[GEOMETRY_PROGRAM]);
            }
        }
    }

    // Filled while walking the stages and used once they've all been seen. The
    // capture kernel comes from the vertex program (emitted first) and the
    // passthrough's varyings from the fragment program (emitted last).
    // When VTG compute emulation handles both VS+GS and XFB, no separate VS capture kernel is
    // needed.
    const bool want_vs_xfb_capture = want_xfb_capture && !vtg_emulation;
    std::unique_ptr<GeometryEmulation> geometry_emulation = want_vs_xfb_capture ? std::make_unique<GeometryEmulation>()
                                                  : std::unique_ptr<GeometryEmulation>{};
    bool dropped_geometry = false;

    // Pixel local reads of a color attachment come from tile memory through framebuffer
    // fetch, so the draw needs no pass break. Not under geometry emulation or xfb capture:
    // the stage feeding the fragment shader is no longer the guest one.
    const bool reads_color_attachments = !vtg_emulation && !want_xfb_capture;
    uint32_t screen_position_generics{};

    for (size_t index = uses_vertex_a && uses_vertex_b ? 1 : 0; index < Maxwell::MaxShaderProgram;
         ++index) {
        if (key.unique_hashes[index] == 0) {
            continue;
        }
        // VTG compute lowering already translated Vertex and Geometry (mutating
        // their stage to Compute), so only the Fragment stage remains.
        if (vtg_emulation && programs[index].stage != Shader::Stage::Fragment) {
            continue;
        }
        Shader::IR::Program& program{programs[index]};

        // A Metal render pipeline has only a vertex and a fragment function.
        // Tessellation and geometry use a completely different execution model,
        // so skip them instead of emitting something we can't bind.
        size_t slot{};
        if (program.stage == Shader::Stage::VertexA || program.stage == Shader::Stage::VertexB) {
            if (vtg_emulation) {
                continue;
            }
            slot = static_cast<size_t>(PipelineStage::Vertex);
        } else if (program.stage == Shader::Stage::Fragment) {
            slot = static_cast<size_t>(PipelineStage::Fragment);
        } else if (program.stage == Shader::Stage::Geometry) {
            if (forwarded_layer || vtg_emulation) {
                continue;
            }
            // The primitives this stage would have emitted are just gone, and
            // the vertex stream hits the rasteriser in the form the geometry
            // shader was meant to eat.
            LOG_WARNING(Render_Metal,
                        "Dropping geometry shader: passthrough={}, output_topology={}, "
                        "invocations={}",
                        program.is_geometry_passthrough,
                        static_cast<uint32_t>(program.output_topology), program.invocations);
            dropped_geometry = true;
            continue;
        } else if (program.stage == Shader::Stage::TessellationControl ||
                   program.stage == Shader::Stage::TessellationEval) {
            // Dropped. The patch topology falls through PrimitiveTopology() to a
            // plain triangle list, so control points get rasterised undivided,
            // and unprojected too when the evaluation program was the stage that
            // would have projected them.
            //
            // Metal does have a tessellator so this is a gap and not an
            // impossibility, the domain state already reaches the recompiler.
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true)) {
                LOG_WARNING(Render_Metal,
                            "Dropping tessellation: domain={} spacing={} clockwise={} "
                            "control_points={}. The patch control points are rasterised "
                            "undivided.",
                            key.state.tessellation_domain, key.state.tessellation_spacing,
                            key.state.tessellation_clockwise, key.state.patch_control_points);
            }
            continue;
        } else {
            LOG_WARNING(Render_Metal, "Skipping unsupported shader stage {}",
                        static_cast<uint32_t>(program.stage));
            continue;
        }

        // The xfb varyings are NOT passed into the translation on purpose. Their
        // decorations make SPIRV-Cross emit component-split outputs whose
        // capture stores need an address-space cast MSL rejects, so the kernel
        // fails to build and every capture comes back zeros.
        const Shader::RuntimeInfo runtime_info{
            MakeRuntimeInfo(key.state, program, previous_stage, /*has_geometry=*/false,
                            forwarded_layer)};
        Shader::Maxwell::ConvertLegacyToGeneric(program, runtime_info);
        if (reads_color_attachments) {
            if (program.stage == Shader::Stage::Fragment) {
                FindColorAttachmentReads(program, key.state, screen_position_generics);
            } else {
                screen_position_generics =
                    Shader::Optimization::FindScreenPositionGenerics(program);
            }
        }

        if (program.stage == Shader::Stage::Fragment &&
            program.info.loads[Shader::IR::Attribute::PositionY]) {
            program.info.uses_render_area = true;
        }

        const std::vector<uint32_t> code{
            Shader::Backend::SPIRV::EmitSPIRV(graphics_profile, runtime_info, program, binding)};

        // SPIRV-Cross recurses deeply enough to overflow a worker thread's
        // default 512 KiB stack on macOS, so the translation hops to a pthread
        // with SPIRV_CROSS_STACK_SIZE.
        const Shader::Stage stage = program.stage;
        const Shader::Info& shader_info = program.info;

        if (want_vs_xfb_capture && slot == static_cast<size_t>(PipelineStage::Vertex)) {
            // For XFB the capture kernel is an addition, so fall through and
            // translate the vertex program normally as well.
            geometry_emulation->capture = RunOnLargeStack([&]() {
                return TranslateVertexToCaptureKernel(device, code, shader_info, binding_map,
                                                      key.state);
            });
        }

        const bool rasterizes_points =
            key.state.topology_class == MTL::PrimitiveTopologyClassPoint;
        shaders[slot] = RunOnLargeStack([&]() {
            return TranslateSpirvToMsl(device, code, stage, shader_info, binding_map,
                                       rasterizes_points, key.state.d24_frag_depth_equal);
        });
        infos[slot] = &program.info;
        shader_ptrs[slot] = &shaders[slot];

        previous_stage = &program;
    }

    if (shader_ptrs[static_cast<size_t>(PipelineStage::Vertex)] == nullptr) {
        LOG_WARNING(Render_Metal, "Pipeline {:016x} has no vertex stage", key.Hash());
        return nullptr;
    }

    if (want_vs_xfb_capture && geometry_emulation != nullptr) {
        constexpr size_t VERTEX_SLOT = static_cast<size_t>(PipelineStage::Vertex);
        const Shader::Info* const vs_info = infos[VERTEX_SLOT];
        if (geometry_emulation->capture.source.empty() || vs_info == nullptr) {
            // The pipeline still renders, the guest's feedback buffers just stay
            // unwritten.
            LOG_WARNING(Render_Metal, "Pipeline {:016x} wanted XFB capture but has no kernel",
                        key.Hash());
            geometry_emulation.reset();
        } else {
            geometry_emulation->xfb_only = true;

            // Capture buffer layout, stored generics in ascending location order
            // then gl_Position last. Has to match what SPIRV-Cross emits for
            // capture_output_to_buffer, see SetupGeometryAsCompute.
            geometry_emulation->xfb_slot_of_generic.fill(-1);
            int8_t next = 0;
            for (uint32_t location = 0; location < 32; ++location) {
                if (vs_info->stores.Generic(location)) {
                    geometry_emulation->xfb_slot_of_generic[location] = next++;
                }
            }
            geometry_emulation->xfb_position_slot = next;

            // Measure the stride off the generated struct, never off the stores
            // mask. SPIRV-Cross appends members (gl_PointSize) the program never
            // stored, and a wrong stride drifts every vertex after the first.
            {
                uint32_t struct_bytes = 0;
                const std::string& src = geometry_emulation->capture.source;
                const size_t begin = src.find("struct main0_out");
                const size_t end = begin == std::string::npos ? std::string::npos
                                                              : src.find("};", begin);
                if (begin != std::string::npos && end != std::string::npos) {
                    size_t cursor = begin;
                    while (cursor < end) {
                        const size_t line_end = src.find('\n', cursor);
                        const std::string_view line{src.data() + cursor,
                                                    std::min(line_end, end) - cursor};
                        if (line.find("float4 ") != std::string_view::npos) {
                            struct_bytes += 16;
                        } else if (line.find("float3 ") != std::string_view::npos) {
                            struct_bytes += 12;
                        } else if (line.find("float2 ") != std::string_view::npos) {
                            struct_bytes += 8;
                        } else if (line.find("float ") != std::string_view::npos ||
                                   line.find("uint ") != std::string_view::npos) {
                            struct_bytes += 4;
                        }
                        cursor = line_end == std::string::npos ? end : line_end + 1;
                    }
                }
                // A location split into partial members (float2 halves and the
                // like) breaks the one-float4-per-location slot table. Capture
                // nothing instead of scattering from wrong offsets.
                const bool split_members =
                    begin != std::string::npos && end != std::string::npos &&
                    (src.find("float3 ", begin) < end || src.find("float2 ", begin) < end);
                if (struct_bytes == 0 || split_members) {
                    LOG_WARNING(Render_Metal,
                                "Pipeline {:016x} XFB capture skipped: capture struct is {} ",
                                key.Hash(), struct_bytes == 0 ? "unmeasurable" : "split");
                    geometry_emulation.reset();
                } else {
                    geometry_emulation->input_stride = Common::AlignUp(struct_bytes, 16) / 16;
                }
            }

            // The guest's capture table, from the registers. This key doesn't
            // carry XFB state.
            if (geometry_emulation != nullptr) {
            const std::array<Shader::TransformFeedbackVarying, 256>& varyings = xfb_varyings;
            const uint32_t count = xfb_varying_count;
            geometry_emulation->xfb_varyings = varyings;
            geometry_emulation->xfb_varying_count = count;

            LOG_INFO(Render_Metal,
                     "Pipeline {:016x} captures transform feedback: {} varyings, capture stride "
                     "{} float4s",
                     key.Hash(), count, geometry_emulation->input_stride);

            if (geometry_emulation->capture.argument_buffer_slots !=
                shaders[VERTEX_SLOT].argument_buffer_slots) {
                // The capture kernel is fed the render vertex stage's argument
                // buffer, so a layout disagreement makes every resource the
                // kernel reads come from the wrong slot.
                LOG_WARNING(Render_Metal,
                            "Pipeline {:016x} XFB capture argument layout drift", key.Hash());
            }

            }
        }
    }

    // The MSL compile runs on the worker pool and we return the pipeline right
    // away, the draw path waits for the build on the scheduler thread. A null
    // worker compiles inline, which is what the disk loader wants. It's already
    // on a worker, and re-queuing would have it report every pipeline as built
    // the moment it was queued.
    std::unique_ptr<GraphicsPipeline> pipeline = std::make_unique<GraphicsPipeline>(
        device, scheduler, build_in_parallel ? workers.get() : nullptr, key.state, infos,
        shader_ptrs, &shader_notify, std::move(geometry_emulation), std::move(vtg_emulation));
    if (dropped_geometry) {
        pipeline->SetDroppedGeometry();
    }
    if (pipeline) {
        attach_numeric_variants(*pipeline);
    }
    LOG_DEBUG(Render_Metal, "Queued graphics pipeline {:016x}", key.Hash());
    return pipeline;
} catch (const std::exception& error) {
    LOG_ERROR(Render_Metal, "Failed to build a graphics pipeline: {}", error.what());
    return nullptr;
}

std::unique_ptr<GraphicsPipeline> PipelineCache::BuildGraphicsNumericVariant(
    const GraphicsPipelineCacheKey& key) {
    GraphicsEnvironments environments;
    GetGraphicsEnvironments(environments, key.unique_hashes);
    return CreateGraphicsPipeline(main_pools, key, environments, false, true);
}

std::unique_ptr<ComputePipeline> PipelineCache::BuildComputeNumericVariant(
    const ComputePipelineCacheKey& key, const VideoCommon::IR::ComputeCommand& command) {
    const VideoCommon::ShaderInfo* const shader = ComputeShader(command);
    VideoCommon::ComputeEnvironment env{command, *gpu_memory, command.program_base,
                                        command.program_start};
    if (shader != nullptr) {
        env.SetCachedSize(shader->size_bytes);
    }
    return CreateComputePipeline(main_pools, key, env, false, &command, true);
}

std::unique_ptr<ComputePipeline> PipelineCache::CreateComputePipeline(
    ShaderPools& pools, const ComputePipelineCacheKey& key, Shader::Environment& env,
    bool build_in_parallel, const VideoCommon::IR::ComputeCommand* command,
    bool is_numeric_variant) try {
    pools.ReleaseContents();
    const auto attach_numeric_variants = [&](ComputePipeline& pipeline) {
        if (!pipeline.HasNumericTypeBindings()) {
            return;
        }
        if (is_numeric_variant) {
            pipeline.MarkNumericVariant();
        } else {
            pipeline.SetNumericVariantBuilder(
                [this, key](const VideoCommon::IR::ComputeCommand& cmd) {
                    return BuildComputeNumericVariant(key, cmd);
                });
        }
    };

    const uint32_t max_shared = static_cast<uint32_t>(device.GetMaxThreadgroupMemoryLength());
    const StageCacheKey cmp_cache_key{
        key.unique_hash,
        static_cast<uint64_t>(max_shared),
        env.StartAddress(),
        static_cast<uint32_t>(Shader::Stage::Compute),
    };
    if (stage_cache != nullptr) {
        if (std::shared_ptr<const CachedComputeStage> hit = stage_cache->FindCompute(cmp_cache_key);
            hit && hit->queries.MatchesAndReplay(env)) {
            std::vector<uint32_t> code = hit->spirv;
            std::unique_ptr<ComputePipeline> pipeline = std::make_unique<ComputePipeline>(
                device, scheduler, build_in_parallel ? workers.get() : nullptr, hit->info,
                hit->workgroup_size, std::move(code), &shader_notify);
            if (!pipeline->IsValid()) {
                return nullptr;
            }
            attach_numeric_variants(*pipeline);
            LOG_DEBUG(Render_Metal, "Queued cached compute pipeline {:#016x}", key.unique_hash);
            return pipeline;
        }
    }

    RecordingEnvironment rec_env{env};
    Shader::Maxwell::Flow::CFG cfg{rec_env, pools.flow_block, rec_env.StartAddress()};
    Shader::IR::Program program{
        Shader::Maxwell::TranslateProgram(pools.inst, pools.block, rec_env, cfg, host_info)};

    // A kernel asking for more threadgroup memory than the device has can't be
    // dispatched at all. First try packing 16-byte-strided records down to 12
    // bytes (same workaround as Vulkan/MoltenVK); only clamp if still over.
    if (program.shared_memory_size > max_shared) {
        const uint32_t requested = program.shared_memory_size;
        if (Shader::Optimization::TryPackSharedMemory16To12(program, max_shared)) {
            LOG_INFO(Render_Metal,
                     "Compute kernel {:#016x}: compacted threadgroup memory from {} to {} bytes",
                     key.unique_hash, requested, program.shared_memory_size);
        }
        if (program.shared_memory_size > max_shared) {
            LOG_WARNING(Render_Metal,
                        "Compute kernel {:#016x} wants {} KiB of threadgroup memory, device allows "
                        "{} KiB - clamping",
                        key.unique_hash, program.shared_memory_size / 1024, max_shared / 1024);
            program.shared_memory_size = max_shared;
        }
    }

    // Enable per-4KiB-page compute storage write tracking (only for real compute shaders,
    // never VTG vertex/geometry kernels) so TrackedReadback copies and retires only pages
    // the kernel actually wrote.
    Shader::Profile compute_profile = profile;
    compute_profile.track_storage_writes = true;
    std::vector<uint32_t> code{Shader::Backend::SPIRV::EmitSPIRV(compute_profile, program)};

    if (stage_cache != nullptr) {
        std::shared_ptr<CachedComputeStage> entry = std::make_shared<CachedComputeStage>();
        entry->spirv = code;
        entry->info = program.info;
        entry->workgroup_size = program.workgroup_size;
        entry->queries = rec_env.TakeQueries();
        stage_cache->StoreCompute(cmp_cache_key, std::move(entry));
    }

    std::unique_ptr<ComputePipeline> pipeline = std::make_unique<ComputePipeline>(
        device, scheduler, build_in_parallel ? workers.get() : nullptr, program.info,
        program.workgroup_size, std::move(code), &shader_notify);
    if (!pipeline->IsValid()) {
        return nullptr;
    }
    attach_numeric_variants(*pipeline);
    LOG_DEBUG(Render_Metal, "Queued compute pipeline {:#016x}", key.unique_hash);
    return pipeline;
} catch (const std::exception& error) {
    // Report what the decoder was looking at. "Invalid insn 0x0" means we read
    // memory holding nothing, not an unimplemented opcode.
    const GPUVAddr base = command != nullptr ? command->program_base : 0;
    const uint32_t start = command != nullptr ? command->program_start : 0;
    uint64_t first_words = 0;
    bool mapped = false;
    uint64_t cpu_addr = 0;
    // Without a command this is a stored kernel, on a worker: guest memory has nothing to tell.
    if (command != nullptr && gpu_memory != nullptr) {
        first_words = gpu_memory->Read<uint64_t>(base + start);
        // An unmapped read and a mapped-but-zero read both come back zero but
        // mean opposite things, so report `mapped` separately.
        const std::optional<DAddr> translated = gpu_memory->GpuToCpuAddress(base + start);
        mapped = translated.has_value();
        cpu_addr = mapped ? *translated : 0;
    }
    LOG_ERROR(Render_Metal,
              "Failed to build compute pipeline {:#016x} at gpu {:#x}+{:#x} (mapped={} cpu {:#x}, "
              "first words {:#018x}): {}",
              key.unique_hash, base, start, mapped, cpu_addr, first_words, error.what());
    return nullptr;
}

} // namespace Metal
