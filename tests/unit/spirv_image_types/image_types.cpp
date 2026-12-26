// SPDX-License-Identifier: GPL-2.0-or-later

// Storage image and texture types through the production SPIR-V backend:
// - A storage image or texel buffer declared with a format has that format's sampled type:
//   signed for R8i and R16i, unsigned for the other integer formats (VUID-StandaloneSpirv-
//   Image-04965). Reads and writes bitcast between it and the IR's unsigned values.
// - The capabilities an image type needs are declared with the type, also when no instruction
//   uses the descriptor any more: Sampled1D, SampledCubeArray, Image1D, ImageBuffer and
//   StorageImageExtendedFormats.
// If NXEMU_SPIRV_VAL names spirv-val, each module is also validated with it.

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/bindings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/object_pool.h"

VideoSettings videoSettings{};
namespace IR = Shader::IR;
using Shader::ImageFormat;
using Shader::TextureType;

namespace {
unsigned failures{};
void Check(bool ok, const std::string& label) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", label.c_str());
    }
}

class ComputeEnvironment final : public Shader::Environment {
public:
    ComputeEnvironment() {
        stage = Shader::Stage::Compute;
    }
    uint64_t ReadInstruction(uint32_t) override {
        return 0;
    }
    uint32_t ReadCbufValue(uint32_t, uint32_t) override {
        return 0;
    }
    TextureType ReadTextureType(uint32_t) override {
        return TextureType::Color2D;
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
        return 0;
    }
    uint32_t LocalMemorySize() const override {
        return 0;
    }
    uint32_t SharedMemorySize() const override {
        return 0;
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

struct Program {
    Shader::ObjectPool<IR::Inst> inst_pool{64};
    Shader::ObjectPool<IR::Block> block_pool{4};
    IR::Block* block{block_pool.Create(inst_pool)};
    IR::Program program{};

    Program() {
        program.stage = Shader::Stage::Compute;
        program.workgroup_size = {1, 1, 1};
        program.invocations = 1;
        program.output_vertices = 1;
    }

    void Finish() {
        program.blocks.push_back(block);
        program.post_order_blocks.push_back(block);
        program.syntax_list.push_back(
            {.data{.block = block}, .type = IR::AbstractSyntaxNode::Type::Block});
        program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});
        ComputeEnvironment env;
        Shader::Optimization::CollectShaderInfoPass(env, program);
    }
};

struct ImageType {
    uint32_t sampled_type;
    spv::Dim dim;
    spv::ImageFormat format;
};

struct Module {
    std::vector<uint32_t> words;
    std::set<spv::Capability> capabilities;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> ints; // id -> width, signedness
    std::set<uint32_t> floats;
    std::map<uint32_t, ImageType> images;
    std::map<uint32_t, uint32_t> vectors;             // id -> component type
    std::vector<std::pair<uint32_t, uint32_t>> reads; // result type, image
    std::map<uint32_t, uint32_t> loads;               // result id -> result type
};

void Validate(const std::vector<uint32_t>& words, const std::string& name) {
    const char* const validator{std::getenv("NXEMU_SPIRV_VAL")};
    if (!validator) {
        return;
    }
    const std::string path{"image_types_" + name + ".spv"};
    {
        std::ofstream file{path, std::ios::binary};
        file.write(reinterpret_cast<const char*>(words.data()),
                   static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
    }
    const std::string command{std::string{"\""} + validator + "\" --target-env vulkan1.1 " + path};
    Check(std::system(command.c_str()) == 0, name + " passes spirv-val");
}

Module Emit(IR::Program& program, const std::string& name) {
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.support_typeless_image_loads = true;
    Shader::RuntimeInfo runtime{};
    Shader::Backend::Bindings bindings{};
    Module module;
    module.words = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    for (size_t i = 5; i < module.words.size();) {
        const uint32_t* const w{module.words.data() + i};
        const uint32_t count{w[0] >> 16};
        if (count == 0 || i + count > module.words.size()) {
            throw std::runtime_error("malformed module");
        }
        switch (static_cast<spv::Op>(w[0] & 0xffff)) {
        case spv::Op::OpCapability:
            module.capabilities.insert(static_cast<spv::Capability>(w[1]));
            break;
        case spv::Op::OpTypeInt:
            module.ints[w[1]] = {w[2], w[3]};
            break;
        case spv::Op::OpTypeFloat:
            module.floats.insert(w[1]);
            break;
        case spv::Op::OpTypeVector:
            module.vectors[w[1]] = w[2];
            break;
        case spv::Op::OpTypeImage:
            module.images[w[1]] = {w[2], static_cast<spv::Dim>(w[3]),
                                   static_cast<spv::ImageFormat>(w[8])};
            break;
        case spv::Op::OpLoad:
            module.loads[w[2]] = w[1];
            break;
        case spv::Op::OpImageRead:
            module.reads.push_back({w[1], w[3]});
            break;
        default:
            break;
        }
        i += count;
    }
    Validate(module.words, name);
    return module;
}

const char* FormatName(ImageFormat format) {
    switch (format) {
    case ImageFormat::R8_UINT:
        return "R8ui";
    case ImageFormat::R8_SINT:
        return "R8i";
    case ImageFormat::R16_UINT:
        return "R16ui";
    case ImageFormat::R16_SINT:
        return "R16i";
    case ImageFormat::R32_UINT:
        return "R32ui";
    case ImageFormat::R32G32_UINT:
        return "Rg32ui";
    case ImageFormat::R32G32B32A32_UINT:
        return "Rgba32ui";
    default:
        return "typeless";
    }
}

bool IsSigned(spv::ImageFormat format) {
    return format == spv::ImageFormat::R8i || format == spv::ImageFormat::R16i;
}

// Typed images and texel buffers, each read and written. The second variant of each image
// descriptor is marked signed, as a runtime typed table is.
void TypedAccesses() {
    const std::vector<ImageFormat> formats{
        ImageFormat::R8_UINT,  ImageFormat::R8_SINT,     ImageFormat::R16_UINT,
        ImageFormat::R16_SINT, ImageFormat::R32_UINT,    ImageFormat::R32G32_UINT,
        ImageFormat::R32G32B32A32_UINT};
    for (const bool buffer : {false, true}) {
        for (const ImageFormat format : formats) {
            for (const bool marked_signed : {false, true}) {
                if (buffer && marked_signed) {
                    continue;
                }
                Program source;
                IR::TextureInstInfo info{};
                info.descriptor_index.Assign(0);
                info.image_format.Assign(format);
                if (buffer) {
                    info.type.Assign(TextureType::Buffer);
                    source.program.info.image_buffer_descriptors.push_back({
                        .format = format,
                        .is_written = true,
                        .is_read = true,
                        .is_integer = true,
                        .count = 1,
                    });
                } else {
                    info.type.Assign(TextureType::Color2D);
                    source.program.info.image_descriptors.push_back({
                        .type = TextureType::Color2D,
                        .format = format,
                        .is_written = true,
                        .is_read = true,
                        .is_integer = true,
                        .count = 1,
                        .is_signed = marked_signed,
                    });
                }
                IR::IREmitter ir{*source.block};
                const IR::Value coords{buffer ? IR::Value{ir.Imm32(0)}
                                              : IR::Value{ir.CompositeConstruct(ir.Imm32(0),
                                                                                ir.Imm32(1))}};
                // The lowered opcodes, as the texture pass leaves them
                IR::Block& block{*source.block};
                const IR::Value color{&*block.PrependNewInst(
                    block.end(), IR::Opcode::ImageRead, {ir.Imm32(0), coords}, info.raw)};
                block.PrependNewInst(block.end(), IR::Opcode::ImageWrite,
                                     {ir.Imm32(0), coords, color}, info.raw);
                source.Finish();
                const std::string name{std::string{buffer ? "buffer_" : "image_"} +
                                       FormatName(format) + (marked_signed ? "_marked" : "")};
                const Module module{Emit(source.program, name)};
                Check(module.images.size() == 1, name + ": one image type");
                for (const auto& [id, type] : module.images) {
                    const auto it{module.ints.find(type.sampled_type)};
                    Check(it != module.ints.end(), name + ": integer sampled type");
                    if (it != module.ints.end()) {
                        Check(it->second.second == (IsSigned(type.format) ? 1U : 0U),
                              name + ": sampled type signedness follows the format");
                    }
                }
                for (const auto& [result_type, image] : module.reads) {
                    const uint32_t component{module.vectors.at(result_type)};
                    const uint32_t image_type{module.loads.at(image)};
                    Check(component == module.images.at(image_type).sampled_type,
                          name + ": read result has the sampled type");
                }
                if (format != ImageFormat::R32_UINT && format != ImageFormat::R32G32B32A32_UINT) {
                    Check(module.capabilities.contains(spv::Capability::StorageImageExtendedFormats),
                          name + ": StorageImageExtendedFormats");
                }
                if (buffer) {
                    Check(module.capabilities.contains(spv::Capability::ImageBuffer),
                          name + ": ImageBuffer");
                }
            }
        }
    }
}

// Descriptors whose instructions were all removed: the types stay, and so must their
// capabilities
void UnusedDescriptors() {
    Program source;
    Shader::Info& info{source.program.info};
    for (const TextureType type : {TextureType::Color1D, TextureType::ColorArrayCube}) {
        info.texture_descriptors.push_back({.type = type, .count = 1});
    }
    info.image_descriptors.push_back({
        .type = TextureType::Color1D,
        .format = ImageFormat::R32_UINT,
        .is_written = false,
        .is_read = true,
        .is_integer = true,
        .count = 1,
    });
    info.image_descriptors.push_back({
        .type = TextureType::Color2D,
        .format = ImageFormat::R16_SINT,
        .is_written = true,
        .is_read = false,
        .is_integer = true,
        .count = 1,
    });
    info.image_buffer_descriptors.push_back({
        .format = ImageFormat::R32_UINT,
        .is_written = false,
        .is_read = true,
        .is_integer = true,
        .count = 1,
    });
    source.Finish();
    const Module module{Emit(source.program, "unused")};
    Check(module.capabilities.contains(spv::Capability::Sampled1D), "unused: Sampled1D");
    Check(module.capabilities.contains(spv::Capability::SampledCubeArray),
          "unused: SampledCubeArray");
    Check(module.capabilities.contains(spv::Capability::Image1D), "unused: Image1D");
    Check(module.capabilities.contains(spv::Capability::StorageImageExtendedFormats),
          "unused: StorageImageExtendedFormats");
    Check(module.capabilities.contains(spv::Capability::ImageBuffer), "unused: ImageBuffer");
}

} // namespace

int main() {
    try {
        TypedAccesses();
        UnusedDescriptors();
    } catch (const std::exception& e) {
        std::printf("FAIL: exception %s\n", e.what());
        return 1;
    }
    if (failures) {
        std::printf("spirv image types: %u checks failed\n", failures);
        return 1;
    }
    std::puts("spirv image types: all checks passed");
    return 0;
}
