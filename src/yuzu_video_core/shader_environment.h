// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "yuzu_video_core/ir/draw_blocks.h"

#include <array>
#include <filesystem>
#include <iosfwd>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/polyfill_thread.h"
#include "common/unique_function.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/compute_command.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/native_program.h"
#include "yuzu_video_core/snapshot_memory_budget.h"
#include "yuzu_video_core/shader_profile_reuse.h"
#include "yuzu_video_core/shader_profile_candidate_budget.h"
#include "yuzu_video_core/shared_shader_bytes.h"

namespace Tegra {
class Memorymanager;
}

namespace VideoCommon {

/// Bit of the size dependency mask set by shaders specialized on the texture pool sizes.
inline constexpr uint32_t TEXTURE_POOL_SIZE_BIT = 1U << 31;

/// Sizes of the graphics texture and sampler tables indexed by runtime handles.
[[nodiscard]] Shader::TexturePoolInfo GraphicsTexturePoolInfo(const IR::ResourceTablesBlock& block);

/// Sizes of the compute texture and sampler tables indexed by runtime handles.
[[nodiscard]] Shader::TexturePoolInfo ComputeTexturePoolInfo(
    const IR::ComputeCommand& command);

class GenericEnvironment : public Shader::Environment {
public:
    explicit GenericEnvironment() = default;
    explicit GenericEnvironment(Tegra::MemoryManager& gpu_memory_, GPUVAddr program_base_,
                                uint32_t start_address_);

    ~GenericEnvironment() override;

    [[nodiscard]] uint32_t TextureBoundBuffer() const final;

    [[nodiscard]] uint32_t LocalMemorySize() const final;

    [[nodiscard]] uint32_t SharedMemorySize() const final;

    [[nodiscard]] std::array<uint32_t, 3> WorkgroupSize() const final;

    [[nodiscard]] uint64_t ReadInstruction(uint32_t address) final;

    [[nodiscard]] uint32_t TranslateProgramAddress(uint32_t address) const final;

    [[nodiscard]] bool IsNativeProgram() const final {
        return native_program != nullptr;
    }

    [[nodiscard]] bool IsAmpereCode() const final {
        return native_program != nullptr && native_program->ampere_code;
    }

    [[nodiscard]] std::optional<uint64_t> Analyze();

    void SetCachedSize(size_t size_bytes);

    void SetCachedCode(std::shared_ptr<const std::vector<uint64_t>> code_, size_t size_bytes);

    std::shared_ptr<const std::vector<uint64_t>> ShareCachedCode(size_t size_bytes);

    /// Uses the code of a converted Switch 2 program, which has its own addresses starting at zero.
    void SetNativeProgram(std::shared_ptr<const NativeProgram> program);

    void SetQueryRecording(bool enabled) noexcept { recording_queries=enabled; }

    [[nodiscard]] const std::shared_ptr<const std::vector<uint64_t>>& CachedProgram() const noexcept { return shared_code; }

    [[nodiscard]] size_t CachedSizeWords() const noexcept;

    [[nodiscard]] size_t CachedSizeBytes() const noexcept;

    [[nodiscard]] size_t ReadSizeBytes() const noexcept;

    [[nodiscard]] bool CanBeSerialized() const noexcept;

    [[nodiscard]] uint64_t CalculateHash() const;

    void Dump(uint64_t pipeline_hash, uint64_t shader_hash) override;

    void Serialize(std::ostream& file) const;

    bool HasHLEMacroState() const override {
        return has_hle_engine_state;
    }

    bool HasCbufReplacements() const noexcept {
        return !cbuf_replacements.empty();
    }

    // Banks whose bound sizes were actually queried during shader translation.
    [[nodiscard]] uint32_t CbufSizeMask() const noexcept;

protected:
    std::span<const uint64_t> Code() const noexcept {
        return shared_code ? std::span<const uint64_t>(*shared_code) : std::span<const uint64_t>(code);
    }
    std::optional<uint64_t> TryFindSize();

    /// Returns true when a value read from guest memory points to mapped memory.
    [[nodiscard]] static bool IsMappedPointer(const Tegra::MemoryManager& gpu_memory, uint64_t value);

    /// Returns std::nullopt when the handle points outside of the texture table, which the
    /// texture cache binds as a null image view.
    std::optional<Tegra::Texture::TICEntry> ReadTextureInfo(GPUVAddr tic_addr, uint32_t tic_limit,
                                                            bool via_header_index, uint32_t raw);

    Tegra::MemoryManager* gpu_memory{};
    GPUVAddr program_base{};

    std::vector<uint64_t> code;
    std::shared_ptr<const std::vector<uint64_t>> shared_code;
    std::shared_ptr<const NativeProgram> native_program;
    std::unordered_map<uint32_t, Shader::TextureType> texture_types;
    std::unordered_map<uint32_t, Shader::TexturePixelFormat> texture_pixel_formats;
    std::unordered_map<uint64_t, uint32_t> cbuf_values;
    std::unordered_map<uint64_t, Shader::ReplaceConstant> cbuf_replacements;

    uint32_t local_memory_size{};
    uint32_t texture_bound{};
    uint32_t shared_memory_size{};
    std::array<uint32_t, 3> workgroup_size{};

    uint32_t read_lowest = std::numeric_limits<uint32_t>::max();
    uint32_t read_highest = 0;

    uint32_t cached_lowest = std::numeric_limits<uint32_t>::max();
    uint32_t cached_highest = 0;
    uint32_t initial_offset = 0;

    uint32_t viewport_transform_state = 1;

    bool has_unbound_instructions = false;
    bool has_hle_engine_state = false;
    bool frozen = false;
    bool recording_queries = true;
};

class GraphicsEnvironment final : public GenericEnvironment {
public:
    struct Snapshot {
        struct ConstantBuffer {
            size_t data_offset{};
            uint32_t size{};
            bool enabled{};
        };

        std::array<std::array<ConstantBuffer, Tegra::Engines::Maxwell3D::Regs::MaxConstBuffers>,
                   Tegra::Engines::Maxwell3D::Regs::MaxShaderStage>
            constant_buffers{};
        std::vector<uint8_t> constant_buffer_data;
        // Whether a pointer to mapped memory starts at each byte of the constant buffers.
        // Only filled for Switch 2 programs.
        std::vector<bool> storage_pointers;
        // Shared between snapshots while the guest descriptor table is unchanged.
        std::shared_ptr<const std::vector<Tegra::Texture::TICEntry>> texture_descriptors;
        std::unordered_map<uint64_t, Shader::ReplaceConstant> cbuf_replacements;
        Shader::TexturePoolInfo texture_pool{};
        uint32_t texture_limit{};
        uint32_t viewport_transform_state{1};
        bool via_header_index{};
    };

    explicit GraphicsEnvironment() = default;
    explicit GraphicsEnvironment(Tegra::Engines::Maxwell3D& maxwell3d_,
                                 Tegra::MemoryManager& gpu_memory_,
                                 Tegra::Engines::Maxwell3D::Regs::ShaderType program,
                                 const IR::DrawBlocks& draw, GPUVAddr program_base_, uint32_t start_address_,
                                 std::shared_ptr<const std::vector<uint64_t>> cached_code = {},
                                 size_t cached_size = 0,
                                 std::shared_ptr<const NativeProgram> native = {});

    ~GraphicsEnvironment() override = default;

    // Reuses the texture descriptor copy of the previous capture when the guest
    // table did not change. Only accessed by the thread that captures snapshots.
    struct SnapshotCache {
        SnapshotMemoryBudget memory{64 * 1024 * 1024};
        GPUVAddr texture_address{};
        std::shared_ptr<const std::vector<Tegra::Texture::TICEntry>> texture_descriptors;
    };

    // Returns null when the bounded snapshot budget cannot accommodate the capture.
    [[nodiscard]] static std::shared_ptr<const Snapshot> CaptureSnapshot(
        Tegra::Engines::Maxwell3D& maxwell3d, Tegra::MemoryManager& gpu_memory,
        const IR::DrawBlocks& draw, uint32_t active_stage_mask, SnapshotCache& cache);

    void SetSnapshot(std::shared_ptr<const Snapshot> snapshot_);

    void ReleaseSnapshot();

    uint32_t ReadCbufValue(uint32_t cbuf_index, uint32_t cbuf_offset) override;

    uint32_t ReadCbufSize(uint32_t cbuf_index) override;

    bool IsCbufStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset) override;

    std::optional<Shader::TexturePoolInfo> ReadTexturePoolInfo() override;

    Shader::TextureType ReadTextureType(uint32_t handle) override;

    Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t handle) override;

    bool IsTexturePixelFormatInteger(uint32_t handle) override;

    uint32_t ReadTextureSamples(uint32_t handle) override;

    Shader::TextureNumericType ReadTextureNumericType(uint32_t handle) override;

    uint32_t ReadViewportTransformState() override;

    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t bank, uint32_t offset) override;

private:
    [[nodiscard]] std::optional<Tegra::Texture::TICEntry> ReadSnapshotTextureInfo(uint32_t raw) const;

    IR::ResourceTablesBlock tables{};
    uint32_t viewport_transform{};
    Tegra::Engines::Maxwell3D* maxwell3d{};
    std::shared_ptr<const Snapshot> snapshot;
    size_t stage_index{};
};

class ComputeEnvironment final : public GenericEnvironment {
public:
    explicit ComputeEnvironment() = default;
    explicit ComputeEnvironment(const IR::ComputeCommand& command_,
                                Tegra::MemoryManager& gpu_memory_, GPUVAddr program_base_,
                                uint32_t start_address_,
                                std::shared_ptr<const NativeProgram> native = {});

    ~ComputeEnvironment() override = default;

    [[nodiscard]] uint32_t LocalMemoryHighSize() const override {
        return local_memory_high_size;
    }

    uint32_t ReadCbufValue(uint32_t cbuf_index, uint32_t cbuf_offset) override;

    uint32_t ReadCbufSize(uint32_t cbuf_index) override;

    bool IsCbufStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset) override;

    bool IsCbufIndirectStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset,
                                            uint32_t indirect_offset) override;

    uint32_t ReadTextureTableSize() override;

    std::optional<Shader::TexturePoolInfo> ReadTexturePoolInfo() override;

    Shader::TextureType ReadTextureType(uint32_t handle) override;

    Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t handle) override;

    bool IsTexturePixelFormatInteger(uint32_t handle) override;

    uint32_t ReadTextureSamples(uint32_t handle) override;

    Shader::TextureNumericType ReadTextureNumericType(uint32_t handle) override;

    uint32_t ReadViewportTransformState() override;

    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(
        [[maybe_unused]] uint32_t bank, [[maybe_unused]] uint32_t offset) override {
        return std::nullopt;
    }

private:
    IR::ComputeCommand compute_command{};
    uint32_t local_memory_high_size{};
};

/// Reads a constant of the bound compute launch, if there is one at that place.
[[nodiscard]] std::optional<uint32_t> ReadComputeConstant(const VideoCommon::IR::ComputeCommand& qmd,
                                                          Tegra::MemoryManager& gpu_memory,
                                                          uint32_t bank, uint32_t offset);

class FileEnvironment final : public Shader::Environment {
public:
    FileEnvironment() = default;
    ~FileEnvironment() override = default;

    FileEnvironment& operator=(FileEnvironment&&) noexcept = default;
    FileEnvironment(FileEnvironment&&) noexcept = default;

    FileEnvironment& operator=(const FileEnvironment&) = delete;
    [[nodiscard]] FileEnvironment CloneForDiagnostic() const { return FileEnvironment(*this); }
    [[nodiscard]] const std::string& CompilationIdentity() const noexcept { return compilation_identity; }
    [[nodiscard]] size_t SharedCodeBytes() const noexcept { return code ? code->size() * sizeof(uint64_t) : 0; }

    void Deserialize(std::istream& file, std::shared_ptr<const std::vector<uint64_t>> shared_program = {},
                     std::string_view program_fingerprint = {});
    [[nodiscard]] std::shared_ptr<const std::vector<uint64_t>> ProgramStorage() const noexcept { return code; }

    void BeginReuseProof(bool hle) {
        reuse_hle=hle;reuse_proof_complete=false;reuse_viewport_queried=false;reuse_missing_pool=false;
        replacement_queries.clear();
        semantic_textures = {};
    }
    [[nodiscard]] uint32_t ReadTextureQuery(const Shader::TextureHandleSource& source,
                                     Shader::TextureQueryKind kind) override;
    // No instruction reads occur after synchronous pipeline preparation.
    void SealReuseProof(bool relative_safe) noexcept {
        reuse_relative_safe=relative_safe;reuse_proof_complete=true;code.reset();
    }
    [[nodiscard]] const std::string& ProgramDigest() const noexcept { return program_digest; }
    [[nodiscard]] size_t ProgramBytes() const noexcept { return program_bytes; }
    [[nodiscard]] bool HasReusableProgramLayout() const noexcept {
        return program_bytes && read_lowest==start_address && read_highest>=read_lowest &&
               uint64_t{read_highest}-read_lowest+sizeof(uint64_t)==program_bytes;
    }
    [[nodiscard]] bool ReusableAt(uint32_t target) const noexcept {
        return reuse_proof_complete && reuse_relative_safe && start_address%32==target%32 &&
               program_bytes<=UINT32_MAX-target;
    }
    [[nodiscard]] size_t ReuseProofBytes() const noexcept { return (replacement_queries.size()+semantic_textures.Units()+ShaderProfile::CandidateWarmupBudget::BaseProofUnits)*ShaderProfile::CandidateWarmupBudget::ProofUnitBytes; }
    [[nodiscard]] ShaderProfile::DependencyProof ReuseProof() const noexcept {
        return {stage,start_address,local_memory_size,shared_memory_size,texture_bound,
            viewport_transform_state,workgroup_size,sph,gp_passthrough_mask,
            texture_types,texture_pixel_formats,cbuf_values,cbuf_replacements,
            &replacement_queries,reuse_proof_complete,reuse_hle.value_or(false),reuse_viewport_queried,reuse_missing_pool,&semantic_textures};
    }

    // A shared host key does not prove that compilation inputs are equivalent.
    [[nodiscard]] bool HasSameCompilationInputs(const FileEnvironment& other) const noexcept;
    [[nodiscard]] size_t CompilationInputBytes() const noexcept;
    [[nodiscard]] bool HasCapturedCbufBank(uint32_t bank) const noexcept {
        return std::ranges::any_of(cbuf_values,[bank](const auto& entry) {
            return entry.first>>32==bank && static_cast<uint32_t>(entry.first)!=UINT32_MAX;
        });
    }
    [[nodiscard]] uint32_t CompilationDifferenceMask(const FileEnvironment& other) const noexcept;

    // Records which questions the next translation asks (TakeQuestions). hle: translate as for an HLE macro
    // draw, asking about every constant buffer replacement.
    void TrackQuestions(bool hle = false) { asked.emplace(); asked->hle = hle; }
    [[nodiscard]] std::optional<ShaderProfile::AskedQuestions> TakeQuestions() { return std::exchange(asked, std::nullopt); }
    // A synthetic environment's questions answered by a live draw: the constant buffer reads its translation
    // asked, the texture queries of the handles those reads return there, and the draw's own state. Empty,
    // with the reason in mismatch, when an answer differs in a way the translated code depends on.
    // relocatable: the program runs unchanged at the live start address. The answered environment holds the
    // asked questions only, as a recorded one does.
    [[nodiscard]] std::optional<FileEnvironment> AnswerLive(Shader::Environment& live, bool relocatable,
                                                            const ShaderProfile::AskedQuestions& questions,
                                                            const char*& mismatch) const;
    // The stored form GenericEnvironment::Serialize writes, which Deserialize reads.
    void Serialize(std::ostream& file) const;

    [[nodiscard]] uint64_t ReadInstruction(uint32_t address) override;

    [[nodiscard]] uint32_t TranslateProgramAddress(uint32_t address) const override;

    [[nodiscard]] bool IsNativeProgram() const override {
        return native;
    }

    [[nodiscard]] bool IsAmpereCode() const override {
        return ampere_code;
    }

    [[nodiscard]] uint32_t LocalMemoryHighSize() const override {
        return local_memory_high_size;
    }

    [[nodiscard]] bool IsCbufStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset) override;

    [[nodiscard]] bool IsCbufIndirectStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset,
                                                          uint32_t indirect_offset) override;

    [[nodiscard]] uint32_t ReadCbufValue(uint32_t cbuf_index, uint32_t cbuf_offset) override;

    [[nodiscard]] uint32_t ReadCbufSize(uint32_t cbuf_index) override;

    [[nodiscard]] uint32_t ReadTextureTableSize() override;

    [[nodiscard]] std::optional<Shader::TexturePoolInfo> ReadTexturePoolInfo() override;

    [[nodiscard]] uint32_t CbufSizeMask() const noexcept;

    [[nodiscard]] Shader::TextureType ReadTextureType(uint32_t handle) override;

    [[nodiscard]] Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t handle) override;

    [[nodiscard]] bool IsTexturePixelFormatInteger(uint32_t handle) override;

    [[nodiscard]] uint32_t ReadTextureSamples(uint32_t handle) override;

    [[nodiscard]] Shader::TextureNumericType ReadTextureNumericType(uint32_t handle) override;

    [[nodiscard]] uint32_t ReadViewportTransformState() override;

    [[nodiscard]] uint32_t LocalMemorySize() const override;

    [[nodiscard]] uint32_t SharedMemorySize() const override;

    [[nodiscard]] uint32_t TextureBoundBuffer() const override;

    [[nodiscard]] std::array<uint32_t, 3> WorkgroupSize() const override;

    [[nodiscard]] std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t bank,
                                                                               uint32_t offset) override;

    [[nodiscard]] bool HasHLEMacroState() const override {
        return reuse_hle.value_or((asked && asked->hle) || !cbuf_replacements.empty());
    }

    void Dump(uint64_t pipeline_hash, uint64_t shader_hash) override;

private:
    FileEnvironment(const FileEnvironment&) = default;
    std::shared_ptr<const std::vector<uint64_t>> code;
    std::string compilation_identity,program_digest;
    size_t program_bytes{};
    std::optional<bool> reuse_hle;
    [[nodiscard]] bool HoldsTextureNumericType(const Shader::TextureHandleSource& source) const;

    std::optional<ShaderProfile::AskedQuestions> asked;
    bool asking_texture{};
    bool reuse_proof_complete{},reuse_viewport_queried{},reuse_relative_safe{},reuse_missing_pool{};
    std::unordered_map<uint64_t,std::optional<Shader::ReplaceConstant>> replacement_queries;
    ShaderProfile::SemanticTextureProof semantic_textures;
    std::unordered_map<uint32_t, Shader::TextureType> texture_types;
    std::unordered_map<uint32_t, Shader::TexturePixelFormat> texture_pixel_formats;
    std::unordered_map<uint64_t, uint32_t> cbuf_values;
    std::unordered_map<uint64_t, Shader::ReplaceConstant> cbuf_replacements;
    std::array<uint32_t, 3> workgroup_size{};
    uint32_t local_memory_size{};
    uint32_t shared_memory_size{};
    uint32_t texture_bound{};
    uint32_t read_lowest{};
    uint32_t read_highest{};
    uint32_t initial_offset{};
    uint32_t viewport_transform_state = 1;
    uint32_t local_memory_high_size{};
    /// Converted from Switch 2 code: the code ends with the map of original addresses
    bool native{};
    bool ampere_code{};


    [[nodiscard]] bool StoredPointerAnswer(uint64_t key);
};

// A cached environment kept in its stored form until its pipeline is built. Startup
// holds every record at once; decoded environments would copy their query maps per
// pipeline. Copies share the stored bytes and the facts the loader needs.
class StoredEnvironment {
public:
    StoredEnvironment() = default;
    // Validates the bytes with a full decode. A known program_digest skips hashing the program.
    static StoredEnvironment Decode(SharedShaderBytes bytes, std::string_view program_digest = {});
    [[nodiscard]] FileEnvironment Expand() const;

    [[nodiscard]] Shader::Stage ShaderStage() const noexcept { return parts->stage; }
    [[nodiscard]] const Shader::ProgramHeader& SPH() const noexcept { return parts->sph; }
    [[nodiscard]] uint32_t CbufSizeMask() const noexcept { return parts->cbuf_size_mask; }
    [[nodiscard]] bool HasHLEMacroState() const noexcept { return parts->hle; }
    [[nodiscard]] const std::string& CompilationIdentity() const noexcept { return parts->compilation_identity; }
    [[nodiscard]] bool HasSameCompilationInputs(const StoredEnvironment& other) const noexcept {
        return parts == other.parts || parts->compilation_identity == other.parts->compilation_identity;
    }
    // What the decoded environment would hold, for diagnostic size limits.
    [[nodiscard]] size_t CompilationInputBytes() const noexcept { return parts->decoded_bytes; }
    // What a decoded copy still holds once its reuse proof is sealed and its program released.
    [[nodiscard]] size_t SealedBytes() const noexcept { return parts->sealed_bytes; }
    // Bytes retained by this environment and by its program, which other environments can share.
    [[nodiscard]] const void* Identity() const noexcept { return parts.get(); }
    [[nodiscard]] size_t RetainedBytes() const noexcept;
    [[nodiscard]] const void* ProgramIdentity() const noexcept { return parts->bytes.ProgramIdentity(); }
    [[nodiscard]] size_t ProgramBytes() const noexcept {
        return ProgramIdentity() ? parts->bytes.ProgramBytes().size() : 0;
    }

private:
    struct Parts {
        SharedShaderBytes bytes;
        std::string program_digest, compilation_identity;
        Shader::ProgramHeader sph{};
        Shader::Stage stage{};
        uint32_t cbuf_size_mask{};
        size_t decoded_bytes{}, sealed_bytes{};
        bool hle{};
    };
    std::shared_ptr<const Parts> parts;
};

void SerializePipeline(std::span<const char> key, std::span<const GenericEnvironment* const> envs,
                       const std::filesystem::path& filename, uint32_t cache_version, std::string_view context = {});

template <typename Key, typename Envs>
void SerializePipeline(const Key& key, const Envs& envs, const std::filesystem::path& filename,
                       uint32_t cache_version, std::string_view context = {}) {
    static_assert(std::is_trivially_copyable_v<Key>);
    static_assert(std::has_unique_object_representations_v<Key>);
    SerializePipeline(std::span(reinterpret_cast<const char*>(&key), sizeof(key)),
                      std::span(envs.data(), envs.size()), filename, cache_version, context);
}

/// Copies every record of a legacy single-file cache into a local store, associated with
/// context. Already stored records are deduplicated, so an interrupted migration can be
/// repeated. Returns true once the whole legacy file was read; a torn or invalid legacy
/// tail ends it like the legacy loader did.
bool MigrateLegacyPipelines(std::stop_token stop_loading, const std::filesystem::path& legacy,
                            const std::filesystem::path& store, uint32_t cache_version,
                            size_t compute_key_size, size_t graphics_key_size,
                            std::string_view context, size_t& migrated);

/// Loads the pipelines of a cache file. The callbacks return false for a record that is not
/// needed, such as a duplicate of an earlier one, and the file is rewritten without them.
void LoadPipelines(
    std::stop_token stop_loading, const std::filesystem::path& filename, uint32_t expected_cache_version,
    Common::UniqueFunction<bool, std::istream&, FileEnvironment> load_compute,
    Common::UniqueFunction<bool, std::istream&, std::vector<FileEnvironment>> load_graphics);

} // namespace VideoCommon
