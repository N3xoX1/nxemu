// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdint>
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/shader_environment.h"
#include <utility>
#include "yuzu_video_core/shader_profile_hash.h"
#include <span>
#include <vector>

namespace VideoCommon::ShaderProfile::Audit
{
// Offline validation against captured game inputs. UINT32_MAX means the bank
// was demonstrably read but its full size was not captured: it satisfies only
// the enabled-bank test and cannot match an actual guest size dependency.
class CapturedEnvironment final : public Shader::Environment {
    FileEnvironment& source;
    bool hle;
public:
    CapturedEnvironment(FileEnvironment& env,bool hle_) : source(env),hle(hle_) {
        sph=env.SPH();gp_passthrough_mask=env.GpPassthroughMask();
        stage=env.ShaderStage();start_address=env.StartAddress();
    }
    uint64_t ReadInstruction(uint32_t address) override {return source.ReadInstruction(address);}
    uint32_t ReadCbufValue(uint32_t bank,uint32_t offset) override {return source.ReadCbufValue(bank,offset);}
    uint32_t ReadCbufSize(uint32_t bank) override {
        const uint32_t size=source.ReadCbufSize(bank);
        return size?size:source.HasCapturedCbufBank(bank)?UINT32_MAX:0;
    }
    uint32_t ReadTextureTableSize() override {return source.ReadTextureTableSize();}
    std::optional<Shader::TexturePoolInfo> ReadTexturePoolInfo() override {return source.ReadTexturePoolInfo();}
    Shader::TextureType ReadTextureType(uint32_t handle) override {return source.ReadTextureType(handle);}
    Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t handle) override {return source.ReadTexturePixelFormat(handle);}
    bool IsTexturePixelFormatInteger(uint32_t handle) override {return source.IsTexturePixelFormatInteger(handle);}
    uint32_t ReadTextureSamples(uint32_t handle) override {return source.ReadTextureSamples(handle);}
    Shader::TextureNumericType ReadTextureNumericType(uint32_t handle) override {return source.ReadTextureNumericType(handle);}
    // The source answers for the numeric types and handles that an older cache does not hold
    uint32_t ReadTextureQuery(const Shader::TextureHandleSource& handle,Shader::TextureQueryKind kind) override {return source.ReadTextureQuery(handle,kind);}
    uint32_t ReadViewportTransformState() override {return source.ReadViewportTransformState();}
    uint32_t TextureBoundBuffer() const override {return source.TextureBoundBuffer();}
    uint32_t LocalMemorySize() const override {return source.LocalMemorySize();}
    uint32_t SharedMemorySize() const override {return source.SharedMemorySize();}
    std::array<uint32_t,3> WorkgroupSize() const override {return source.WorkgroupSize();}
    bool HasHLEMacroState() const override {return hle;}
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t bank,uint32_t offset) override {return source.GetReplaceConstBuffer(bank,offset);}
    void Dump(uint64_t,uint64_t) override {}
};
// Enabled only by an explicit offline startup audit. Reports contain hashes,
// never SPIR-V or guest instructions. Normal draw execution does not use this.
struct Capture {
    std::vector<std::string> spirv;
    std::vector<std::pair<size_t, Shader::Info>> interfaces;
    bool interfaces_captured{};
    bool has_vtg{};
    bool rasterizes_lines{};
    bool operator==(const Capture&) const = default;
};
inline thread_local Capture* current{};
inline void Record(std::span<const uint32_t> code)
{
    if (current) current->spirv.push_back(ResourceSha256(std::string_view(
        reinterpret_cast<const char *>(code.data()), code.size_bytes())));
}
class Context
{
public:
    explicit Context(Capture & hashes) :
        previous(current)
    {
        current = &hashes;
    }
    ~Context()
    {
        current = previous;
    }
    Context(const Context &) = delete;

private:
    Capture* previous;
};
} // namespace VideoCommon::ShaderProfile::Audit
