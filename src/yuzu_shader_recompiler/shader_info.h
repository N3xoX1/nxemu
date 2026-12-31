// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bitset>
#include <compare>
#include <map>
#include <vector>

#include <cstdint>
#include "yuzu_shader_recompiler/frontend/ir/type.h"
#include "yuzu_shader_recompiler/varying_state.h"

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

namespace Shader {

enum class ReplaceConstant : uint32_t {
    BaseInstance,
    BaseVertex,
    DrawID,
};

enum class TextureType : uint32_t {
    Color1D,
    ColorArray1D,
    Color2D,
    ColorArray2D,
    Color3D,
    ColorCube,
    ColorArrayCube,
    Buffer,
    Color2DRect,
};
constexpr uint32_t NUM_TEXTURE_TYPES = 9;

/// How a sampled texture returns its texels, which its shader type has to match.
enum class TextureNumericType : uint32_t {
    Float,
    SignedInt,
    UnsignedInt,
};

enum class TexturePixelFormat {
    A8B8G8R8_UNORM,
    A8B8G8R8_SNORM,
    A8B8G8R8_SINT,
    A8B8G8R8_UINT,
    R5G6B5_UNORM,
    B5G6R5_UNORM,
    A1R5G5B5_UNORM,
    A2B10G10R10_UNORM,
    A2B10G10R10_UINT,
    A2R10G10B10_UNORM,
    A1B5G5R5_UNORM,
    A5B5G5R1_UNORM,
    R8_UNORM,
    R8_SNORM,
    R8_SINT,
    R8_UINT,
    R16G16B16A16_FLOAT,
    R16G16B16A16_UNORM,
    R16G16B16A16_SNORM,
    R16G16B16A16_SINT,
    R16G16B16A16_UINT,
    B10G11R11_FLOAT,
    R32G32B32A32_UINT,
    BC1_RGBA_UNORM,
    BC2_UNORM,
    BC3_UNORM,
    BC4_UNORM,
    BC4_SNORM,
    BC5_UNORM,
    BC5_SNORM,
    BC7_UNORM,
    BC6H_UFLOAT,
    BC6H_SFLOAT,
    ASTC_2D_4X4_UNORM,
    B8G8R8A8_UNORM,
    R32G32B32A32_FLOAT,
    R32G32B32A32_SINT,
    R32G32_FLOAT,
    R32G32_SINT,
    R32_FLOAT,
    R16_FLOAT,
    R16_UNORM,
    R16_SNORM,
    R16_UINT,
    R16_SINT,
    R16G16_UNORM,
    R16G16_FLOAT,
    R16G16_UINT,
    R16G16_SINT,
    R16G16_SNORM,
    R32G32B32_FLOAT,
    A8B8G8R8_SRGB,
    R8G8_UNORM,
    R8G8_SNORM,
    R8G8_SINT,
    R8G8_UINT,
    R32G32_UINT,
    R16G16B16X16_FLOAT,
    R32_UINT,
    R32_SINT,
    ASTC_2D_8X8_UNORM,
    ASTC_2D_8X5_UNORM,
    ASTC_2D_5X4_UNORM,
    B8G8R8A8_SRGB,
    BC1_RGBA_SRGB,
    BC2_SRGB,
    BC3_SRGB,
    BC7_SRGB,
    A4B4G4R4_UNORM,
    G4R4_UNORM,
    ASTC_2D_4X4_SRGB,
    ASTC_2D_8X8_SRGB,
    ASTC_2D_8X5_SRGB,
    ASTC_2D_5X4_SRGB,
    ASTC_2D_5X5_UNORM,
    ASTC_2D_5X5_SRGB,
    ASTC_2D_10X8_UNORM,
    ASTC_2D_10X8_SRGB,
    ASTC_2D_6X6_UNORM,
    ASTC_2D_6X6_SRGB,
    ASTC_2D_10X6_UNORM,
    ASTC_2D_10X6_SRGB,
    ASTC_2D_10X5_UNORM,
    ASTC_2D_10X5_SRGB,
    ASTC_2D_10X10_UNORM,
    ASTC_2D_10X10_SRGB,
    ASTC_2D_12X10_UNORM,
    ASTC_2D_12X10_SRGB,
    ASTC_2D_12X12_UNORM,
    ASTC_2D_12X12_SRGB,
    ASTC_2D_8X6_UNORM,
    ASTC_2D_8X6_SRGB,
    ASTC_2D_6X5_UNORM,
    ASTC_2D_6X5_SRGB,
    E5B9G9R9_FLOAT,
    D32_FLOAT,
    D16_UNORM,
    X8_D24_UNORM,
    S8_UINT,
    D24_UNORM_S8_UINT,
    S8_UINT_D24_UNORM,
    D32_FLOAT_S8_UINT,
};

enum class ImageFormat : uint32_t {
    Typeless,
    R8_UINT,
    R8_SINT,
    R16_UINT,
    R16_SINT,
    R32_UINT,
    R32G32_UINT,
    R32G32B32A32_UINT,
};

enum class Interpolation {
    Smooth,
    Flat,
    NoPerspective,
};

/// How a fragment shader texture read is known to only read the fragment's own pixel
enum class PixelLocalRead : uint8_t {
    None,
    /// texelFetch at the integer fragment coordinate
    FragCoord,
    /// Sample at a varying holding the clip position mapped to the viewport, divided by w
    ScreenPosition,
};

/// Textures of a fragment shader that can be read from the color attachment they render to
constexpr uint32_t MAX_PIXEL_LOCAL_READS = 8;

struct ConstantBufferDescriptor {
    uint32_t index;
    uint32_t count;

    std::strong_ordering operator<=>(const ConstantBufferDescriptor&) const = default;
};

struct StorageBufferWriteRange {
    uint32_t begin{};
    uint32_t end{};
    bool bounded{};

    std::strong_ordering operator<=>(const StorageBufferWriteRange&) const = default;
};

struct StorageBufferDescriptor {
    uint32_t cbuf_index;
    uint32_t cbuf_offset;
    uint32_t count;
    bool is_written;
    // Only global stores whose address is unknown at compile time may write it
    bool untracked_writes_only;
    // A window the host binds over memory reached through pointers loaded from a storage buffer;
    // cbuf_offset is then the window's index
    bool is_pointer_window{};
    // Proven [begin, end) byte write range within the storage buffer when bounded == true.
    // Remains {0, 0, false} whenever any write offset is unproven or raw pointers may alias.
    StorageBufferWriteRange write_range{};
    // When set, the buffer pointer is read from memory, at this offset from the pointer in the
    // constant buffer. That pointer's buffer has a descriptor of its own.
    uint32_t indirect_offset{~0U};

    std::strong_ordering operator<=>(const StorageBufferDescriptor&) const = default;
};

/// Storage buffer windows bound for global memory reached through loaded pointers
constexpr size_t NUM_POINTER_WINDOWS = 4;

/// A storage buffer, described in a constant buffer, whose contents are pointers that global
/// memory instructions dereference
struct PointerTableDescriptor {
    uint32_t cbuf_index;
    uint32_t cbuf_offset;

    std::strong_ordering operator<=>(const PointerTableDescriptor&) const = default;
};

struct TextureHandleTerm {
    uint32_t cbuf_index{};
    uint32_t cbuf_offset{};
    uint32_t shift_left{};
    uint32_t mask{~0U};

    std::strong_ordering operator<=>(const TextureHandleTerm&) const = default;
};

struct TextureHandleSource {
    bool has_secondary;
    uint32_t cbuf_index;
    uint32_t cbuf_offset;
    uint32_t shift_left;
    uint32_t secondary_cbuf_index;
    uint32_t secondary_cbuf_offset;
    uint32_t secondary_shift_left;
    uint32_t count;
    uint32_t stride; ///< Byte stride of the handle field
    uint32_t handle_or_bits{};
    uint32_t mask{~0U};
    uint32_t secondary_mask{~0U};
    /// Additional constant-buffer words ORed into the handle beyond primary and secondary.
    std::vector<TextureHandleTerm> extra_terms;

    std::strong_ordering operator<=>(const TextureHandleSource&) const = default;
};

struct TextureBufferDescriptor {
    bool has_secondary;
    uint32_t cbuf_index;
    uint32_t cbuf_offset;
    uint32_t shift_left;
    uint32_t secondary_cbuf_index;
    uint32_t secondary_cbuf_offset;
    uint32_t secondary_shift_left;
    uint32_t count;
    uint32_t stride; ///< Byte stride of the handle field
    uint32_t handle_or_bits{};
    uint32_t mask{~0U};
    uint32_t secondary_mask{~0U};
    /// Additional constant-buffer words ORed into the handle beyond primary and secondary.
    std::vector<TextureHandleTerm> extra_terms;

    /// Compact alternatives for a handle selected by a Phi or Select.
    std::vector<TextureHandleSource> sources;

    /// numeric_type comes from the texture bound at translation (raw texel read).
    bool numeric_type_from_binding{};
    TextureNumericType numeric_type{};

    std::strong_ordering operator<=>(const TextureBufferDescriptor&) const = default;
};
using TextureBufferDescriptors = boost::container::small_vector<TextureBufferDescriptor, 6>;

struct ImageBufferDescriptor {
    ImageFormat format;
    bool is_written;
    bool is_read;
    bool is_integer;
    uint32_t cbuf_index;
    uint32_t cbuf_offset;
    uint32_t count;
    uint32_t stride; ///< Byte stride of the handle field

    std::strong_ordering operator<=>(const ImageBufferDescriptor&) const = default;
};
using ImageBufferDescriptors = boost::container::small_vector<ImageBufferDescriptor, 2>;

struct TextureDescriptor {
    TextureType type;
    bool is_depth;
    bool is_multisample;
    bool has_secondary;
    uint32_t cbuf_index;
    uint32_t cbuf_offset;
    uint32_t shift_left;
    uint32_t secondary_cbuf_index;
    uint32_t secondary_cbuf_offset;
    uint32_t secondary_shift_left;
    uint32_t count;
    uint32_t stride; ///< Byte stride of the handle field
    /// Sampler-less array indexed by the TIC index of a runtime handle.
    bool is_direct{};
    /// Bound with the texture tables in descriptor set 1, which the host keeps between draws.
    bool in_table_set{};
    /// Read through slots of the global bindless set: the per-draw set holds no descriptor for it
    bool is_bindless{};
    /// Constant bits combined with the cbuf handle, including an immediate sampler index.
    uint32_t handle_or_bits{};
    /// An index read from a guest constant buffer and resolved once per draw.
    bool has_index_cbuf{};
    uint32_t index_cbuf_index{};
    uint32_t index_cbuf_offset{};
    uint32_t index_shift{};
    uint32_t mask{~0U};
    uint32_t secondary_mask{~0U};
    /// Additional constant-buffer words ORed into the handle beyond primary and secondary.
    std::vector<TextureHandleTerm> extra_terms;

    /// Finite SSA alternatives, bound as a compact array instead of the entire TIC table.
    std::vector<TextureHandleSource> sources;

    PixelLocalRead pixel_local_read{};

    /// is_multisample comes from the texture bound at translation, not from the shader: the
    /// shader only queries it. Pipelines are not keyed on it, so a later binding may differ.
    bool samples_from_binding{};
    /// Every instruction sharing this binding asks for dimensions, never texels.
    bool dimensions_only{};
    /// numeric_type comes from the texture bound at translation (raw texel read).
    bool numeric_type_from_binding{};
    TextureNumericType numeric_type{};

    std::strong_ordering operator<=>(const TextureDescriptor&) const = default;
};
using TextureDescriptors = boost::container::small_vector<TextureDescriptor, 12>;

struct ImageDescriptor {
    TextureType type;
    ImageFormat format;
    bool is_written;
    bool is_read;
    bool is_integer;
    uint32_t cbuf_index;
    uint32_t cbuf_offset;
    uint32_t count;
    uint32_t stride; ///< Byte stride of the handle field
    bool is_direct;
    bool is_signed{};

    std::strong_ordering operator<=>(const ImageDescriptor&) const = default;
};
using ImageDescriptors = boost::container::small_vector<ImageDescriptor, 4>;

/// Switch 2 task and mesh programs: the sizes their mesh registers set and, for mesh programs, the
/// attribute (IR::Attribute index) held by each 128-byte line of a 32-element group in the stage
/// buffer: per-vertex lines from the program's output map, per-primitive lines from the
/// pass-through geometry header bound with it, in attribute order.
struct MeshInfo {
    uint32_t payload_words{}; ///< Task output region and mesh input region, in 32-bit words
    uint32_t max_vertices{};
    uint32_t max_primitives{};
    uint32_t topology{}; ///< 0 = points, 1 = lines, 4 = triangles
    boost::container::static_vector<uint32_t, 136> vertex_lines;
    boost::container::static_vector<uint32_t, 136> primitive_lines;

    /// Vertex indices per primitive, which is also its byte count in the map region.
    [[nodiscard]] uint32_t PrimitiveVertices() const noexcept {
        return topology == 0 ? 1 : topology == 1 ? 2 : 3;
    }
};

struct Info {
    bool operator==(const Info&) const = default;
    uint32_t runtime_image_write_mask_words{};
    /// Written storage and image buffers that mark the pages they write. Zero when the shader
    /// has a store that cannot be tracked.
    uint32_t write_tracking_slots{};
    /// Size of the sampler array combined with direct texture descriptors. Zero when unused.
    uint32_t runtime_sampler_count{};
    bool runtime_samplers_linked{};
    static constexpr size_t MAX_INDIRECT_CBUFS{14};
    static constexpr size_t MAX_CBUFS{18};
    /// Switch 2 programs take their storage buffers from raw pointers, as many as they read:
    /// Ocarina of Time's foliage culling binds 37.
    static constexpr size_t MAX_SSBOS{64};
    static constexpr size_t NUM_NVN_STORAGE_BUFFERS{16};
    static constexpr uint32_t NVN_STORAGE_BUFFER_DESCRIPTOR_SIZE{0x10};
    static constexpr uint32_t NVN_STORAGE_BUFFER_CBUF_INDEX{0};

    bool is_task{}; ///< Switch 2 task program (Stage::Task)
    bool is_mesh{}; ///< Switch 2 mesh program (Stage::Mesh)
    bool uses_workgroup_id{};
    bool uses_local_invocation_id{};
    bool uses_invocation_id{};
    bool uses_invocation_info{};
    bool uses_sample_id{};
    bool uses_is_helper_invocation{};
    bool uses_subgroup_invocation_id{};
    bool uses_subgroup_shuffles{};
    std::array<bool, 30> uses_patches{};

    std::array<Interpolation, 32> interpolation{};
    VaryingState loads;
    VaryingState stores;
    /// The stores mask right after the header's output map replaced it, before direct stores are
    /// added back: what an indexed attribute store may write. The backend reads its position,
    /// generics and clip distances.
    VaryingState indexed_stores;
    VaryingState passthrough;

    std::map<IR::Attribute, IR::Attribute> legacy_stores_mapping;

    bool loads_indexed_attributes{};

    std::array<bool, 8> stores_frag_color{};
    std::array<bool, 8> stores_frag_alpha{};
    bool stores_sample_mask{};
    bool stores_frag_depth{};

    bool stores_tess_level_outer{};
    bool stores_tess_level_inner{};

    bool stores_indexed_attributes{};

    bool stores_global_memory{};
    bool uses_local_memory{};

    bool uses_fp16{};
    bool uses_fp64{};
    bool uses_fp16_denorms_flush{};
    bool uses_fp16_denorms_preserve{};
    /// fp16 <-> fp32 conversions that must keep fp16 denormals (no FTZ requested).
    bool uses_fp16_denorm_conversions{};
    bool uses_fp32_denorms_flush{};
    bool uses_fp32_denorms_preserve{};
    bool uses_int8{};
    bool uses_int16{};
    bool uses_int64{};
    bool uses_image_1d{};
    bool uses_sampled_1d{};
    bool uses_sparse_residency{};
    bool uses_demote_to_helper_invocation{};
    bool uses_subgroup_vote{};
    bool uses_subgroup_mask{};
    bool uses_fswzadd{};
    bool uses_half_matrix{};
    bool uses_derivatives{};
    bool uses_typeless_image_reads{};
    bool uses_typeless_image_writes{};
    bool uses_image_buffers{};
    bool uses_shared_increment{};
    bool uses_shared_decrement{};
    bool uses_global_increment{};
    bool uses_global_decrement{};
    bool uses_atomic_f32_add{};
    bool uses_atomic_f16x2_add{};
    bool uses_atomic_f16x2_min{};
    bool uses_atomic_f16x2_max{};
    bool uses_atomic_f32x2_add{};
    bool uses_atomic_f32x2_min{};
    bool uses_atomic_f32x2_max{};
    bool uses_atomic_s32_min{};
    bool uses_atomic_s32_max{};
    bool uses_int64_bit_atomics{};
    bool uses_global_memory{};
    bool uses_atomic_image_u32{};
    bool uses_shadow_lod{};
    bool uses_rescaling_uniform{};
    bool uses_cbuf_indirect{};
    bool uses_render_area{};

    IR::Type used_constant_buffer_types{};
    IR::Type used_storage_buffer_types{};
    IR::Type used_indirect_cbuf_types{};

    uint32_t constant_buffer_mask{};
    std::array<uint32_t, MAX_CBUFS> constant_buffer_used_sizes{};
    uint32_t nvn_buffer_base{};
    std::bitset<NUM_NVN_STORAGE_BUFFERS> nvn_buffer_used{};

    /// Storage buffers holding the pointers that global memory instructions dereference; the
    /// pointer windows, the last storage buffers, cover what they point to
    boost::container::static_vector<PointerTableDescriptor, 4> pointer_table_descriptors;
    bool uses_pointer_windows{};
    /// The storage buffers carry no size word: an address belongs to the one whose base is the
    /// closest at or below it
    bool native_global_bounds{};

    bool requires_layer_emulation{};
    IR::Attribute emulated_layer{};

    uint32_t used_clip_distances{};

    /// Color attachments read as input attachments by the pixel local texture reads
    uint32_t input_attachment_mask{};

    boost::container::static_vector<ConstantBufferDescriptor, MAX_CBUFS>
        constant_buffer_descriptors;
    boost::container::static_vector<StorageBufferDescriptor, MAX_SSBOS> storage_buffers_descriptors;
    TextureBufferDescriptors texture_buffer_descriptors;
    ImageBufferDescriptors image_buffer_descriptors;
    TextureDescriptors texture_descriptors;
    ImageDescriptors image_descriptors;
};

/// Drops the pointer windows, the last storage buffers, for a program run where the host binds none
inline void DropPointerWindows(Info& info) {
    boost::container::static_vector<StorageBufferDescriptor, Info::MAX_SSBOS>& descs{
        info.storage_buffers_descriptors};
    while (!descs.empty() && descs.back().is_pointer_window) {
        descs.pop_back();
    }
    info.pointer_table_descriptors.clear();
    info.uses_pointer_windows = false;
}

inline uint32_t NvnStorageBufferOffset(const Info& info, size_t nvn_index) {
    return info.nvn_buffer_base +
           static_cast<uint32_t>(nvn_index) * Info::NVN_STORAGE_BUFFER_DESCRIPTOR_SIZE;
}

inline bool IsUsedNvnStorageBufferDescriptor(const Info& info,
                                             const StorageBufferDescriptor& desc) {
    if (desc.cbuf_index != Info::NVN_STORAGE_BUFFER_CBUF_INDEX ||
        desc.cbuf_offset < info.nvn_buffer_base) {
        return false;
    }
    const uint32_t relative_offset{desc.cbuf_offset - info.nvn_buffer_base};
    if (relative_offset % Info::NVN_STORAGE_BUFFER_DESCRIPTOR_SIZE != 0) {
        return false;
    }
    const size_t nvn_index{relative_offset / Info::NVN_STORAGE_BUFFER_DESCRIPTOR_SIZE};
    return nvn_index < info.nvn_buffer_used.size() && info.nvn_buffer_used[nvn_index];
}

template <typename Descriptors>
uint32_t NumDescriptors(const Descriptors& descriptors) {
    uint32_t num{};
    for (const auto& desc : descriptors) {
        num += desc.count;
    }
    return num;
}

} // namespace Shader
