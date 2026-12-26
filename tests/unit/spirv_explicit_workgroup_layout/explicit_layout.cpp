// SPDX-FileCopyrightText: Copyright 2026 NXEmu Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// SPV_KHR_workgroup_memory_explicit_layout requires SPIR-V 1.4, but its Vulkan extension,
// VK_KHR_workgroup_memory_explicit_layout, only depends on Vulkan 1.1. A device can report the
// extension while it accepts no SPIR-V newer than 1.3: Vulkan 1.1 without VK_KHR_spirv_1_4. Compute
// shaders that use shared memory of every width, and the atomics that have their own explicit
// layout paths, are emitted through the production SPIR-V backend for Vulkan 1.1, 1.2 and 1.3
// devices, with and without VK_KHR_spirv_1_4 and the layout extension, at the SPIR-V version the
// Vulkan renderer picks for each: 1.3, 1.4 with VK_KHR_spirv_1_4, 1.5 on Vulkan 1.2 and 1.6 on
// Vulkan 1.3. Vulkan 1.2 takes SPIR-V 1.5 in core, so a device that no longer lists the promoted
// VK_KHR_spirv_1_4 must still get the explicit layout. Each module is checked directly: shared
// memory is laid out explicitly exactly when the extension is reported and the module is SPIR-V
// 1.4 or newer. Laid out, it declares the extension and its capability,
// and every Workgroup variable is an Aliased Block; otherwise none of them appears. If
// NXEMU_SPIRV_VAL names spirv-val, each module is also validated for the Vulkan environment of its
// device.

#include <array>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <spirv/unified1/spirv.hpp11>

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/bindings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/object_pool.h"
#include "yuzu_video_core/vulkan_common/spirv_version.h"

VideoSettings videoSettings{};
namespace IR = Shader::IR;
using Shader::Stage;

namespace {
constexpr uint32_t SPIRV_1_3 = 0x00010300;
constexpr uint32_t SPIRV_1_4 = 0x00010400;
constexpr uint32_t SPIRV_1_5 = 0x00010500;
constexpr uint32_t SPIRV_1_6 = 0x00010600;

constexpr uint32_t VULKAN_1_1 = Vulkan::MakeApiVersion(1, 1);
constexpr uint32_t VULKAN_1_2 = Vulkan::MakeApiVersion(1, 2);
constexpr uint32_t VULKAN_1_3 = Vulkan::MakeApiVersion(1, 3);

// The version the Vulkan renderer gives the shader profile of each kind of device
static_assert(Vulkan::SupportedSpirvVersion(VULKAN_1_1, false) == SPIRV_1_3);
static_assert(Vulkan::SupportedSpirvVersion(VULKAN_1_1, true) == SPIRV_1_4);
static_assert(Vulkan::SupportedSpirvVersion(VULKAN_1_2, false) == SPIRV_1_5);
static_assert(Vulkan::SupportedSpirvVersion(VULKAN_1_2, true) == SPIRV_1_5);
static_assert(Vulkan::SupportedSpirvVersion(VULKAN_1_3, false) == SPIRV_1_6);
static_assert(Vulkan::SupportedSpirvVersion(VULKAN_1_3, true) == SPIRV_1_6);
static_assert(Vulkan::SupportedSpirvVersion(Vulkan::MakeApiVersion(1, 4), false) == SPIRV_1_6);

constexpr const char* EXTENSION = "SPV_KHR_workgroup_memory_explicit_layout";

class Environment final : public Shader::Environment {
public:
    Environment() {
        stage = Stage::Compute;
    }
    uint64_t ReadInstruction(uint32_t) override {
        return 0;
    }
    uint32_t ReadCbufValue(uint32_t, uint32_t) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(uint32_t) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(uint32_t) override {
        return false;
    }
    uint32_t ReadViewportTransformState() override {
        return 0;
    }
    uint32_t TextureBoundBuffer() const override {
        return 2;
    }
    uint32_t LocalMemorySize() const override {
        return 0;
    }
    uint32_t SharedMemorySize() const override {
        return 256;
    }
    std::array<uint32_t, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t, uint32_t) override {
        return std::nullopt;
    }
    void Dump(uint64_t, uint64_t) override {}
};

using Build = void (*)(IR::IREmitter&);

// Loads and stores of 8, 16, 32, 64 and 128 bits, signed and unsigned
void LoadsAndStores(IR::IREmitter& ir) {
    const IR::U32 offset{ir.ShiftLeftLogical(ir.LocalInvocationIdX(), ir.Imm32(4))};
    for (const int bits : {8, 16, 32, 64, 128}) {
        ir.WriteShared(bits, offset, ir.LoadShared(bits, false, ir.Imm32(0)));
    }
    ir.WriteShared(8, ir.Imm32(1), ir.LoadShared(8, true, offset));
    ir.WriteShared(16, ir.Imm32(2), ir.LoadShared(16, true, offset));
}

// A native atomic, the compare and swap loop of the increment and the 64-bit exchange
void Atomics(IR::IREmitter& ir) {
    const IR::U32 offset{ir.ShiftLeftLogical(ir.LocalInvocationIdX(), ir.Imm32(3))};
    const IR::U32 added{ir.SharedAtomicIAdd(offset, ir.Imm32(1))};
    const IR::U32 incremented{ir.SharedAtomicInc(ir.Imm32(4), added)};
    const IR::U64 packed{ir.PackUint2x32(ir.CompositeConstruct(incremented, added))};
    const IR::U64 exchanged{ir.SharedAtomicExchange(offset, packed)};
    ir.WriteShared(64, ir.Imm32(8), ir.UnpackUint2x32(exchanged));
}

struct Case {
    std::string name;
    Build build;
    /// Vulkan version of the device
    uint32_t api;
    /// SPIR-V version the renderer picks for the device
    uint32_t spirv;
    /// The device reports VK_KHR_workgroup_memory_explicit_layout
    bool explicit_layout;
};

std::vector<uint32_t> Compile(const Case& test) {
    Shader::ObjectPool<IR::Inst> inst_pool{64};
    Shader::ObjectPool<IR::Block> block_pool{4};
    IR::Block* const block = block_pool.Create(inst_pool);
    IR::IREmitter ir{*block};
    test.build(ir);
    IR::Program program{};
    program.stage = Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.shared_memory_size = 256;
    program.blocks.push_back(block);
    program.post_order_blocks.push_back(block);
    program.syntax_list.push_back(
        {.data{.block = block}, .type = IR::AbstractSyntaxNode::Type::Block});
    program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});
    Environment env;
    Shader::Optimization::CollectShaderInfoPass(env, program);

    // The device features the explicit layout paths use, as Vulkan requires them for it
    Shader::Profile profile{};
    profile.supported_spirv = test.spirv;
    profile.support_int8 = true;
    profile.support_int16 = true;
    profile.support_int64 = true;
    profile.support_int64_atomics = true;
    profile.support_explicit_workgroup_layout = test.explicit_layout;
    Shader::RuntimeInfo runtime{};
    Shader::Backend::Bindings bindings{};
    return Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

bool IsLayoutCapability(spv::Capability capability) {
    return capability == spv::Capability::WorkgroupMemoryExplicitLayoutKHR ||
           capability == spv::Capability::WorkgroupMemoryExplicitLayout8BitAccessKHR ||
           capability == spv::Capability::WorkgroupMemoryExplicitLayout16BitAccessKHR;
}

std::string VersionName(uint32_t version) {
    return std::to_string(version >> 16) + "." + std::to_string((version >> 8) & 0xff);
}

// Checks the module directly; returns every violation
std::vector<std::string> Inspect(const std::vector<uint32_t>& words, const Case& test) {
    if (words.size() < 5) {
        return {"no module header"};
    }
    bool extension{};
    bool layout_capability{};
    bool any_layout_capability{};
    std::map<uint32_t, std::set<spv::Decoration>> decorations;
    std::map<uint32_t, uint32_t> pointees;
    std::vector<std::pair<uint32_t, uint32_t>> workgroup_variables; // (pointer type, variable)
    for (size_t i = 5; i < words.size();) {
        const uint32_t count = words[i] >> 16;
        if (count == 0 || i + count > words.size()) {
            return {"malformed instruction stream"};
        }
        const spv::Op op = static_cast<spv::Op>(words[i] & 0xffff);
        const uint32_t* const w = words.data() + i;
        switch (op) {
        case spv::Op::OpCapability: {
            const spv::Capability capability = static_cast<spv::Capability>(w[1]);
            any_layout_capability |= IsLayoutCapability(capability);
            layout_capability |= capability == spv::Capability::WorkgroupMemoryExplicitLayoutKHR;
            break;
        }
        case spv::Op::OpExtension:
            extension |= std::string{reinterpret_cast<const char*>(w + 1)} == EXTENSION;
            break;
        case spv::Op::OpDecorate:
            decorations[w[1]].insert(static_cast<spv::Decoration>(w[2]));
            break;
        case spv::Op::OpTypePointer:
            pointees[w[1]] = w[3];
            break;
        case spv::Op::OpVariable:
            if (static_cast<spv::StorageClass>(w[3]) == spv::StorageClass::Workgroup) {
                workgroup_variables.emplace_back(w[1], w[2]);
            }
            break;
        default:
            break;
        }
        i += count;
    }
    std::vector<std::string> errors;
    if (words[1] != test.spirv) {
        errors.push_back("module is SPIR-V " + VersionName(words[1]));
    }
    if (workgroup_variables.empty()) {
        errors.push_back("no Workgroup variable");
    }
    size_t blocks{};
    size_t aliased{};
    for (const std::pair<uint32_t, uint32_t>& variable : workgroup_variables) {
        blocks += decorations[pointees[variable.first]].contains(spv::Decoration::Block) ? 1 : 0;
        aliased += decorations[variable.second].contains(spv::Decoration::Aliased) ? 1 : 0;
    }
    const std::string count = std::to_string(workgroup_variables.size());
    if (test.explicit_layout && test.spirv >= SPIRV_1_4) {
        if (!extension) {
            errors.push_back(std::string{"does not declare "} + EXTENSION);
        }
        if (!layout_capability) {
            errors.push_back("does not declare WorkgroupMemoryExplicitLayoutKHR");
        }
        if (blocks != workgroup_variables.size()) {
            errors.push_back(std::to_string(blocks) + " of " + count +
                             " Workgroup variables are Blocks");
        }
        if (workgroup_variables.size() > 1 && aliased != workgroup_variables.size()) {
            errors.push_back(std::to_string(aliased) + " of " + count +
                             " Workgroup Blocks are Aliased");
        }
        return errors;
    }
    // The extension requires SPIR-V 1.4: an older module must lay out nothing
    if (extension) {
        errors.push_back(std::string{"declares "} + EXTENSION);
    }
    if (any_layout_capability) {
        errors.push_back("declares a WorkgroupMemoryExplicitLayout capability");
    }
    if (blocks != 0) {
        errors.push_back(std::to_string(blocks) + " of " + count +
                         " Workgroup variables are Blocks");
    }
    return errors;
}

std::string Run(const std::string& command) {
#ifdef _WIN32
    FILE* const pipe = _popen(("\"" + command + " 2>&1\"").c_str(), "r");
#else
    FILE* const pipe = popen((command + " 2>&1").c_str(), "r");
#endif
    if (pipe == nullptr) {
        return {};
    }
    std::string output;
    char buffer[256];
    while (std::fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        output += buffer;
    }
#ifdef _WIN32
    _pclose(pipe);
#else
    pclose(pipe);
#endif
    return output;
}

const char* Validator() {
    const char* const validator = std::getenv("NXEMU_SPIRV_VAL");
    return validator == nullptr || *validator == '\0' ? nullptr : validator;
}

/// Whether the validator knows SPIR-V 1.6, whose Vulkan environment came with SPIRV-Tools 2022.1
bool ValidatorKnowsSpirv16(const char* validator) {
    return Run(std::string{"\""} + validator + "\" --help").find("vulkan1.3") != std::string::npos;
}

/// Validates the module with spirv-val when NXEMU_SPIRV_VAL names it and it knows the version
bool Validate(const std::vector<uint32_t>& words, uint32_t api, const std::string& name,
              bool knows_spirv_1_6) {
    const char* const validator = Validator();
    if (validator == nullptr || (words[1] >= SPIRV_1_6 && !knows_spirv_1_6)) {
        return true;
    }
    const std::string path = name + ".spv";
    {
        std::ofstream file{path, std::ios::binary};
        file.write(reinterpret_cast<const char*>(words.data()),
                   static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
    }
    // The Vulkan environment of the device
    const char* const target = api >= VULKAN_1_3       ? "vulkan1.3"
                               : api >= VULKAN_1_2     ? "vulkan1.2"
                               : words[1] >= SPIRV_1_4 ? "vulkan1.1spv1.4"
                                                       : "vulkan1.1";
    const std::string command =
        std::string{"\""} + validator + "\" --target-env " + target + " \"" + path + "\"";
#ifdef _WIN32
    const int result = std::system(("\"" + command + "\"").c_str());
#else
    const int result = std::system(command.c_str());
#endif
    std::remove(path.c_str());
    return result == 0;
}
} // namespace

int main() {
    struct ShaderBuild {
        const char* name;
        Build build;
    };
    const ShaderBuild shaders[]{
        {"loads_stores", LoadsAndStores},
        {"atomics", Atomics},
    };
    std::vector<Case> cases;
    for (const ShaderBuild& shader : shaders) {
        for (const uint32_t api : {VULKAN_1_1, VULKAN_1_2, VULKAN_1_3}) {
            for (const bool spirv_1_4 : {false, true}) {
                for (const bool explicit_layout : {false, true}) {
                    const std::string name =
                        std::string{shader.name} + (explicit_layout ? "_explicit" : "_plain") +
                        "_vulkan1" + std::to_string(api >> 12 & 0x3ff) +
                        (spirv_1_4 ? "_spirv14" : "");
                    cases.push_back({name, shader.build, api,
                                     Vulkan::SupportedSpirvVersion(api, spirv_1_4),
                                     explicit_layout});
                }
            }
        }
    }
    // Asked once: a validator that predates SPIR-V 1.6 only sees the other modules
    const bool knows_spirv_1_6 = Validator() != nullptr && ValidatorKnowsSpirv16(Validator());
    if (Validator() != nullptr && !knows_spirv_1_6) {
        std::fprintf(stderr,
                     "spirv-val predates SPIR-V 1.6: modules of 1.6 are only checked here\n");
    }
    int failures = 0;
    for (const Case& test : cases) {
        const std::string name = test.name + " (SPIR-V " + VersionName(test.spirv) + ")";
        std::vector<std::string> errors;
        try {
            const std::vector<uint32_t> words = Compile(test);
            errors = Inspect(words, test);
            // Validated even after a failed check, to show what spirv-val catches itself
            if (!Validate(words, test.api, "spirv_explicit_workgroup_layout_" + test.name,
                          knows_spirv_1_6)) {
                errors.push_back("spirv-val rejected the module");
            }
        } catch (const std::exception& e) {
            errors.push_back(std::string{"emission threw: "} + e.what());
        }
        failures += errors.empty() ? 0 : 1;
        for (const std::string& error : errors) {
            std::fprintf(stderr, "FAIL %s: %s\n", name.c_str(), error.c_str());
        }
    }
    std::fprintf(stderr, "%d/%zu explicit workgroup layout modules failed\n", failures,
                 cases.size());
    return failures == 0 ? 0 : 1;
}
