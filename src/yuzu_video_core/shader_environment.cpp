// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/shader_profile_sph.h"
#include "yuzu_video_core/shader_profile_hash.h"
#include <algorithm>
#include <atomic>
#include <boost/container/static_vector.hpp>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include "yuzu_video_core/pipeline_cache_store.h"
#include <utility>

#include "yuzu_common/assert_format.h"
#include "common/cityhash.h"
#include "yuzu_video_core/address_types.h"
#include <array>
#include <cstdint>
#include "common/div_ceil.h"
#include "yuzu_common/fs/fs.h"
#include "yuzu_common/fs/path_util.h"
#include "yuzu_common/logging/log.h"
#include "common/polyfill_ranges.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ampere/program_address_map.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/shader_environment.h"
#include "yuzu_video_core/switch2.h"
#include "yuzu_video_core/texture_cache/format_lookup_table.h"
#include "yuzu_video_core/textures/texture.h"

namespace VideoCommon {

constexpr std::array<char, 8> MAGIC_NUMBER{'y', 'u', 'z', 'u', 'c', 'a', 'c', 'h'};

constexpr size_t INST_SIZE = sizeof(uint64_t);

using Maxwell = Tegra::Engines::Maxwell3D::Regs;

static uint64_t MakeCbufKey(uint32_t index, uint32_t offset) {
    return (static_cast<uint64_t>(index) << 32) | offset;
}

// Reserved keys outside the guest address space; they keep the cache layout unchanged.
constexpr uint64_t POOL_TEXTURES_KEY = (uint64_t{UINT32_MAX} << 32) | (UINT32_MAX - 1);
constexpr uint64_t POOL_SAMPLERS_KEY = (uint64_t{UINT32_MAX} << 32) | (UINT32_MAX - 2);
constexpr uint32_t POOL_LINKED_SAMPLERS_BIT = 1U << 31;

// Reserved bank for what a converted Switch 2 program needs beyond the Maxwell layout. Older
// readers never ask for these keys; a native program written without them is not stored.
constexpr uint32_t NATIVE_BANK = UINT32_MAX - 2;
constexpr uint32_t NATIVE_PROGRAM = 0;
constexpr uint32_t NATIVE_LOCAL_HIGH_SIZE = 1;
constexpr uint32_t NATIVE_MESH_REGISTERS = 2; // 3 words
constexpr uint32_t NATIVE_MESH_HEADER = 8;    // sizeof(ProgramHeader) / 4 words
constexpr uint64_t NativeKey(uint32_t index) {
    return (uint64_t{NATIVE_BANK} << 32) | index;
}

// Answers to the questions whether a constant buffer holds a mapped pointer. Bank: the prefix,
// the constant buffer (5 bits) and the offset in it (17 bits); key offset: the offset in the
// table that pointer points to, or UINT32_MAX for the pointer itself. A constant buffer holds at
// most 0x1FFFF bytes, so every larger offset is answered no and they can share one key.
constexpr uint32_t POINTER_BANKS = 0xFE000000;
constexpr uint32_t POINTER_MAX_OFFSET = 0x1FFFF;
static uint64_t PointerKey(uint32_t cbuf_index, uint32_t cbuf_offset, uint32_t indirect_offset) {
    ASSERT(cbuf_index < 32);
    const uint32_t offset = std::min(cbuf_offset, POINTER_MAX_OFFSET);
    return (uint64_t{POINTER_BANKS | (cbuf_index << 17) | offset} << 32) | indirect_offset;
}

Shader::TexturePoolInfo GraphicsTexturePoolInfo(const IR::ResourceTablesBlock& block) {
    const uint32_t num_textures = std::min(block.last_image + 1U, 1U << 20);
    const bool linked = block.linked_samplers != 0;
    return {
        .num_textures = num_textures,
        .num_samplers = linked ? num_textures : std::min(block.last_sampler + 1U, 1U << 12),
        .linked_samplers = linked,
    };
}

Shader::TexturePoolInfo ComputeTexturePoolInfo(const IR::ComputeCommand& command) {
    return {
        .num_textures = command.texture_table_size,
        .num_samplers = command.sampler_table_size,
        .linked_samplers = command.linked_samplers,
    };
}

// NVIDIA GPUs give a thread at most 512 KiB of local memory, Maxwell and Ampere alike.
// A larger size is garbage, and declaring it would make a huge private array.
constexpr uint64_t MAX_LOCAL_MEMORY_SIZE = 512 * 1024;

static uint32_t ClampLocalMemorySize(uint64_t size) {
    if (size <= MAX_LOCAL_MEMORY_SIZE) {
        return static_cast<uint32_t>(size);
    }
    static std::atomic_bool warned{};
    if (!warned.exchange(true, std::memory_order_relaxed)) {
        LOG_WARNING(HW_GPU, "Shader local memory size 0x{:x} is too large, using 0x{:x}", size,
                    MAX_LOCAL_MEMORY_SIZE);
    }
    return static_cast<uint32_t>(MAX_LOCAL_MEMORY_SIZE);
}

static uint32_t CbufSizeQueryMask(const std::unordered_map<uint64_t, uint32_t>& values) {
    const bool uses_texture_pool = values.contains(POOL_TEXTURES_KEY) ||
                                   values.contains(MakeCbufKey(UINT32_MAX, UINT32_MAX));
    uint32_t mask{uses_texture_pool ? TEXTURE_POOL_SIZE_BIT : 0U};
    for (const auto& [key, value] : values) {
        const uint32_t bank = static_cast<uint32_t>(key >> 32);
        if (static_cast<uint32_t>(key) == UINT32_MAX && bank < 32) {
            mask |= 1U << bank;
        }
    }
    return mask;
}

uint32_t GenericEnvironment::CbufSizeMask() const noexcept {
    return CbufSizeQueryMask(cbuf_values);
}

uint32_t FileEnvironment::CbufSizeMask() const noexcept {
    return CbufSizeQueryMask(cbuf_values);
}

// Unlike NumSamples, an unknown mode is not fatal: the shader then sees one sample.
static uint32_t ConvertTextureSamples(const std::optional<Tegra::Texture::TICEntry>& entry) {
    if (!entry) {
        return 1;
    }
    switch (entry->msaa_mode) {
    case Tegra::Texture::MsaaMode::Msaa2x1:
    case Tegra::Texture::MsaaMode::Msaa2x1_D3D:
        return 2;
    case Tegra::Texture::MsaaMode::Msaa2x2:
    case Tegra::Texture::MsaaMode::Msaa2x2_VC4:
    case Tegra::Texture::MsaaMode::Msaa2x2_VC12:
        return 4;
    case Tegra::Texture::MsaaMode::Msaa4x2:
    case Tegra::Texture::MsaaMode::Msaa4x2_D3D:
    case Tegra::Texture::MsaaMode::Msaa4x2_VC8:
    case Tegra::Texture::MsaaMode::Msaa4x2_VC24:
        return 8;
    case Tegra::Texture::MsaaMode::Msaa4x4:
        return 16;
    default:
        return 1;
    }
}

static Shader::TextureType ConvertTextureType(
    const std::optional<Tegra::Texture::TICEntry>& optional_entry) {
    if (!optional_entry) {
        return Shader::TextureType::Color2D;
    }
    const Tegra::Texture::TICEntry& entry{*optional_entry};
    switch (entry.texture_type) {
    case Tegra::Texture::TextureType::Texture1D:
        return Shader::TextureType::Color1D;
    case Tegra::Texture::TextureType::Texture2D:
    case Tegra::Texture::TextureType::Texture2DNoMipmap:
        return entry.normalized_coords ? Shader::TextureType::Color2D
                                       : Shader::TextureType::Color2DRect;
    case Tegra::Texture::TextureType::Texture3D:
        return Shader::TextureType::Color3D;
    case Tegra::Texture::TextureType::TextureCubemap:
        return Shader::TextureType::ColorCube;
    case Tegra::Texture::TextureType::Texture1DArray:
        return Shader::TextureType::ColorArray1D;
    case Tegra::Texture::TextureType::Texture2DArray:
        return Shader::TextureType::ColorArray2D;
    case Tegra::Texture::TextureType::Texture1DBuffer:
        return Shader::TextureType::Buffer;
    case Tegra::Texture::TextureType::TextureCubeArray:
        return Shader::TextureType::ColorArrayCube;
    default:
        UNIMPLEMENTED();
        return Shader::TextureType::Color2D;
    }
}

static Shader::TexturePixelFormat ConvertTexturePixelFormat(
    const std::optional<Tegra::Texture::TICEntry>& optional_entry) {
    if (!optional_entry) {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    const Tegra::Texture::TICEntry& entry{*optional_entry};
    return static_cast<Shader::TexturePixelFormat>(
        PixelFormatFromTextureInfo(entry.format, entry.r_type, entry.g_type, entry.b_type,
                                   entry.a_type, entry.srgb_conversion));
}

static Shader::TextureNumericType ConvertTextureNumericType(
    const std::optional<Tegra::Texture::TICEntry>& entry) {
    const VideoCore::Surface::PixelFormat format =
        static_cast<VideoCore::Surface::PixelFormat>(ConvertTexturePixelFormat(entry));
    if (!VideoCore::Surface::IsPixelFormatInteger(format)) {
        return Shader::TextureNumericType::Float;
    }
    return VideoCore::Surface::IsPixelFormatSignedInteger(format)
               ? Shader::TextureNumericType::SignedInt
               : Shader::TextureNumericType::UnsignedInt;
}

static std::string_view StageToPrefix(Shader::Stage stage) {
    switch (stage) {
    case Shader::Stage::VertexB:
        return "VB";
    case Shader::Stage::TessellationControl:
        return "TC";
    case Shader::Stage::TessellationEval:
        return "TE";
    case Shader::Stage::Geometry:
        return "GS";
    case Shader::Stage::Fragment:
        return "FS";
    case Shader::Stage::Compute:
        return "CS";
    case Shader::Stage::VertexA:
        return "VA";
    case Shader::Stage::Task:
        return "TS";
    case Shader::Stage::Mesh:
        return "MS";
    default:
        return "UK";
    }
}

static void DumpImpl(uint64_t pipeline_hash, uint64_t shader_hash, std::span<const uint64_t> code,
                     [[maybe_unused]] uint32_t read_highest, [[maybe_unused]] uint32_t read_lowest,
                     uint32_t initial_offset, Shader::Stage stage) {
    const std::filesystem::path shader_dir{Common::FS::GetYuzuPath(Common::FS::YuzuPath::DumpDir)};
    const std::filesystem::path base_dir{shader_dir / "shaders"};
    if (!Common::FS::CreateDir(shader_dir) || !Common::FS::CreateDir(base_dir)) {
        LOG_ERROR(Common_Filesystem, "Failed to create shader dump directories");
        return;
    }
    const std::string_view prefix = StageToPrefix(stage);
    const std::filesystem::path name{base_dir /
                    fmt::format("{:016x}_{}_{:016x}.ash", pipeline_hash, prefix, shader_hash)};
    std::fstream shader_file(name, std::ios::out | std::ios::binary);
    ASSERT(initial_offset % sizeof(uint64_t) == 0);
    const size_t jump_index = initial_offset / sizeof(uint64_t);
    const size_t code_size = code.size_bytes() - initial_offset;
    shader_file.write(reinterpret_cast<const char*>(&code[jump_index]), code_size);

    // + 1 instruction, due to the fact that we skip the final self branch instruction in the code,
    // but we need to consider it for padding, otherwise nvdisasm rages.
    const size_t padding_needed = (32 - ((code_size + INST_SIZE) % 32)) % 32;
    for (size_t i = 0; i < INST_SIZE + padding_needed; i++) {
        shader_file.put(0);
    }
}

GenericEnvironment::GenericEnvironment(Tegra::MemoryManager& gpu_memory_, GPUVAddr program_base_,
                                       uint32_t start_address_)
    : gpu_memory{&gpu_memory_}, program_base{program_base_} {
    start_address = start_address_;
}

GenericEnvironment::~GenericEnvironment() = default;

uint32_t GenericEnvironment::TextureBoundBuffer() const {
    return texture_bound;
}

uint32_t GenericEnvironment::LocalMemorySize() const {
    return local_memory_size;
}

uint32_t GenericEnvironment::SharedMemorySize() const {
    return shared_memory_size;
}

std::array<uint32_t, 3> GenericEnvironment::WorkgroupSize() const {
    return workgroup_size;
}

uint64_t GenericEnvironment::ReadInstruction(uint32_t address) {
    read_lowest = std::min(read_lowest, address);
    read_highest = std::max(read_highest, address);

    if (address >= cached_lowest &&
        address <= cached_highest) {
        return Code()[(address - cached_lowest) / INST_SIZE];
    }
    if (frozen) {
        throw Shader::LogicError("Frozen shader environment requested uncached instruction 0x{:x}",
                                 address);
    }
    const GPUVAddr guest_address = program_base + address;
    const uint8_t* instruction = gpu_memory->GetPointer(guest_address);
    if (!instruction) {
        // A queued draw may still be analyzing a shader when its guest mappings are removed.
        // Returning zero here would let the control-flow walk keep looking for a branch.
        throw Shader::RuntimeError("Shader instruction is no longer mapped at 0x{:x}", guest_address);
    }
    has_unbound_instructions = true;
    if (gpu_memory->IsGranularRange(guest_address, sizeof(uint64_t))) {
        uint64_t value;
        std::memcpy(&value, instruction, sizeof(value));
        return value;
    }
    if (!gpu_memory->GetPointer(guest_address + sizeof(uint64_t) - 1)) {
        throw Shader::RuntimeError("Shader instruction is no longer mapped at 0x{:x}", guest_address);
    }
    return gpu_memory->Read<uint64_t>(guest_address);
}

uint32_t GenericEnvironment::TranslateProgramAddress(uint32_t address) const {
    if (!native_program) {
        return address;
    }
    const std::optional<uint32_t> translated = Shader::Ampere::NativeProgramAddress(Code(), address);
    if (!translated) {
        throw Shader::RuntimeError("Invalid indirect branch target 0x{:x}", address);
    }
    return *translated;
}

void GenericEnvironment::SetNativeProgram(std::shared_ptr<const NativeProgram> program) {
    native_program = std::move(program);
    shared_code = native_program->code;
    start_address = 0;
    cached_lowest = 0;
    cached_highest = static_cast<uint32_t>(native_program->CodeBytes() - INST_SIZE);
    is_proprietary_driver = true;
    if (native_program->texture_bound) {
        texture_bound = *native_program->texture_bound;
    }
}

bool GenericEnvironment::IsMappedPointer(const Tegra::MemoryManager& gpu_memory, uint64_t value) {
    return value != 0 && gpu_memory.IsWithinGPUAddressRange(value) &&
           gpu_memory.IsFullyMappedRange(value, 1);
}

std::optional<uint64_t> GenericEnvironment::Analyze() {
    const std::optional<uint64_t> size{TryFindSize()};
    if (!size) {
        return std::nullopt;
    }
    cached_lowest = start_address;
    cached_highest = start_address + static_cast<uint32_t>(*size);
    return Common::CityHash64(reinterpret_cast<const char*>(code.data()), *size);
}

void GenericEnvironment::SetCachedSize(size_t size_bytes) {
    if (native_program) {
        return;
    }
    cached_lowest = start_address;
    ASSERT(size_bytes >= INST_SIZE && size_bytes % INST_SIZE == 0);
    cached_highest = start_address + static_cast<uint32_t>(size_bytes - INST_SIZE);
    code.resize(CachedSizeWords());
    gpu_memory->ReadBlock(program_base + cached_lowest, code.data(), code.size() * sizeof(uint64_t));
}

void GenericEnvironment::SetCachedCode(std::shared_ptr<const std::vector<uint64_t>> code_,
                                       size_t size_bytes) {
    if (native_program) {
        return;
    }
    cached_lowest = start_address;
    ASSERT(size_bytes >= INST_SIZE && size_bytes % INST_SIZE == 0);
    cached_highest = start_address + static_cast<uint32_t>(size_bytes - INST_SIZE);
    shared_code = std::move(code_);
}

std::shared_ptr<const std::vector<uint64_t>> GenericEnvironment::ShareCachedCode(size_t size_bytes) {
    // size_bytes includes the final instruction. Share exactly this range
    // until ShaderCache invalidates this ShaderInfo.
    SetCachedSize(size_bytes);
    shared_code = std::make_shared<const std::vector<uint64_t>>(std::move(code));
    return shared_code;
}

size_t GenericEnvironment::CachedSizeWords() const noexcept {
    return CachedSizeBytes() / INST_SIZE;
}

size_t GenericEnvironment::CachedSizeBytes() const noexcept {
    return static_cast<size_t>(cached_highest) - cached_lowest + INST_SIZE;
}

size_t GenericEnvironment::ReadSizeBytes() const noexcept {
    return read_highest - read_lowest + INST_SIZE;
}

bool GenericEnvironment::CanBeSerialized() const noexcept {
    return !has_unbound_instructions;
}

uint64_t GenericEnvironment::CalculateHash() const {
    const size_t size{ReadSizeBytes()};
    const std::unique_ptr<char[]> data{std::make_unique<char[]>(size)};
    gpu_memory->ReadBlock(program_base + read_lowest, data.get(), size);
    return Common::CityHash64(data.get(), size);
}

void GenericEnvironment::Dump(uint64_t pipeline_hash, uint64_t shader_hash) {
    DumpImpl(pipeline_hash, shader_hash, Code(), read_highest, read_lowest, initial_offset, stage);
}

void GenericEnvironment::Serialize(std::ostream& file) const {
    const uint64_t code_size{static_cast<uint64_t>(CachedSizeBytes())};
    const uint64_t num_texture_types{static_cast<uint64_t>(texture_types.size())};
    const uint64_t num_texture_pixel_formats{static_cast<uint64_t>(texture_pixel_formats.size())};
    // A converted program also stores its own facts under reserved keys
    std::unordered_map<uint64_t, uint32_t> native_values;
    if (native_program) {
        native_values = cbuf_values;
        // 2: the code is the program's own Ampere instructions
        native_values[NativeKey(NATIVE_PROGRAM)] = native_program->ampere_code ? 2 : 1;
        native_values[NativeKey(NATIVE_LOCAL_HIGH_SIZE)] = LocalMemoryHighSize();
        if (stage == Shader::Stage::Task || stage == Shader::Stage::Mesh) {
            for (uint32_t i = 0; i < mesh_registers.size(); ++i) {
                native_values[NativeKey(NATIVE_MESH_REGISTERS + i)] = mesh_registers[i];
            }
            std::array<uint32_t, sizeof(Shader::ProgramHeader) / sizeof(uint32_t)> header;
            std::memcpy(header.data(), &mesh_primitive_header, sizeof(header));
            for (uint32_t i = 0; i < header.size(); ++i) {
                native_values[NativeKey(NATIVE_MESH_HEADER + i)] = header[i];
            }
        }
    }
    const std::unordered_map<uint64_t, uint32_t>& stored_values = native_program ? native_values : cbuf_values;
    const uint64_t num_cbuf_values{static_cast<uint64_t>(stored_values.size())};
    const uint64_t num_cbuf_replacement_values{static_cast<uint64_t>(cbuf_replacements.size())};

    file.write(reinterpret_cast<const char*>(&code_size), sizeof(code_size))
        .write(reinterpret_cast<const char*>(&num_texture_types), sizeof(num_texture_types))
        .write(reinterpret_cast<const char*>(&num_texture_pixel_formats),
               sizeof(num_texture_pixel_formats))
        .write(reinterpret_cast<const char*>(&num_cbuf_values), sizeof(num_cbuf_values))
        .write(reinterpret_cast<const char*>(&num_cbuf_replacement_values),
               sizeof(num_cbuf_replacement_values))
        .write(reinterpret_cast<const char*>(&local_memory_size), sizeof(local_memory_size))
        .write(reinterpret_cast<const char*>(&texture_bound), sizeof(texture_bound))
        .write(reinterpret_cast<const char*>(&start_address), sizeof(start_address))
        .write(reinterpret_cast<const char*>(&cached_lowest), sizeof(cached_lowest))
        .write(reinterpret_cast<const char*>(&cached_highest), sizeof(cached_highest))
        .write(reinterpret_cast<const char*>(&viewport_transform_state),
               sizeof(viewport_transform_state))
        .write(reinterpret_cast<const char*>(&stage), sizeof(stage))
        .write(reinterpret_cast<const char*>(Code().data()), code_size);
    for (const auto& [key, type] : texture_types) {
        file.write(reinterpret_cast<const char*>(&key), sizeof(key))
            .write(reinterpret_cast<const char*>(&type), sizeof(type));
    }
    for (const auto& [key, format] : texture_pixel_formats) {
        file.write(reinterpret_cast<const char*>(&key), sizeof(key))
            .write(reinterpret_cast<const char*>(&format), sizeof(format));
    }
    for (const auto& [key, type] : stored_values) {
        file.write(reinterpret_cast<const char*>(&key), sizeof(key))
            .write(reinterpret_cast<const char*>(&type), sizeof(type));
    }
    for (const auto& [key, type] : cbuf_replacements) {
        file.write(reinterpret_cast<const char*>(&key), sizeof(key))
            .write(reinterpret_cast<const char*>(&type), sizeof(type));
    }
    if (stage == Shader::Stage::Compute) {
        file.write(reinterpret_cast<const char*>(&workgroup_size), sizeof(workgroup_size))
            .write(reinterpret_cast<const char*>(&shared_memory_size), sizeof(shared_memory_size));
    } else {
        file.write(reinterpret_cast<const char*>(&sph), sizeof(sph));
        if (stage == Shader::Stage::Geometry) {
            file.write(reinterpret_cast<const char*>(&gp_passthrough_mask),
                       sizeof(gp_passthrough_mask));
        }
    }
}

std::optional<uint64_t> GenericEnvironment::TryFindSize() {
    static constexpr size_t BLOCK_SIZE = 0x1000;
    // Control flow analysis refuses a program past the same size.
    static constexpr size_t MAXIMUM_SIZE = Shader::MAX_PROGRAM_SIZE;

    static constexpr uint64_t SELF_BRANCH_A = 0xE2400FFFFF87000FULL;
    static constexpr uint64_t SELF_BRANCH_B = 0xE2400FFFFF07000FULL;

    GPUVAddr guest_addr{program_base + start_address};
    size_t offset{0};
    size_t size{BLOCK_SIZE};
    while (size <= MAXIMUM_SIZE) {
        code.resize(size / INST_SIZE);
        uint64_t* const data = code.data() + offset / INST_SIZE;
        gpu_memory->ReadBlock(guest_addr, data, BLOCK_SIZE);
        for (size_t index = 0; index < BLOCK_SIZE; index += INST_SIZE) {
            const uint64_t inst = data[index / INST_SIZE];
            if (inst == SELF_BRANCH_A || inst == SELF_BRANCH_B) {
                return offset + index;
            }
        }
        guest_addr += BLOCK_SIZE;
        size += BLOCK_SIZE;
        offset += BLOCK_SIZE;
    }
    return std::nullopt;
}

std::optional<Tegra::Texture::TICEntry> GenericEnvironment::ReadTextureInfo(
    GPUVAddr tic_addr, uint32_t tic_limit, bool via_header_index, uint32_t raw) {
    const std::pair<uint32_t, uint32_t> handle{Tegra::Texture::TexturePair(raw, via_header_index)};
    if (handle.first > tic_limit) {
        // Games leave unused sampler slots with an invalid handle, such as 0xFFFFFFFF
        LOG_DEBUG(HW_GPU, "Invalid texture handle=0x{:08x}", raw);
        return std::nullopt;
    }
    const GPUVAddr descriptor_addr{tic_addr + handle.first * sizeof(Tegra::Texture::TICEntry)};
    Tegra::Texture::TICEntry entry;
    gpu_memory->ReadBlock(descriptor_addr, &entry, sizeof(entry));
    if (entry.raw == decltype(entry.raw){}) {
        // Empty null texture descriptor (handle 0 in NVN): compile as a 2D texture, not 1D.
        return std::nullopt;
    }
    return entry;
}

GraphicsEnvironment::GraphicsEnvironment(Tegra::Engines::Maxwell3D& maxwell3d_,
                                         Tegra::MemoryManager& gpu_memory_,
                                         Maxwell::ShaderType program, const IR::DrawBlocks& draw,
                                         GPUVAddr program_base_,
                                         uint32_t start_address_,
                                         std::shared_ptr<const std::vector<uint64_t>> cached_code,
                                         size_t cached_size,
                                         std::shared_ptr<const NativeProgram> native)
    : GenericEnvironment{gpu_memory_, program_base_, start_address_},
      tables{*draw.resource_tables}, viewport_transform{draw.viewports->whole_render_area == 0},
      maxwell3d{&maxwell3d_} {
    if (native) {
        std::memcpy(&sph, native->code->data(), sizeof(sph));
    } else if (cached_code && cached_code->size() * sizeof(uint64_t) >= sizeof(sph)) {
        // ShaderCache owns validated immutable bytecode. Re-reading its header
        // through ReadBlock could synchronize guest memory on every variant.
        std::memcpy(&sph, cached_code->data(), sizeof(sph));
        SetCachedCode(std::move(cached_code), cached_size);
    } else {
        gpu_memory->ReadBlock(program_base + start_address, &sph, sizeof(sph));
        if (cached_code) {
            SetCachedCode(std::move(cached_code), cached_size);
        }
    }
    initial_offset = sizeof(sph);
    gp_passthrough_mask = tables.passthrough_mask;
    switch (program) {
    case Maxwell::ShaderType::VertexA:
        stage = Shader::Stage::VertexA;
        stage_index = 0;
        break;
    case Maxwell::ShaderType::VertexB:
        stage = Shader::Stage::VertexB;
        stage_index = 0;
        break;
    case Maxwell::ShaderType::TessellationInit:
        stage = Shader::Stage::TessellationControl;
        stage_index = 1;
        break;
    case Maxwell::ShaderType::Tessellation:
        stage = Shader::Stage::TessellationEval;
        stage_index = 2;
        break;
    case Maxwell::ShaderType::Geometry:
        stage = Shader::Stage::Geometry;
        stage_index = 3;
        break;
    case Maxwell::ShaderType::Pixel:
        stage = Shader::Stage::Fragment;
        stage_index = 4;
        break;
    default:
        ASSERT_MSG(false, "Invalid program={}", program);
        break;
    }
    if (native && maxwell3d->regs.IsMeshEnabled() &&
        (program == Maxwell::ShaderType::VertexB || program == Maxwell::ShaderType::Tessellation)) {
        const Maxwell& regs = maxwell3d->regs;
        const bool has_task = regs.IsShaderConfigEnabled(Maxwell::ShaderType::Tessellation);
        stage = program == Maxwell::ShaderType::VertexB && has_task ? Shader::Stage::Task
                                                                    : Shader::Stage::Mesh;
        mesh_registers = {regs.reg_array[Maxwell::MeshShaderA], regs.reg_array[Maxwell::MeshShaderB],
                          regs.reg_array[Maxwell::MeshInitShader]};
        if (stage == Shader::Stage::Mesh && regs.IsShaderConfigEnabled(Maxwell::ShaderType::Geometry)) {
            const Maxwell::Pipeline& geometry =
                regs.pipelines[static_cast<size_t>(Maxwell::ShaderType::Geometry)];
            gpu_memory->ReadBlock(geometry.NativeAddress(), &mesh_primitive_header,
                                  sizeof(mesh_primitive_header));
        }
    }
    local_memory_size = ClampLocalMemorySize(sph.LocalMemorySize() +
                                             uint64_t{sph.common3.shader_local_memory_crs_size});
    texture_bound = tables.texture_buffer_index;
    is_proprietary_driver = texture_bound == 2;
    if (native) {
        SetNativeProgram(std::move(native));
    }
    has_hle_engine_state =
        maxwell3d->engine_state == Tegra::Engines::Maxwell3D::EngineHint::OnHLEMacro;
}

uint32_t GraphicsEnvironment::ReadCbufSize(uint32_t cbuf_index) {
    const uint32_t size = snapshot
        ? (snapshot->constant_buffers[stage_index][cbuf_index].enabled
               ? snapshot->constant_buffers[stage_index][cbuf_index].size : 0)
        : (maxwell3d->state.shader_stages[stage_index].const_buffers[cbuf_index].enabled
               ? maxwell3d->state.shader_stages[stage_index].const_buffers[cbuf_index].size : 0);
    // Reserved offset outside the guest address space; keeps cache layout unchanged.
    if (recording_queries) cbuf_values.emplace(MakeCbufKey(cbuf_index, UINT32_MAX), size);
    return size;
}

namespace {
// Compares guest memory with a previous copy without allocating.
bool GuestMemoryEquals(Tegra::MemoryManager& gpu_memory, GPUVAddr address, const void* data,
                       size_t size) {
    std::array<uint8_t, 4096> chunk;
    const uint8_t* expected = static_cast<const uint8_t*>(data);
    for (size_t offset = 0; offset < size; offset += chunk.size()) {
        const size_t chunk_size = std::min(chunk.size(), size - offset);
        gpu_memory.ReadBlockUnsafe(address + offset, chunk.data(), chunk_size);
        if (std::memcmp(chunk.data(), expected + offset, chunk_size) != 0) {
            return false;
        }
    }
    return true;
}

// A bound constant buffer can extend past the memory mapped behind it. Read only the
// backed pages and zero the rest, as a synchronous read of those offsets returns zero.
void ReadBackedBlock(Tegra::MemoryManager& gpu_memory, GPUVAddr address, uint8_t* dest,
                     size_t size) {
    constexpr size_t page_size = 4096;
    size_t offset = 0;
    while (offset < size) {
        const bool backed = gpu_memory.GetPointer(address + offset) != nullptr;
        size_t run = 0;
        do {
            const GPUVAddr page_addr = address + offset + run;
            run += std::min(size - offset - run,
                            page_size - static_cast<size_t>(page_addr & (page_size - 1)));
        } while (offset + run < size &&
                 (gpu_memory.GetPointer(address + offset + run) != nullptr) == backed);
        if (backed) {
            gpu_memory.ReadBlockUnsafe(address + offset, dest + offset, run);
        } else {
            std::memset(dest + offset, 0, run);
        }
        offset += run;
    }
}

Shader::ReplaceConstant ToReplaceConstant(Tegra::Engines::Maxwell3D::HLEReplacementAttributeType name) {
    switch (name) {
    case Tegra::Engines::Maxwell3D::HLEReplacementAttributeType::BaseVertex:
        return Shader::ReplaceConstant::BaseVertex;
    case Tegra::Engines::Maxwell3D::HLEReplacementAttributeType::BaseInstance:
        return Shader::ReplaceConstant::BaseInstance;
    case Tegra::Engines::Maxwell3D::HLEReplacementAttributeType::DrawID:
        return Shader::ReplaceConstant::DrawID;
    default:
        UNREACHABLE();
    }
}
} // namespace

std::shared_ptr<const GraphicsEnvironment::Snapshot> GraphicsEnvironment::CaptureSnapshot(
    Tegra::Engines::Maxwell3D& maxwell3d, Tegra::MemoryManager& gpu_memory,
    const IR::DrawBlocks& draw, uint32_t active_stage_mask, SnapshotCache& cache) {
    const IR::ResourceTablesBlock& tables = *draw.resource_tables;
    constexpr size_t MaxConstantBufferSnapshotBytes = 16 * 1024 * 1024;
    constexpr size_t MaxTextureSnapshotBytes = 16 * 1024 * 1024;
    Snapshot layout;
    struct Copy {
        GPUVAddr address;
        size_t size;
        size_t offset;
    };
    boost::container::static_vector<Copy, Maxwell::MaxShaderStage * Maxwell::MaxConstBuffers> copies;
    size_t total_cbuf_size{};
    for (size_t stage_index = 0; stage_index < maxwell3d.state.shader_stages.size(); ++stage_index) {
        if ((active_stage_mask & (1U << stage_index)) == 0) {
            continue;
        }
        const Tegra::Engines::Maxwell3D::State::ShaderStageInfo& stage = maxwell3d.state.shader_stages[stage_index];
        for (size_t index = 0; index < stage.const_buffers.size(); ++index) {
            const Tegra::Engines::ConstBufferInfo& cbuf = stage.const_buffers[index];
            Snapshot::ConstantBuffer& dest = layout.constant_buffers[stage_index][index];
            dest.enabled = cbuf.enabled;
            dest.size = cbuf.size;
            if (!cbuf.enabled || cbuf.size == 0) {
                continue;
            }
            const size_t size = static_cast<size_t>(cbuf.size) + sizeof(uint32_t) - 1;
            // Games commonly bind the same constants to multiple shader stages.
            const boost::container::static_vector<Copy, Maxwell::MaxShaderStage * Maxwell::MaxConstBuffers>::iterator it = std::ranges::find_if(copies, [&](const Copy& copy) {
                return copy.address == cbuf.address && copy.size >= size;
            });
            if (it != copies.end()) {
                dest.data_offset = it->offset;
                continue;
            }
            if (size > MaxConstantBufferSnapshotBytes - total_cbuf_size) {
                return {};
            }
            // The synchronous path reads constant buffers straight from guest
            // memory too (GraphicsEnvironment::ReadCbufValue), so a buffer the
            // host GPU has modified gives the same result here. Rejecting such
            // buffers sent most new pipelines back to synchronous translation.
            dest.data_offset = total_cbuf_size;
            copies.push_back({cbuf.address, size, total_cbuf_size});
            total_cbuf_size += size;
        }
    }
    const size_t texture_count = static_cast<size_t>(tables.last_image) + 1;
    if (texture_count > MaxTextureSnapshotBytes / sizeof(Tegra::Texture::TICEntry)) {
        return {};
    }
    const size_t texture_bytes = texture_count * sizeof(Tegra::Texture::TICEntry);
    const GPUVAddr texture_address = tables.images;
    const bool is_hle = maxwell3d.engine_state == Tegra::Engines::Maxwell3D::EngineHint::OnHLEMacro;
    const size_t replacement_bytes = is_hle ? maxwell3d.replace_table.size() * 64 : 0;
    std::shared_ptr<Snapshot> result = cache.memory.TryMakeShared<Snapshot>(
        sizeof(Snapshot) + total_cbuf_size + replacement_bytes, std::move(layout));
    if (!result) {
        return {};
    }
    // The synchronous path reads descriptors with a flushing ReadBlock. Flush
    // once here instead of giving up on the asynchronous build.
    const bool textures_dirty = gpu_memory.IsMemoryDirty(texture_address, texture_bytes);
    result->constant_buffer_data.resize(total_cbuf_size);
    for (const Copy& copy : copies) {
        ReadBackedBlock(gpu_memory, copy.address,
                        result->constant_buffer_data.data() + copy.offset, copy.size);
    }
    if (Tegra::IsSwitch2Gpu()) {
        result->storage_pointers.resize(total_cbuf_size);
        for (const Copy& copy : copies) {
            for (size_t offset = 0; offset + sizeof(uint64_t) <= copy.size; offset += sizeof(uint64_t)) {
                uint64_t value;
                std::memcpy(&value, &result->constant_buffer_data[copy.offset + offset],
                            sizeof(value));
                result->storage_pointers[copy.offset + offset] =
                    IsMappedPointer(gpu_memory, value);
            }
        }
    }

    result->via_header_index = tables.linked_samplers != 0;
    result->texture_pool = GraphicsTexturePoolInfo(tables);
    result->texture_limit = tables.last_image;
    result->viewport_transform_state = draw.viewports->whole_render_area == 0;

    if (textures_dirty) {
        cache.texture_descriptors.reset();
    }
    if (!textures_dirty && cache.texture_descriptors && cache.texture_address == texture_address &&
        cache.texture_descriptors->size() == texture_count &&
        GuestMemoryEquals(gpu_memory, texture_address, cache.texture_descriptors->data(),
                          texture_bytes)) {
        // New pipelines arrive in bursts with the same descriptor table; sharing
        // it keeps one copy alive instead of one per queued build.
        result->texture_descriptors = cache.texture_descriptors;
    } else {
        // Stop retaining a stale table before reserving its replacement. Jobs still
        // using it keep both its storage and its charge alive through shared ownership.
        cache.texture_descriptors.reset();
        std::shared_ptr<std::vector<Tegra::Texture::TICEntry>> descriptors = cache.memory.TryMakeShared<std::vector<Tegra::Texture::TICEntry>>(
            texture_bytes, texture_count);
        if (!descriptors) {
            return {};
        }
        if (textures_dirty) {
            gpu_memory.ReadBlock(texture_address, descriptors->data(), texture_bytes);
        } else {
            gpu_memory.ReadBlockUnsafe(texture_address, descriptors->data(), texture_bytes);
        }
        cache.texture_address = texture_address;
        cache.texture_descriptors = descriptors;
        result->texture_descriptors = std::move(descriptors);
    }

    if (is_hle) {
        result->cbuf_replacements.reserve(maxwell3d.replace_table.size());
        for (const auto& [key, value] : maxwell3d.replace_table) {
            const auto converted = [&] {
                using Type = Tegra::Engines::Maxwell3D::HLEReplacementAttributeType;
                switch (value) {
                case Type::BaseVertex:
                    return Shader::ReplaceConstant::BaseVertex;
                case Type::BaseInstance:
                    return Shader::ReplaceConstant::BaseInstance;
                case Type::DrawID:
                    return Shader::ReplaceConstant::DrawID;
                default:
                    UNREACHABLE();
                }
            }();
            result->cbuf_replacements.emplace(key, converted);
        }
    }
    return result;
}

void GraphicsEnvironment::SetSnapshot(std::shared_ptr<const Snapshot> snapshot_) {
    snapshot = std::move(snapshot_);
    frozen = snapshot != nullptr;
    if (frozen) {
        // Workers must never dereference live engine state or guest memory.
        maxwell3d = nullptr;
        gpu_memory = nullptr;
    }
}

void GraphicsEnvironment::ReleaseSnapshot() {
    // Only serialization is allowed after this point. Keep the environment frozen.
    snapshot.reset();
}

std::optional<Tegra::Texture::TICEntry> GraphicsEnvironment::ReadSnapshotTextureInfo(uint32_t raw) const {
    ASSERT(snapshot);
    const std::pair<uint32_t, uint32_t> handle = Tegra::Texture::TexturePair(raw, snapshot->via_header_index);
    if (handle.first > snapshot->texture_limit || !snapshot->texture_descriptors ||
        handle.first >= snapshot->texture_descriptors->size()) {
        return std::nullopt;
    }
    const Tegra::Texture::TICEntry& entry = (*snapshot->texture_descriptors)[handle.first];
    if (entry.raw == decltype(entry.raw){}) {
        return std::nullopt;
    }
    return entry;
}

bool GraphicsEnvironment::IsCbufStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset) {
    bool result;
    if (snapshot) {
        const Snapshot::ConstantBuffer& cbuf = snapshot->constant_buffers[stage_index][cbuf_index];
        const size_t position = cbuf.data_offset + cbuf_offset;
        result = cbuf.enabled && cbuf_offset + sizeof(uint64_t) <= cbuf.size &&
                 position < snapshot->storage_pointers.size() && snapshot->storage_pointers[position];
    } else {
        const Tegra::Engines::ConstBufferInfo& cbuf{maxwell3d->state.shader_stages[stage_index].const_buffers[cbuf_index]};
        result = cbuf.enabled && cbuf_offset + sizeof(uint64_t) <= cbuf.size &&
                 IsMappedPointer(*gpu_memory, gpu_memory->Read<uint64_t>(cbuf.address + cbuf_offset));
    }
    if (recording_queries) cbuf_values.emplace(PointerKey(cbuf_index, cbuf_offset, UINT32_MAX), result);
    return result;
}

uint32_t GraphicsEnvironment::ReadCbufValue(uint32_t cbuf_index, uint32_t cbuf_offset) {
    uint32_t value{};
    if (snapshot) {
        if (stage_index >= snapshot->constant_buffers.size() ||
            cbuf_index >= snapshot->constant_buffers[stage_index].size()) {
            throw Shader::LogicError("Frozen shader requested invalid constant buffer {}", cbuf_index);
        }
        const Snapshot::ConstantBuffer& cbuf = snapshot->constant_buffers[stage_index][cbuf_index];
        if (!cbuf.enabled) {
            throw Shader::LogicError("Frozen shader requested disabled constant buffer {}", cbuf_index);
        }
        if (cbuf_offset < cbuf.size) {
            std::memcpy(&value,
                        snapshot->constant_buffer_data.data() + cbuf.data_offset + cbuf_offset,
                        sizeof(value));
        }
    } else {
        const Tegra::Engines::ConstBufferInfo& cbuf{maxwell3d->state.shader_stages[stage_index].const_buffers[cbuf_index]};
        ASSERT(cbuf.enabled);
        if (cbuf_offset < cbuf.size) {
            value = gpu_memory->Read<uint32_t>(cbuf.address + cbuf_offset);
        }
    }
    if (recording_queries) cbuf_values.emplace(MakeCbufKey(cbuf_index, cbuf_offset), value);
    return value;
}

std::optional<Shader::TexturePoolInfo> GraphicsEnvironment::ReadTexturePoolInfo() {
    const Shader::TexturePoolInfo pool{snapshot ? snapshot->texture_pool
                                              : GraphicsTexturePoolInfo(tables)};
    if (recording_queries) cbuf_values.emplace(POOL_TEXTURES_KEY, pool.num_textures);
    if (recording_queries) cbuf_values.emplace(POOL_SAMPLERS_KEY,
                        pool.num_samplers | (pool.linked_samplers ? POOL_LINKED_SAMPLERS_BIT : 0U));
    return pool;
}

std::optional<Shader::ReplaceConstant> GraphicsEnvironment::GetReplaceConstBuffer(uint32_t bank,
                                                                                  uint32_t offset) {
    if (!has_hle_engine_state) {
        return std::nullopt;
    }
    const uint64_t key = (static_cast<uint64_t>(bank) << 32) | static_cast<uint64_t>(offset);
    if (snapshot) {
        const std::unordered_map<uint64_t, Shader::ReplaceConstant>::const_iterator it = snapshot->cbuf_replacements.find(key);
        if (it == snapshot->cbuf_replacements.end()) {
            return std::nullopt;
        }
        if (recording_queries) cbuf_replacements.emplace(key, it->second);
        return it->second;
    }
    const Tegra::Engines::Maxwell3D::ReplaceTable::value_type* it = maxwell3d->replace_table.find(key);
    if (it == maxwell3d->replace_table.end()) {
        return std::nullopt;
    }
    const Shader::ReplaceConstant converted_value = ToReplaceConstant(it->second);
    if (recording_queries) cbuf_replacements.emplace(key, converted_value);
    return converted_value;
}

Shader::TextureType GraphicsEnvironment::ReadTextureType(uint32_t handle) {
    const std::optional<Tegra::Texture::TICEntry> entry = snapshot
        ? ReadSnapshotTextureInfo(handle)
        : ReadTextureInfo(tables.images, tables.last_image, tables.linked_samplers != 0, handle);
    const Shader::TextureType result{ConvertTextureType(entry)};
    if (recording_queries) texture_types.emplace(handle, result);
    return result;
}

Shader::TexturePixelFormat GraphicsEnvironment::ReadTexturePixelFormat(uint32_t handle) {
    const std::optional<Tegra::Texture::TICEntry> entry = snapshot
        ? ReadSnapshotTextureInfo(handle)
        : ReadTextureInfo(tables.images, tables.last_image, tables.linked_samplers != 0, handle);
    const Shader::TexturePixelFormat result(ConvertTexturePixelFormat(entry));
    if (recording_queries) texture_pixel_formats.emplace(handle, result);
    return result;
}

bool GraphicsEnvironment::IsTexturePixelFormatInteger(uint32_t handle) {
    return VideoCore::Surface::IsPixelFormatInteger(
        static_cast<VideoCore::Surface::PixelFormat>(ReadTexturePixelFormat(handle)));
}

uint32_t GraphicsEnvironment::ReadTextureSamples(uint32_t handle) {
    const std::optional<Tegra::Texture::TICEntry> entry = snapshot
        ? ReadSnapshotTextureInfo(handle)
        : ReadTextureInfo(tables.images, tables.last_image, tables.linked_samplers != 0, handle);
    const uint32_t result = ConvertTextureSamples(entry);
    if (recording_queries) cbuf_values.emplace(ShaderProfile::TextureSamplesKey(handle), result);
    return result;
}

Shader::TextureNumericType GraphicsEnvironment::ReadTextureNumericType(uint32_t handle) {
    const std::optional<Tegra::Texture::TICEntry> entry = snapshot
        ? ReadSnapshotTextureInfo(handle)
        : ReadTextureInfo(tables.images, tables.last_image, tables.linked_samplers != 0, handle);
    const Shader::TextureNumericType result = ConvertTextureNumericType(entry);
    if (recording_queries) {
        cbuf_values.emplace(ShaderProfile::TextureNumericKey(handle), static_cast<uint32_t>(result));
    }
    return result;
}

uint32_t GraphicsEnvironment::ReadViewportTransformState() {
    viewport_transform_state =
        snapshot ? snapshot->viewport_transform_state : viewport_transform;
    return viewport_transform_state;
}

ComputeEnvironment::ComputeEnvironment(const IR::ComputeCommand& command_,
                                       Tegra::MemoryManager& gpu_memory_, GPUVAddr program_base_,
                                       uint32_t start_address_,
                                       std::shared_ptr<const NativeProgram> native)
    : GenericEnvironment{gpu_memory_, program_base_, start_address_}, compute_command{command_} {
    const VideoCommon::IR::ComputeCommand& qmd = compute_command;
    stage = Shader::Stage::Compute;
    local_memory_size =
        ClampLocalMemorySize(qmd.local_memory_size);
    texture_bound = qmd.texture_buffer_index;
    is_proprietary_driver = texture_bound == 2;
    shared_memory_size = qmd.shared_memory_size;
    workgroup_size = qmd.workgroup;
    if (native) {
        local_memory_high_size = qmd.local_crs_size;
        SetNativeProgram(std::move(native));
        // The code has an empty header to keep the layout of graphics programs
        initial_offset = sizeof(sph);
        start_address = sizeof(sph);
    }
}

std::optional<uint32_t> ReadComputeConstant(const VideoCommon::IR::ComputeCommand& qmd,
                                            Tegra::MemoryManager& gpu_memory, uint32_t bank,
                                            uint32_t offset) {
    if (!qmd.Enabled(bank)) {
        return std::nullopt;
    }
    const GPUVAddr address = qmd.constant_buffer_addresses[bank] + offset;
    if (offset % sizeof(uint32_t) != 0 ||
        uint64_t{offset} + sizeof(uint32_t) > qmd.constant_buffer_sizes[bank] ||
        !gpu_memory.IsFullyMappedRange(address, sizeof(uint32_t))) {
        return std::nullopt;
    }
    return gpu_memory.Read<uint32_t>(address);
}

uint32_t ComputeEnvironment::ReadCbufSize(uint32_t cbuf_index) {
    const VideoCommon::IR::ComputeCommand& qmd = compute_command;
    const bool enabled = qmd.Enabled(cbuf_index);
    const uint32_t size = enabled ? qmd.constant_buffer_sizes[cbuf_index] : 0;
    if (recording_queries) cbuf_values.emplace(MakeCbufKey(cbuf_index, UINT32_MAX), size);
    return size;
}

uint32_t ComputeEnvironment::ReadTextureTableSize() {
    const uint32_t size = compute_command.texture_table_size;
    if (recording_queries) cbuf_values.emplace(MakeCbufKey(UINT32_MAX, UINT32_MAX), size);
    return size;
}

uint32_t FileEnvironment::ReadTextureTableSize() {
    const uint64_t key=MakeCbufKey(UINT32_MAX, UINT32_MAX);
    if(asked)asked->constants.insert(key);
    if(reuse_hle.has_value())return cbuf_values.try_emplace(key,0).first->second;
    const std::unordered_map<uint64_t, uint32_t>::iterator it = cbuf_values.find(key);
    return it != cbuf_values.end() ? it->second : 0;
}

std::optional<Shader::TexturePoolInfo> FileEnvironment::ReadTexturePoolInfo() {
    if(asked)asked->constants.insert({POOL_TEXTURES_KEY,POOL_SAMPLERS_KEY});
    const std::unordered_map<uint64_t, uint32_t>::iterator textures = cbuf_values.find(POOL_TEXTURES_KEY);
    const std::unordered_map<uint64_t, uint32_t>::iterator samplers = cbuf_values.find(POOL_SAMPLERS_KEY);
    if (textures == cbuf_values.end() || samplers == cbuf_values.end()) {
        if(reuse_hle.has_value())reuse_missing_pool=true;
        return std::nullopt;
    }
    return Shader::TexturePoolInfo{
        .num_textures = textures->second,
        .num_samplers = samplers->second & ~POOL_LINKED_SAMPLERS_BIT,
        .linked_samplers = (samplers->second & POOL_LINKED_SAMPLERS_BIT) != 0,
    };
}

bool ComputeEnvironment::IsCbufStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset) {
    const VideoCommon::IR::ComputeCommand& qmd = compute_command;
    bool result = false;
    if (qmd.Enabled(cbuf_index)) {
        result = cbuf_offset + sizeof(uint64_t) <= qmd.constant_buffer_sizes[cbuf_index] &&
                 IsMappedPointer(*gpu_memory, gpu_memory->Read<uint64_t>(
                                                  qmd.constant_buffer_addresses[cbuf_index] + cbuf_offset));
    }
    if (recording_queries) cbuf_values.emplace(PointerKey(cbuf_index, cbuf_offset, UINT32_MAX), result);
    return result;
}

bool ComputeEnvironment::IsCbufIndirectStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset,
                                                            uint32_t indirect_offset) {
    bool result = false;
    if (IsCbufStorageBufferPointer(cbuf_index, cbuf_offset)) {
        const GPUVAddr cbuf_address{compute_command.constant_buffer_addresses[cbuf_index]};
        const GPUVAddr table{gpu_memory->Read<uint64_t>(cbuf_address + cbuf_offset)};
        result = gpu_memory->IsFullyMappedRange(table + indirect_offset, sizeof(uint64_t)) &&
                 IsMappedPointer(*gpu_memory, gpu_memory->Read<uint64_t>(table + indirect_offset));
    }
    if (recording_queries) cbuf_values.emplace(PointerKey(cbuf_index, cbuf_offset, indirect_offset), result);
    return result;
}

uint32_t ComputeEnvironment::ReadCbufValue(uint32_t cbuf_index, uint32_t cbuf_offset) {
    const VideoCommon::IR::ComputeCommand& qmd = compute_command;
    uint32_t value{};
    if (qmd.Enabled(cbuf_index) && cbuf_offset < qmd.constant_buffer_sizes[cbuf_index]) {
        value = gpu_memory->Read<uint32_t>(qmd.constant_buffer_addresses[cbuf_index] + cbuf_offset);
    }
    if (recording_queries) cbuf_values.emplace(MakeCbufKey(cbuf_index, cbuf_offset), value);
    return value;
}

std::optional<Shader::TexturePoolInfo> ComputeEnvironment::ReadTexturePoolInfo() {
    const Shader::TexturePoolInfo pool{ComputeTexturePoolInfo(compute_command)};
    if (recording_queries) cbuf_values.emplace(POOL_TEXTURES_KEY, pool.num_textures);
    if (recording_queries) cbuf_values.emplace(POOL_SAMPLERS_KEY,
                        pool.num_samplers | (pool.linked_samplers ? POOL_LINKED_SAMPLERS_BIT : 0U));
    return pool;
}

Shader::TextureType ComputeEnvironment::ReadTextureType(uint32_t handle) {
    const VideoCommon::IR::ComputeCommand& qmd = compute_command;
    std::optional<Tegra::Texture::TICEntry> entry =
        ReadTextureInfo(qmd.texture_table, qmd.TextureTableLimit(), qmd.linked_samplers, handle);
    const Shader::TextureType result{ConvertTextureType(entry)};
    if (recording_queries) texture_types.emplace(handle, result);
    return result;
}

Shader::TexturePixelFormat ComputeEnvironment::ReadTexturePixelFormat(uint32_t handle) {
    const VideoCommon::IR::ComputeCommand& qmd = compute_command;
    std::optional<Tegra::Texture::TICEntry> entry =
        ReadTextureInfo(qmd.texture_table, qmd.TextureTableLimit(), qmd.linked_samplers, handle);
    const Shader::TexturePixelFormat result(ConvertTexturePixelFormat(entry));
    if (recording_queries) texture_pixel_formats.emplace(handle, result);
    return result;
}

bool ComputeEnvironment::IsTexturePixelFormatInteger(uint32_t handle) {
    return VideoCore::Surface::IsPixelFormatInteger(
        static_cast<VideoCore::Surface::PixelFormat>(ReadTexturePixelFormat(handle)));
}

uint32_t ComputeEnvironment::ReadTextureSamples(uint32_t handle) {
    const VideoCommon::IR::ComputeCommand& qmd = compute_command;
    const std::optional<Tegra::Texture::TICEntry> entry =
        ReadTextureInfo(qmd.texture_table, qmd.TextureTableLimit(), qmd.linked_samplers, handle);
    const uint32_t result = ConvertTextureSamples(entry);
    if (recording_queries) cbuf_values.emplace(ShaderProfile::TextureSamplesKey(handle), result);
    return result;
}

Shader::TextureNumericType ComputeEnvironment::ReadTextureNumericType(uint32_t handle) {
    const VideoCommon::IR::ComputeCommand& qmd = compute_command;
    const std::optional<Tegra::Texture::TICEntry> entry =
        ReadTextureInfo(qmd.texture_table, qmd.TextureTableLimit(), qmd.linked_samplers, handle);
    const Shader::TextureNumericType result = ConvertTextureNumericType(entry);
    if (recording_queries) {
        cbuf_values.emplace(ShaderProfile::TextureNumericKey(handle), static_cast<uint32_t>(result));
    }
    return result;
}

uint32_t ComputeEnvironment::ReadViewportTransformState() {
    return viewport_transform_state;
}

void FileEnvironment::Deserialize(std::istream& file, std::shared_ptr<const std::vector<uint64_t>> shared_program,
                                  std::string_view program_fingerprint) {
    uint64_t code_size{};
    uint64_t num_texture_types{};
    uint64_t num_texture_pixel_formats{};
    uint64_t num_cbuf_values{};
    uint64_t num_cbuf_replacement_values{};
    file.read(reinterpret_cast<char*>(&code_size), sizeof(code_size))
        .read(reinterpret_cast<char*>(&num_texture_types), sizeof(num_texture_types))
        .read(reinterpret_cast<char*>(&num_texture_pixel_formats),
              sizeof(num_texture_pixel_formats))
        .read(reinterpret_cast<char*>(&num_cbuf_values), sizeof(num_cbuf_values))
        .read(reinterpret_cast<char*>(&num_cbuf_replacement_values),
              sizeof(num_cbuf_replacement_values))
        .read(reinterpret_cast<char*>(&local_memory_size), sizeof(local_memory_size))
        .read(reinterpret_cast<char*>(&texture_bound), sizeof(texture_bound))
        .read(reinterpret_cast<char*>(&start_address), sizeof(start_address))
        .read(reinterpret_cast<char*>(&read_lowest), sizeof(read_lowest))
        .read(reinterpret_cast<char*>(&read_highest), sizeof(read_highest))
        .read(reinterpret_cast<char*>(&viewport_transform_state), sizeof(viewport_transform_state))
        .read(reinterpret_cast<char*>(&stage), sizeof(stage));
    // A crash can leave the last cache entry incomplete. Validate serialized sizes before
    // allocating memory; otherwise arbitrary bytes can turn into a huge allocation request.
    if (!file || stage > Shader::Stage::Mesh || code_size % sizeof(uint64_t) != 0) {
        throw std::ios_base::failure("Invalid shader cache environment header");
    }
    local_memory_size = ClampLocalMemorySize(local_memory_size);
    const std::streampos position = file.tellg();
    file.seekg(0, std::ios::end);
    const std::streampos end = file.tellg();
    file.seekg(position);
    if (!file || position < 0 || end < position) {
        throw std::ios_base::failure("Invalid shader cache file bounds");
    }
    uint64_t remaining = static_cast<uint64_t>(end - position);
    if (code_size > remaining) {
        throw std::ios_base::failure("Invalid shader cache code size");
    }
    remaining -= code_size;
    const auto consume_entries = [&remaining](uint64_t count, size_t entry_size) {
        if (count > remaining / entry_size) {
            throw std::ios_base::failure("Invalid shader cache entry count");
        }
        remaining -= count * entry_size;
    };
    consume_entries(num_texture_types, sizeof(uint32_t) + sizeof(Shader::TextureType));
    consume_entries(num_texture_pixel_formats, sizeof(uint32_t) + sizeof(Shader::TexturePixelFormat));
    consume_entries(num_cbuf_values, sizeof(uint64_t) + sizeof(uint32_t));
    consume_entries(num_cbuf_replacement_values, sizeof(uint64_t) + sizeof(Shader::ReplaceConstant));
    if (shared_program) {
        if (shared_program->size()*sizeof(uint64_t) != code_size) throw std::ios_base::failure("Shared shader size mismatch");
        file.seekg(static_cast<std::streamoff>(code_size),std::ios::cur);
        code=std::move(shared_program);
    } else {
        std::shared_ptr<std::vector<uint64_t>> instructions = std::make_shared<std::vector<uint64_t>>(Common::DivCeil(code_size, sizeof(uint64_t)));
        file.read(reinterpret_cast<char*>(instructions->data()), code_size);
        code = std::move(instructions);
    }
    for (size_t i = 0; i < num_texture_types; ++i) {
        uint32_t key;
        Shader::TextureType type;
        file.read(reinterpret_cast<char*>(&key), sizeof(key))
            .read(reinterpret_cast<char*>(&type), sizeof(type));
        if(static_cast<uint32_t>(type)>=Shader::NUM_TEXTURE_TYPES || !texture_types.emplace(key, type).second)
            throw std::ios_base::failure("Invalid cached texture type");
    }
    for (size_t i = 0; i < num_texture_pixel_formats; ++i) {
        uint32_t key;
        Shader::TexturePixelFormat format;
        file.read(reinterpret_cast<char*>(&key), sizeof(key))
            .read(reinterpret_cast<char*>(&format), sizeof(format));
        if(static_cast<uint32_t>(format)>static_cast<uint32_t>(Shader::TexturePixelFormat::D32_FLOAT_S8_UINT) ||
           !texture_pixel_formats.emplace(key, format).second)
            throw std::ios_base::failure("Invalid cached texture format");
    }
    for (size_t i = 0; i < num_cbuf_values; ++i) {
        uint64_t key;
        uint32_t value;
        file.read(reinterpret_cast<char*>(&key), sizeof(key))
            .read(reinterpret_cast<char*>(&value), sizeof(value));
        if(!cbuf_values.emplace(key, value).second)
            throw std::ios_base::failure("Duplicate cached constant buffer query");
    }
    for (size_t i = 0; i < num_cbuf_replacement_values; ++i) {
        uint64_t key;
        Shader::ReplaceConstant value;
        file.read(reinterpret_cast<char*>(&key), sizeof(key))
            .read(reinterpret_cast<char*>(&value), sizeof(value));
        if(static_cast<uint32_t>(value)>static_cast<uint32_t>(Shader::ReplaceConstant::DrawID) ||
           !cbuf_replacements.emplace(key, value).second)
            throw std::ios_base::failure("Invalid cached HLE replacement");
    }
    if (stage == Shader::Stage::Compute) {
        file.read(reinterpret_cast<char*>(&workgroup_size), sizeof(workgroup_size))
            .read(reinterpret_cast<char*>(&shared_memory_size), sizeof(shared_memory_size));
        initial_offset = 0;
    } else {
        file.read(reinterpret_cast<char*>(&sph), sizeof(sph));
        initial_offset = sizeof(sph);
        if (stage == Shader::Stage::Geometry) {
            file.read(reinterpret_cast<char*>(&gp_passthrough_mask), sizeof(gp_passthrough_mask));
        }
    }
    if (!file) {
        throw std::ios_base::failure("Truncated shader cache environment");
    }
    native = cbuf_values.contains(NativeKey(NATIVE_PROGRAM));
    ampere_code = native && cbuf_values.at(NativeKey(NATIVE_PROGRAM)) == 2;
    if (native) {

        const auto fact = [this](uint32_t index) {
            const std::unordered_map<uint64_t, uint32_t>::const_iterator it = cbuf_values.find(NativeKey(index));
            return it != cbuf_values.end() ? it->second : 0U;
        };
        local_memory_high_size = fact(NATIVE_LOCAL_HIGH_SIZE);
        if (stage == Shader::Stage::Compute) {
            // The code has an empty header to keep the layout of graphics programs
            initial_offset = sizeof(sph);
        }
        if (stage == Shader::Stage::Task || stage == Shader::Stage::Mesh) {
            for (uint32_t i = 0; i < mesh_registers.size(); ++i) {
                mesh_registers[i] = fact(NATIVE_MESH_REGISTERS + i);
            }
            std::array<uint32_t, sizeof(Shader::ProgramHeader) / sizeof(uint32_t)> header;
            for (uint32_t i = 0; i < header.size(); ++i) {
                header[i] = fact(NATIVE_MESH_HEADER + i);
            }
            std::memcpy(&mesh_primitive_header, header.data(), sizeof(header));
        }
    } else if (stage == Shader::Stage::Task || stage == Shader::Stage::Mesh) {
        throw std::ios_base::failure("Invalid shader cache environment stage");
    }
    // Stable per-environment compiler input identity, independent of unordered-map
    // iteration order and unrelated pipelines appended to the local cache.
    std::string identity;
    const auto put = [&](uint64_t n) { for (size_t i=0;i<8;++i) identity += static_cast<char>(n >> (8*i)); };
    program_bytes=SharedCodeBytes();
    program_digest=program_fingerprint.empty() ? ShaderProfile::ResourceSha256({reinterpret_cast<const char*>(code->data()), program_bytes}) : std::string(program_fingerprint);
    identity += program_digest;
    for (uint64_t n : {uint64_t(stage), uint64_t(start_address), uint64_t(read_lowest), uint64_t(read_highest),
        uint64_t(initial_offset), uint64_t(local_memory_size), uint64_t(shared_memory_size), uint64_t(texture_bound), uint64_t(viewport_transform_state)}) put(n);
    const auto map = [&](const auto& values) {
        std::vector<std::pair<uint64_t,uint64_t>> sorted;
        for (const auto& [key,value] : values) sorted.emplace_back(static_cast<uint64_t>(key), static_cast<uint64_t>(value));
        std::sort(sorted.begin(), sorted.end()); put(sorted.size());
        for (const auto& [key,value] : sorted) { put(key); put(value); }
    };
    map(texture_types); map(texture_pixel_formats); map(cbuf_values); map(cbuf_replacements);
    for (uint32_t n : workgroup_size) put(n);
    if (stage != Shader::Stage::Compute) {
        for (uint32_t n : ShaderProfile::CanonicalGuestHeader(sph)) put(n);
        if (stage == Shader::Stage::Geometry) for (uint32_t n : gp_passthrough_mask) put(n);
    }
    compilation_identity = ShaderProfile::ResourceSha256(identity);
    is_proprietary_driver = native || texture_bound == 2;
}

uint32_t FileEnvironment::TranslateProgramAddress(uint32_t address) const {
    if (!native) {
        return address;
    }
    const std::optional<uint32_t> translated =
        code ? Shader::Ampere::NativeProgramAddress(*code, address) : std::nullopt;
    if (!translated) {
        throw Shader::RuntimeError("Invalid indirect branch target 0x{:x}", address);
    }
    return *translated;
}

bool FileEnvironment::IsCbufStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset) {
    return StoredPointerAnswer(PointerKey(cbuf_index, cbuf_offset, UINT32_MAX));
}

bool FileEnvironment::IsCbufIndirectStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset,
                                                         uint32_t indirect_offset) {
    return StoredPointerAnswer(PointerKey(cbuf_index, cbuf_offset, indirect_offset));
}

bool FileEnvironment::StoredPointerAnswer(uint64_t key) {
    // Recorded as a question, so a cross-version reuse proof that cannot check it gives up
    if (asked && !asking_texture) asked->constants.insert(key);
    const std::unordered_map<uint64_t, uint32_t>::const_iterator it = cbuf_values.find(key);
    if (it == cbuf_values.end()) {
        if (native) {
            throw Shader::LogicError("Uncached storage buffer pointer query");
        }
        // Maxwell programs never asked; the interface's answer
        return true;
    }
    return it->second != 0;
}

void FileEnvironment::Dump(uint64_t pipeline_hash, uint64_t shader_hash) {
    DumpImpl(pipeline_hash, shader_hash, *code, read_highest, read_lowest, initial_offset, stage);
}

bool FileEnvironment::HasSameCompilationInputs(const FileEnvironment& o) const noexcept {
    return CompilationDifferenceMask(o) == 0;
}

uint32_t FileEnvironment::CompilationDifferenceMask(const FileEnvironment& o) const noexcept {
    uint32_t mask{};
    if(code != o.code && (!code || !o.code || *code != *o.code))mask|=1;
    if(texture_types!=o.texture_types)mask|=2;
    if(texture_pixel_formats!=o.texture_pixel_formats)mask|=4;
    if(cbuf_values!=o.cbuf_values)mask|=8;
    if(cbuf_replacements!=o.cbuf_replacements)mask|=16;
    if(workgroup_size!=o.workgroup_size)mask|=32;
    if(local_memory_size!=o.local_memory_size || shared_memory_size!=o.shared_memory_size ||
       texture_bound!=o.texture_bound || read_lowest!=o.read_lowest || read_highest!=o.read_highest ||
       initial_offset!=o.initial_offset || viewport_transform_state!=o.viewport_transform_state ||
       stage!=o.stage || start_address!=o.start_address || is_proprietary_driver!=o.is_proprietary_driver)mask|=64;
    if(gp_passthrough_mask!=o.gp_passthrough_mask || ShaderProfile::CanonicalGuestHeader(sph)!=ShaderProfile::CanonicalGuestHeader(o.sph))mask|=128;
    return mask;
}

size_t FileEnvironment::CompilationInputBytes() const noexcept {
    // Include a conservative allowance for hash nodes/buckets, not just code bytes.
    return sizeof(*this) + SharedCodeBytes() +
        (texture_types.size() + texture_pixel_formats.size() + cbuf_values.size() +
         cbuf_replacements.size()) * 64;
}

std::optional<FileEnvironment> FileEnvironment::AnswerLive(Shader::Environment& live, bool relocatable,
                                                          const ShaderProfile::AskedQuestions& questions,
                                                          const char*& mismatch) const {
    std::optional<ShaderProfile::SyntheticAnswers> answers = ShaderProfile::AnswerSynthetic(ReuseProof(), questions, live, relocatable, mismatch);
    if (!answers) return std::nullopt;
    FileEnvironment answered(*this);
    answered.cbuf_values = std::move(answers->constants);
    answered.texture_types = std::move(answers->texture_types);
    answered.texture_pixel_formats = std::move(answers->pixel_formats);
    const uint32_t start = live.StartAddress();
    answered.read_lowest = start + (read_lowest - start_address);
    answered.read_highest = start + (read_highest - start_address);
    answered.start_address = start;
    return answered;
}

void FileEnvironment::Serialize(std::ostream& file) const {
    const auto put = [&](const auto& value) { file.write(reinterpret_cast<const char*>(&value), sizeof(value)); };
    put(static_cast<uint64_t>(SharedCodeBytes()));
    put(static_cast<uint64_t>(texture_types.size()));
    put(static_cast<uint64_t>(texture_pixel_formats.size()));
    put(static_cast<uint64_t>(cbuf_values.size()));
    put(static_cast<uint64_t>(cbuf_replacements.size()));
    put(local_memory_size);
    put(texture_bound);
    put(start_address);
    put(read_lowest);
    put(read_highest);
    put(viewport_transform_state);
    put(stage);
    if (code) file.write(reinterpret_cast<const char*>(code->data()), static_cast<std::streamsize>(SharedCodeBytes()));
    for (const auto& [key, type] : texture_types) { put(key); put(type); }
    for (const auto& [key, format] : texture_pixel_formats) { put(key); put(format); }
    for (const auto& [key, value] : cbuf_values) { put(key); put(value); }
    for (const auto& [key, value] : cbuf_replacements) { put(key); put(value); }
    if (stage == Shader::Stage::Compute) {
        put(workgroup_size);
        put(shared_memory_size);
    } else {
        put(sph);
        if (stage == Shader::Stage::Geometry) put(gp_passthrough_mask);
    }
}

StoredEnvironment StoredEnvironment::Decode(SharedShaderBytes bytes, std::string_view program_digest) {
    FileEnvironment env;
    std::istringstream stream(bytes.String(), std::ios::binary);
    env.Deserialize(stream, {}, program_digest);
    std::shared_ptr<Parts> parts = std::make_shared<Parts>();
    parts->bytes = std::move(bytes);
    // Expanding reuses the digest instead of hashing the program again.
    parts->program_digest = env.ProgramDigest();
    parts->compilation_identity = env.CompilationIdentity();
    parts->sph = env.SPH();
    parts->stage = env.ShaderStage();
    parts->cbuf_size_mask = env.CbufSizeMask();
    parts->decoded_bytes = env.CompilationInputBytes();
    parts->sealed_bytes = parts->decoded_bytes - env.SharedCodeBytes();
    parts->hle = env.HasHLEMacroState();
    StoredEnvironment result;
    result.parts = std::move(parts);
    return result;
}

FileEnvironment StoredEnvironment::Expand() const {
    FileEnvironment env;
    std::istringstream stream(parts->bytes.String(), std::ios::binary);
    env.Deserialize(stream, {}, parts->program_digest);
    return env;
}

size_t StoredEnvironment::RetainedBytes() const noexcept {
    // A program held apart from the metadata is accounted by its own identity.
    const size_t stored = parts->bytes.size() - ProgramBytes();
    return sizeof(Parts) + stored + parts->program_digest.capacity() +
        parts->compilation_identity.capacity();
}

uint64_t FileEnvironment::ReadInstruction(uint32_t address) {
    if (!code || address < read_lowest || address > read_highest) {
        throw Shader::LogicError("Out of bounds address {}", address);
    }
    return (*code)[(address - read_lowest) / sizeof(uint64_t)];
}

uint32_t FileEnvironment::ReadCbufSize(uint32_t cbuf_index) {
    const uint64_t key=MakeCbufKey(cbuf_index, UINT32_MAX);
    if(asked)asked->constants.insert(key);
    if(reuse_hle.has_value()) {
        if(cbuf_index>=(stage==Shader::Stage::Compute?8U:18U))
            throw Shader::LogicError("Cross-version cbuf proof index out of range");
        return cbuf_values.try_emplace(key,0).first->second;
    }
    const std::unordered_map<uint64_t, uint32_t>::iterator it = cbuf_values.find(key);
    return it != cbuf_values.end() ? it->second : 0;
}

uint32_t FileEnvironment::ReadTextureQuery(const Shader::TextureHandleSource& source,
                                    Shader::TextureQueryKind kind) {
    // An older cache holds no answer, nor maybe the handle. Do not record the question then:
    // its shaders were built as float, and a draw with another type can still use them.
    if (kind == Shader::TextureQueryKind::Numeric && !HoldsTextureNumericType(source)) {
        return static_cast<uint32_t>(Shader::TextureNumericType::Float);
    }
    if(asked && !reuse_hle.has_value() && !asking_texture) {
        // The constant reads of a query only find its handle; the code itself does not use them.
        asking_texture=true;
        try {
            const uint32_t handle=ResolveTextureHandle(source);
            const uint32_t answer=QueryTextureHandle(handle,kind);
            asking_texture=false;
            asked->Texture({source,kind,handle,answer});
            return answer;
        } catch(...) {
            asking_texture=false;
            throw;
        }
    }
    if(!reuse_hle.has_value())return Shader::Environment::ReadTextureQuery(source,kind);
    const bool previous=semantic_textures.in_query;
    semantic_textures.in_query=true;
    try {
        const uint32_t handle=ResolveTextureHandle(source);
        const uint32_t answer=QueryTextureHandle(handle,kind);
        semantic_textures.in_query=previous;
        semantic_textures.Add({source,kind,handle,answer});
        return answer;
    } catch(...) {
        semantic_textures.in_query=previous;
        throw;
    }
}

uint32_t FileEnvironment::ReadCbufValue(uint32_t cbuf_index, uint32_t cbuf_offset) {
    if(asked && !asking_texture)asked->constants.insert(MakeCbufKey(cbuf_index,cbuf_offset));
    if(reuse_hle.has_value())semantic_textures.Strict(0,MakeCbufKey(cbuf_index,cbuf_offset));
    const std::unordered_map<uint64_t, uint32_t>::iterator it{cbuf_values.find(MakeCbufKey(cbuf_index, cbuf_offset))};
    if (it == cbuf_values.end()) {
        throw Shader::LogicError("Uncached constant buffer read c{}[0x{:x}]", cbuf_index, cbuf_offset);
    }
    return it->second;
}

Shader::TextureType FileEnvironment::ReadTextureType(uint32_t handle) {
    if(asked && !asking_texture)asked->texture_types.insert(handle);
    if(reuse_hle.has_value())semantic_textures.Strict(1,handle);
    const std::unordered_map<uint32_t, Shader::TextureType>::iterator it{texture_types.find(handle)};
    if (it == texture_types.end()) {
        throw Shader::LogicError("Uncached texture type of handle 0x{:x}", handle);
    }
    return it->second;
}

Shader::TexturePixelFormat FileEnvironment::ReadTexturePixelFormat(uint32_t handle) {
    if(asked && !asking_texture)asked->pixel_formats.insert(handle);
    if(reuse_hle.has_value())semantic_textures.Strict(2,handle);
    const std::unordered_map<uint32_t, Shader::TexturePixelFormat>::iterator it{texture_pixel_formats.find(handle)};
    if (it == texture_pixel_formats.end()) {
        throw Shader::LogicError("Uncached texture pixel format of handle 0x{:x}", handle);
    }
    return it->second;
}

bool FileEnvironment::IsTexturePixelFormatInteger(uint32_t handle) {
    return VideoCore::Surface::IsPixelFormatInteger(
        static_cast<VideoCore::Surface::PixelFormat>(ReadTexturePixelFormat(handle)));
}

uint32_t FileEnvironment::ReadTextureSamples(uint32_t handle) {
    // Caches written before this query hold no answer: those shaders were built with one sample.
    const uint64_t key = ShaderProfile::TextureSamplesKey(handle);
    if(asked && !asking_texture)asked->constants.insert(key);
    if(reuse_hle.has_value())semantic_textures.Strict(0,key);
    const std::unordered_map<uint64_t, uint32_t>::iterator it{cbuf_values.find(key)};
    return it != cbuf_values.end() ? it->second : 1;
}

Shader::TextureNumericType FileEnvironment::ReadTextureNumericType(uint32_t handle) {
    const uint64_t key = ShaderProfile::TextureNumericKey(handle);
    const std::unordered_map<uint64_t, uint32_t>::const_iterator it = cbuf_values.find(key);
    if (it == cbuf_values.end()) {
        return Shader::TextureNumericType::Float;
    }
    if(asked && !asking_texture)asked->constants.insert(key);
    if(reuse_hle.has_value())semantic_textures.Strict(0,key);
    return static_cast<Shader::TextureNumericType>(it->second);
}

bool FileEnvironment::HoldsTextureNumericType(const Shader::TextureHandleSource& source) const {
    const auto holds = [this](uint32_t index, uint32_t offset) {
        return cbuf_values.contains(MakeCbufKey(index, offset));
    };
    if (!holds(source.cbuf_index, source.cbuf_offset) ||
        (source.has_secondary && !holds(source.secondary_cbuf_index, source.secondary_cbuf_offset)) ||
        !std::ranges::all_of(source.extra_terms, [&](const Shader::TextureHandleTerm& term) {
            return holds(term.cbuf_index, term.cbuf_offset);
        })) {
        return false;
    }
    const uint32_t handle = Shader::ResolveTextureHandle(source, [this](uint32_t index, uint32_t offset) {
        return cbuf_values.at(MakeCbufKey(index, offset));
    });
    return cbuf_values.contains(ShaderProfile::TextureNumericKey(handle));
}

uint32_t FileEnvironment::ReadViewportTransformState() {
    if(asked)asked->viewport=true;
    if(reuse_hle.has_value())reuse_viewport_queried=true;
    return viewport_transform_state;
}

uint32_t FileEnvironment::LocalMemorySize() const {
    return local_memory_size;
}

uint32_t FileEnvironment::SharedMemorySize() const {
    return shared_memory_size;
}

uint32_t FileEnvironment::TextureBoundBuffer() const {
    return texture_bound;
}

std::array<uint32_t, 3> FileEnvironment::WorkgroupSize() const {
    return workgroup_size;
}

std::optional<Shader::ReplaceConstant> FileEnvironment::GetReplaceConstBuffer(uint32_t bank,
                                                                              uint32_t offset) {
    const uint64_t key=(uint64_t{bank}<<32)|offset;
    const std::unordered_map<uint64_t, Shader::ReplaceConstant>::iterator found=cbuf_replacements.find(key);
    const std::optional<Shader::ReplaceConstant> result=found==cbuf_replacements.end()?
        std::nullopt:std::optional{found->second};
    if(reuse_hle.value_or(false)) {
        if(replacement_queries.size()>=ShaderProfile::CandidateWarmupBudget::MaxReplacementQueries && !replacement_queries.contains(key))
            throw Shader::LogicError("Cross-version replacement proof budget exceeded");
        replacement_queries.try_emplace(key,result);
    }
    if(asked && asked->hle)asked->replacements.try_emplace(key,result);
    return result;
}

void SerializePipeline(std::span<const char> key, std::span<const GenericEnvironment* const> envs,
                       const std::filesystem::path& filename, uint32_t cache_version, std::string_view context) try {
    if (filename.extension() == ".nxc") {
        if (!std::ranges::all_of(envs, &GenericEnvironment::CanBeSerialized)) return;
        CacheStore::Record record;
        record.key.assign(key.data(), key.size());
        for (const GenericEnvironment* env : envs) {
            std::ostringstream bytes(std::ios::binary);
            env->Serialize(bytes); record.environments.push_back(bytes.str());
        }
        try { CacheStore::Append(filename, cache_version, record, nullptr, context); }
        catch (const std::exception& error) {
            LOG_ERROR(Common_Filesystem, "Cannot append local shader cache: {}", error.what());
        }
        return;
    }
    std::ofstream file(filename, std::ios::binary | std::ios::ate | std::ios::app);
    file.exceptions(std::ifstream::failbit);
    if (!file.is_open()) {
        LOG_ERROR(Common_Filesystem, "Failed to open pipeline cache file {}",
                  Common::FS::PathToUTF8String(filename));
        return;
    }
    if (file.tellp() == 0) {
        // Write header
        file.write(MAGIC_NUMBER.data(), MAGIC_NUMBER.size())
            .write(reinterpret_cast<const char*>(&cache_version), sizeof(cache_version));
    }
    if (!std::ranges::all_of(envs, &GenericEnvironment::CanBeSerialized)) {
        return;
    }
    const uint32_t num_envs{static_cast<uint32_t>(envs.size())};
    file.write(reinterpret_cast<const char*>(&num_envs), sizeof(num_envs));
    for (const GenericEnvironment* const env : envs) {
        env->Serialize(file);
    }
    file.write(key.data(), key.size_bytes());

} catch (const std::ios_base::failure& e) {
    LOG_ERROR(Common_Filesystem, "{}", e.what());
    if (!Common::FS::RemoveFile(filename)) {
        LOG_ERROR(Common_Filesystem, "Failed to delete pipeline cache file {}",
                  Common::FS::PathToUTF8String(filename));
    }
}

namespace {
/// Rewrites a pipeline cache file with only the given byte ranges of it
void CompactPipelineCache(std::ifstream& file, const std::filesystem::path& filename,
                          std::span<const std::pair<std::streamoff, std::streamoff>> ranges) try {
    std::filesystem::path temp{filename};
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.exceptions(std::ofstream::failbit);
        std::vector<char> buffer;
        for (const auto& [begin, end] : ranges) {
            buffer.resize(static_cast<size_t>(end - begin));
            file.seekg(begin);
            file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            out.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        }
    }
    file.close();
    std::filesystem::rename(temp, filename);
} catch (const std::exception& e) {
    LOG_WARNING(Common_Filesystem, "Failed to compact pipeline cache file: {}", e.what());
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path{filename}.concat(".tmp"), ec);
}
} // Anonymous namespace

bool MigrateLegacyPipelines(std::stop_token stop_loading, const std::filesystem::path& legacy,
                            const std::filesystem::path& store, uint32_t cache_version,
                            size_t compute_key_size, size_t graphics_key_size,
                            std::string_view context, size_t& migrated) {
    migrated = 0;
    std::ifstream file(legacy, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return false;
    }
    try {
        file.exceptions(std::ifstream::failbit);
        const std::streampos end{file.tellg()};
        file.seekg(0, std::ios::beg);
        std::array<char, 8> magic_number;
        uint32_t version{};
        file.read(magic_number.data(), magic_number.size())
            .read(reinterpret_cast<char*>(&version), sizeof(version));
        if (magic_number != MAGIC_NUMBER || version != cache_version) {
            return true;
        }
        while (file.tellg() != end) {
            if (stop_loading.stop_requested()) {
                return false;
            }
            uint32_t num_envs{};
            file.read(reinterpret_cast<char*>(&num_envs), sizeof(num_envs));
            if (num_envs == 0 || num_envs > 6) {
                break;
            }
            CacheStore::Record record;
            Shader::Stage stage{};
            for (uint32_t index = 0; index < num_envs; ++index) {
                // Validate through the regular loader, then keep the exact bytes.
                const std::streampos begin{file.tellg()};
                FileEnvironment env;
                env.Deserialize(file);
                if (index == 0) {
                    stage = env.ShaderStage();
                }
                const std::streampos finish{file.tellg()};
                std::string bytes(static_cast<size_t>(finish - begin), '\0');
                file.seekg(begin);
                file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                record.environments.emplace_back(std::move(bytes));
            }
            if (stage == Shader::Stage::Compute && num_envs != 1) {
                break;
            }
            record.key.resize(stage == Shader::Stage::Compute ? compute_key_size : graphics_key_size);
            file.read(record.key.data(), static_cast<std::streamsize>(record.key.size()));
            CacheStore::Append(store, cache_version, record, nullptr, context);
            ++migrated;
        }
    } catch (const std::ios_base::failure& e) {
        LOG_WARNING(Common_Filesystem, "Legacy pipeline cache ends early: {}", e.what());
    }
    return true;
}

void LoadPipelines(
    std::stop_token stop_loading, const std::filesystem::path& filename, uint32_t expected_cache_version,
    Common::UniqueFunction<bool, std::istream&, FileEnvironment> load_compute,
    Common::UniqueFunction<bool, std::istream&, std::vector<FileEnvironment>> load_graphics) try {
    if (filename.extension() == ".nxc") {
        for (const CacheStore::Record& record : CacheStore::Read(filename, expected_cache_version)) {
            if (stop_loading.stop_requested()) return;
            std::vector<FileEnvironment> envs;
            for (const SharedShaderBytes& bytes : record.environments) {
                std::istringstream stream(bytes.String(), std::ios::binary);
                FileEnvironment env; env.Deserialize(stream); envs.push_back(std::move(env));
            }
            std::istringstream key(record.key, std::ios::binary);
            key.exceptions(std::ios::failbit | std::ios::badbit);
            if (envs.front().ShaderStage() == Shader::Stage::Compute) {
                if (envs.size() != 1) throw std::ios_base::failure("Invalid compute stage count");
                load_compute(key, std::move(envs.front()));
            } else load_graphics(key, std::move(envs));
        }
        return;
    }
    std::ifstream file(filename, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return;
    }
    file.exceptions(std::ifstream::failbit);
    const std::streampos end{file.tellg()};
    file.seekg(0, std::ios::beg);

    std::array<char, 8> magic_number;
    uint32_t cache_version;
    file.read(magic_number.data(), magic_number.size())
        .read(reinterpret_cast<char*>(&cache_version), sizeof(cache_version));
    if (magic_number != MAGIC_NUMBER || cache_version != expected_cache_version) {
        file.close();
        if (Common::FS::RemoveFile(filename)) {
            if (magic_number != MAGIC_NUMBER) {
                LOG_ERROR(Common_Filesystem, "Invalid pipeline cache file");
            }
            if (cache_version != expected_cache_version) {
                LOG_INFO(Common_Filesystem, "Deleting old pipeline cache");
            }
        } else {
            LOG_ERROR(Common_Filesystem,
                      "Invalid pipeline cache file and failed to delete it in \"{}\"",
                      Common::FS::PathToUTF8String(filename));
        }
        return;
    }
    // Byte ranges of the records to keep, the header included
    std::vector<std::pair<std::streamoff, std::streamoff>> kept{{0, file.tellg()}};
    bool dropped{};
    while (file.tellg() != end) {
        if (stop_loading.stop_requested()) {
            return;
        }
        const std::streamoff record_start{file.tellg()};
        uint32_t num_envs{};
        file.read(reinterpret_cast<char*>(&num_envs), sizeof(num_envs));
        if (num_envs == 0 || num_envs > 6) {
            throw std::ios_base::failure("Invalid shader cache stage count");
        }
        std::vector<FileEnvironment> envs(num_envs);
        for (FileEnvironment& env : envs) {
            env.Deserialize(file);
        }
        bool keep{};
        if (envs.front().ShaderStage() == Shader::Stage::Compute) {
            if (envs.size() != 1) {
                throw std::ios_base::failure("Invalid compute shader cache stage count");
            }
            keep = load_compute(file, std::move(envs.front()));
        } else {
            keep = load_graphics(file, std::move(envs));
        }
        const std::streamoff record_end{file.tellg()};
        if (!keep) {
            dropped = true;
        } else if (kept.back().second == record_start) {
            kept.back().second = record_end;
        } else {
            kept.emplace_back(record_start, record_end);
        }
    }
    if (dropped) {
        CompactPipelineCache(file, filename, kept);
    }

} catch (const std::ios_base::failure& e) {
    LOG_ERROR(Common_Filesystem, "{}", e.what());
    if (!Common::FS::RemoveFile(filename)) {
        LOG_ERROR(Common_Filesystem, "Failed to delete pipeline cache file {}",
                  Common::FS::PathToUTF8String(filename));
    }
}

} // namespace VideoCommon
