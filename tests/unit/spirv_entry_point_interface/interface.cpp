// SPDX-FileCopyrightText: Copyright 2026 NXEmu Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// OpEntryPoint lists the entry point's interface, and SPIR-V 1.4 changed what belongs there.
// Before 1.4 it may only list Input and Output variables; from 1.4 it must list every global
// variable the entry point uses, whatever its storage class. Shaders covering each kind of global
// variable the backend declares are emitted through the production SPIR-V backend at SPIR-V 1.3
// (Metal, Vulkan 1.1 devices without VK_KHR_spirv_1_4), 1.4 and 1.6 (Vulkan 1.3), and the
// interface list of every module is checked directly: no id twice, only global variables, only
// Input and Output before 1.4, and every global variable of a storage class the version allows.
// The backend lists each variable when it declares it, without looking at its uses, so the last
// rule is stricter than the specification: it also catches a variable these shaders declare but
// do not use. If NXEMU_SPIRV_VAL names spirv-val, each module is also validated with it.

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <spirv/unified1/spirv.hpp11>

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/bindings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/object_pool.h"

VideoSettings videoSettings{};
namespace IR = Shader::IR;
using Node = IR::AbstractSyntaxNode;
using Shader::Stage;
using Shader::TextureType;

namespace {
constexpr uint32_t SPIRV_1_3 = 0x00010300;
constexpr uint32_t SPIRV_1_4 = 0x00010400;
constexpr uint32_t SPIRV_1_6 = 0x00010600;

// Texture handles the shaders read, all in the bound constant buffer
constexpr uint32_t TEXTURE_HANDLE = 0x10;
constexpr uint32_t IMAGE_HANDLE = 0x20;
constexpr uint32_t TEXTURE_BUFFER_HANDLE = 0x30;
constexpr uint32_t IMAGE_BUFFER_HANDLE = 0x40;

class Environment final : public Shader::Environment {
public:
    explicit Environment(Stage stage_) {
        stage = stage_;
    }
    uint64_t ReadInstruction(uint32_t) override {
        return 0;
    }
    uint32_t ReadCbufValue(uint32_t, uint32_t) override {
        return 0;
    }
    TextureType ReadTextureType(uint32_t handle) override {
        return handle == TEXTURE_BUFFER_HANDLE ? TextureType::Buffer : TextureType::Color2D;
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

struct Builder {
    Shader::ObjectPool<IR::Inst> inst_pool{64};
    Shader::ObjectPool<IR::Block> block_pool{8};
    IR::Program program{};
    Shader::Profile profile{};
    Shader::RuntimeInfo runtime{};

    IR::Block* NewBlock() {
        IR::Block* const block = block_pool.Create(inst_pool);
        program.blocks.push_back(block);
        return block;
    }

    /// A program made of a single block
    IR::Block* Begin(Stage stage) {
        program.stage = stage;
        program.workgroup_size = {1, 1, 1};
        return NewBlock();
    }

    void End(IR::Block* block) {
        program.post_order_blocks.push_back(block);
        program.syntax_list.push_back({.data{.block = block}, .type = Node::Type::Block});
        program.syntax_list.push_back({.type = Node::Type::Return});
    }
};

using Build = void (*)(Builder&);

struct Case {
    const char* name;
    Build build;
    /// Lowest SPIR-V version the shader can be emitted for
    uint32_t min_spirv{SPIRV_1_3};
};

// Compute shader with shared memory, declared as a plain array
void SharedMemory(Builder& s) {
    IR::Block* const block = s.Begin(Stage::Compute);
    IR::IREmitter ir{*block};
    const IR::U32 offset{ir.ShiftLeftLogical(ir.LocalInvocationIdX(), ir.Imm32(2))};
    ir.WriteShared(32, offset, ir.LoadShared(32, false, ir.Imm32(0)));
    s.program.shared_memory_size = 256;
    s.End(block);
}

// Shared memory declared with SPV_KHR_workgroup_memory_explicit_layout, one block a type
void SharedMemoryExplicitLayout(Builder& s) {
    SharedMemory(s);
    s.profile.support_explicit_workgroup_layout = true;
    s.profile.support_int8 = true;
    s.profile.support_int16 = true;
}

// Local memory, a Private array
void LocalMemory(Builder& s) {
    IR::Block* const block = s.Begin(Stage::Compute);
    IR::IREmitter ir{*block};
    ir.WriteLocal(ir.LocalInvocationIdX(), ir.LoadLocal(ir.Imm32(1)));
    s.program.local_memory_size = 64;
    s.End(block);
}

// A loop: each iteration decrements a Private safety counter declared while main is emitted
void LoopSafetyCounter(Builder& s) {
    s.program.stage = Stage::Compute;
    s.program.workgroup_size = {1, 1, 1};
    IR::Block* const entry = s.NewBlock();
    IR::Block* const header = s.NewBlock();
    IR::Block* const body = s.NewBlock();
    IR::Block* const latch = s.NewBlock();
    IR::Block* const exit = s.NewBlock();
    IR::IREmitter entry_ir{*entry};
    const IR::U1 cond{entry_ir.INotEqual(entry_ir.LocalInvocationIdX(), entry_ir.Imm32(0))};
    for (IR::Block* const block : {header, body, latch, exit}) {
        block->PrependNewInst(block->end(), IR::Opcode::Void);
    }
    s.program.post_order_blocks = {exit, latch, body, header, entry};
    s.program.syntax_list = {
        {.data{.block = entry}, .type = Node::Type::Block},
        {.data{.block = header}, .type = Node::Type::Block},
        {.data{.loop{body, latch, exit}}, .type = Node::Type::Loop},
        {.data{.block = body}, .type = Node::Type::Block},
        {.data{.block = latch}, .type = Node::Type::Block},
        {.data{.repeat{cond, header, exit}}, .type = Node::Type::Repeat},
        {.data{.block = exit}, .type = Node::Type::Block},
        {.type = Node::Type::Return},
    };
}

// A loop whose header has a phi node, reached from a block without instructions
void PhiAfterEmptyBlock(Builder& s) {
    LoopSafetyCounter(s);
    IR::Block* const empty = s.block_pool.Create(s.inst_pool);
    IR::Block* const entry = s.program.blocks[0];
    IR::Block* const header = s.program.blocks[1];
    IR::Block* const latch = s.program.blocks[3];
    s.program.blocks.insert(s.program.blocks.begin(), empty);
    s.program.post_order_blocks.push_back(empty);
    s.program.syntax_list.insert(s.program.syntax_list.begin(),
                                 {.data{.block = empty}, .type = Node::Type::Block});
    IR::Inst& phi = *header->PrependNewInst(header->begin(), IR::Opcode::Phi);
    phi.SetFlags(IR::Type::U32);
    IR::IREmitter ir{*latch};
    phi.AddPhiOperand(entry, ir.Imm32(0));
    phi.AddPhiOperand(latch, ir.IAdd(IR::U32{IR::Value{&phi}}, ir.Imm32(1)));
}

void StoreToStorageBuffer(Builder& s, IR::Block* block, const IR::U32& value) {
    IR::IREmitter ir{*block};
    block->PrependNewInst(block->end(), IR::Opcode::WriteStorage32,
                          {ir.Imm32(0), ir.Imm32(0), value});
    s.program.info.storage_buffers_descriptors.push_back(
        {.cbuf_index = 0, .cbuf_offset = 0, .count = 1, .is_written = true});
}

// A constant buffer copied into a storage buffer
void Buffers(Builder& s) {
    IR::Block* const block = s.Begin(Stage::Compute);
    IR::IREmitter ir{*block};
    StoreToStorageBuffer(s, block, ir.GetCbuf(ir.Imm32(0), ir.Imm32(0)));
    s.End(block);
}

// The pages written to a storage buffer are marked in a bitmap, with words in push constants
void WriteTracking(Builder& s) {
    IR::Block* const block = s.Begin(Stage::Compute);
    IR::IREmitter ir{*block};
    // No constant buffer: with descriptor aliasing it would be an array of words, a layout
    // Vulkan only takes with uniformBufferStandardLayout
    StoreToStorageBuffer(s, block, ir.Imm32(0x1234));
    s.End(block);
    s.profile.track_storage_writes = true;
    s.profile.support_descriptor_aliasing = true;
}

// A sampled texture, a storage image, a texture buffer and an image buffer
void Textures(Builder& s) {
    IR::Block* const block = s.Begin(Stage::Compute);
    IR::IREmitter ir{*block};
    const IR::Value coords{ir.CompositeConstruct(ir.Imm32(0), ir.Imm32(0))};
    IR::TextureInstInfo texture{};
    texture.type.Assign(TextureType::Color2D);
    (void)ir.ImageFetch(ir.Imm32(TEXTURE_HANDLE), coords, {}, ir.Imm32(0), {}, texture);
    IR::TextureInstInfo image{};
    image.type.Assign(TextureType::Color2D);
    image.image_format.Assign(Shader::ImageFormat::R32_UINT);
    (void)ir.ImageRead(ir.Imm32(IMAGE_HANDLE), coords, image);
    IR::TextureInstInfo texture_buffer{};
    texture_buffer.type.Assign(TextureType::Buffer);
    (void)ir.ImageFetch(ir.Imm32(TEXTURE_BUFFER_HANDLE), ir.Imm32(0), {}, {}, {}, texture_buffer);
    IR::TextureInstInfo image_buffer{};
    image_buffer.type.Assign(TextureType::Buffer);
    image_buffer.image_format.Assign(Shader::ImageFormat::R32_UINT);
    (void)ir.ImageRead(ir.Imm32(IMAGE_BUFFER_HANDLE), ir.Imm32(0), image_buffer);
    s.End(block);
}

// The rescaling words, which the host passes in push constants
void RescalingPushConstants(Builder& s) {
    IR::Block* const block = s.Begin(Stage::Compute);
    s.End(block);
    s.program.info.uses_rescaling_uniform = true;
}

// Samplers combined at run time with direct textures, and the mask of written runtime images
void RuntimeDescriptors(Builder& s) {
    IR::Block* const block = s.Begin(Stage::Compute);
    s.End(block);
    s.program.info.runtime_sampler_count = 2;
    s.program.info.runtime_image_write_mask_words = 1;
}

// A vertex shader passing a generic attribute through and writing its position
void VertexIo(Builder& s) {
    IR::Block* const block = s.Begin(Stage::VertexB);
    IR::IREmitter ir{*block};
    ir.Prologue();
    for (uint32_t component = 0; component < 4; ++component) {
        const IR::Attribute position{IR::Attribute::PositionX + component};
        const IR::Attribute generic{IR::Attribute::Generic0X + component};
        ir.SetAttribute(position, ir.Imm32(0.0f), ir.Imm32(0));
        ir.SetAttribute(generic, ir.GetAttribute(generic), ir.Imm32(0));
    }
    ir.Epilogue();
    s.End(block);
    s.runtime.generic_input_types[0] = Shader::AttributeType::Float;
    s.runtime.previous_stage_stores.Set(IR::Attribute::Generic0X);
}

// A captured vertex shader that also writes a guest buffer: the invocations past the last captured
// vertex return before the write
void CapturedVertexStore(Builder& s) {
    VertexIo(s);
    StoreToStorageBuffer(s, s.program.blocks.front(), IR::U32{IR::Value{1U}});
    Shader::VtgTransformFeedback xfb{};
    Shader::VtgVertexBindings bindings{};
    if (!Shader::Optimization::VtgVertexToTransformFeedback(s.inst_pool, s.block_pool, s.program,
                                                            {}, xfb, bindings)) {
        throw std::runtime_error("the vertex shader was not converted");
    }
    const IR::AbstractSyntaxList& nodes = s.program.syntax_list;
    if (nodes.size() < 5 || nodes[1].type != Node::Type::If ||
        nodes[3].type != Node::Type::Return) {
        throw std::runtime_error("invocations past the draw write the guest buffer");
    }
}

// A vertex shader reading the render area, which has push constants of its own
void RenderArea(Builder& s) {
    VertexIo(s);
    s.program.info.uses_render_area = true;
}

// A fragment shader writing an interpolated attribute and reading input attachment 0
void FragmentIo(Builder& s) {
    IR::Block* const block = s.Begin(Stage::Fragment);
    IR::IREmitter ir{*block};
    ir.Prologue();
    for (uint32_t component = 0; component < 4; ++component) {
        const IR::Attribute generic{IR::Attribute::Generic0X + component};
        ir.SetFragColor(0, component, ir.GetAttribute(generic));
    }
    ir.Epilogue();
    s.End(block);
    s.runtime.generic_input_types[0] = Shader::AttributeType::Float;
    s.runtime.previous_stage_stores.Set(IR::Attribute::Generic0X);
    s.program.info.input_attachment_mask = 1;
}

std::vector<uint32_t> Compile(const Case& test, uint32_t spirv) {
    Builder s;
    test.build(s);
    // The rescaling words, the render area and input attachments are found by passes the shaders
    // do not run, so the info the shader builders set is merged after collecting the rest
    const Shader::Info preset{s.program.info};
    Environment env{s.program.stage};
    Shader::HostTranslateInfo host{};
    host.support_separate_sampler = true;
    Shader::Optimization::TexturePass(env, s.program, host);
    Shader::Optimization::CollectShaderInfoPass(env, s.program);
    Shader::Info& info{s.program.info};
    info.uses_rescaling_uniform |= preset.uses_rescaling_uniform;
    info.uses_render_area |= preset.uses_render_area;
    info.input_attachment_mask |= preset.input_attachment_mask;
    info.runtime_sampler_count = preset.runtime_sampler_count;
    info.runtime_image_write_mask_words = preset.runtime_image_write_mask_words;
    s.profile.supported_spirv = spirv;
    Shader::Backend::Bindings bindings{};
    return Shader::Backend::SPIRV::EmitSPIRV(s.profile, s.runtime, s.program, bindings);
}

std::string StorageClassName(uint32_t storage_class) {
    switch (static_cast<spv::StorageClass>(storage_class)) {
    case spv::StorageClass::UniformConstant:
        return "UniformConstant";
    case spv::StorageClass::Input:
        return "Input";
    case spv::StorageClass::Uniform:
        return "Uniform";
    case spv::StorageClass::Output:
        return "Output";
    case spv::StorageClass::Workgroup:
        return "Workgroup";
    case spv::StorageClass::Private:
        return "Private";
    case spv::StorageClass::PushConstant:
        return "PushConstant";
    case spv::StorageClass::StorageBuffer:
        return "StorageBuffer";
    default:
        return "storage class " + std::to_string(storage_class);
    }
}

bool IsInputOutput(uint32_t storage_class) {
    return storage_class == static_cast<uint32_t>(spv::StorageClass::Input) ||
           storage_class == static_cast<uint32_t>(spv::StorageClass::Output);
}

// Checks the interface list of the module's only entry point; returns every violation
std::vector<std::string> Inspect(const std::vector<uint32_t>& words) {
    if (words.size() < 5) {
        return {"no module header"};
    }
    const uint32_t version = words[1];
    const bool lists_all = version >= SPIRV_1_4;
    std::vector<std::string> errors;
    std::map<uint32_t, uint32_t> globals; // variable -> storage class
    std::vector<uint32_t> interface;
    uint32_t entry_points{};
    bool in_function{};
    for (size_t i = 5; i < words.size();) {
        const uint32_t count = words[i] >> 16;
        if (count == 0 || i + count > words.size()) {
            return {"malformed instruction stream"};
        }
        const spv::Op op = static_cast<spv::Op>(words[i] & 0xffff);
        const uint32_t* const w = words.data() + i;
        switch (op) {
        case spv::Op::OpEntryPoint: {
            ++entry_points;
            // The name is a nul-terminated literal string padded to whole words
            size_t operand = 3;
            while (operand < count && (w[operand] >> 24) != 0) {
                ++operand;
            }
            interface.assign(w + operand + 1, w + count);
            break;
        }
        case spv::Op::OpFunction:
            in_function = true;
            break;
        case spv::Op::OpFunctionEnd:
            in_function = false;
            break;
        case spv::Op::OpVariable:
            if (!in_function) {
                globals[w[2]] = w[3];
            }
            break;
        default:
            break;
        }
        i += count;
    }
    if (entry_points != 1) {
        return {std::to_string(entry_points) + " entry points instead of one"};
    }
    std::set<uint32_t> listed;
    for (const uint32_t id : interface) {
        if (!listed.insert(id).second) {
            errors.push_back("%" + std::to_string(id) + " is listed more than once");
        }
        const std::map<uint32_t, uint32_t>::const_iterator global = globals.find(id);
        if (global == globals.end()) {
            errors.push_back("%" + std::to_string(id) + " is listed but is no global variable");
        } else if (!lists_all && !IsInputOutput(global->second)) {
            errors.push_back("%" + std::to_string(id) + " (" + StorageClassName(global->second) +
                             ") is listed, but before SPIR-V 1.4 only Input and Output are");
        }
    }
    for (const std::pair<const uint32_t, uint32_t>& global : globals) {
        if ((lists_all || IsInputOutput(global.second)) && !listed.contains(global.first)) {
            errors.push_back("%" + std::to_string(global.first) + " (" +
                             StorageClassName(global.second) + ") is not listed");
        }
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
bool Validate(const std::vector<uint32_t>& words, const std::string& name, bool knows_spirv_1_6) {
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
    // The oldest Vulkan environment that takes the version of the header
    const char* const target = words[1] >= SPIRV_1_6   ? "vulkan1.3"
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

std::string VersionName(uint32_t version) {
    return std::to_string(version >> 16) + "." + std::to_string((version >> 8) & 0xff);
}
} // namespace

int main() {
    const Case cases[]{
        {"shared_memory", SharedMemory},
        // SPV_KHR_workgroup_memory_explicit_layout needs SPIR-V 1.4
        {"shared_memory_explicit_layout", SharedMemoryExplicitLayout, SPIRV_1_4},
        {"local_memory", LocalMemory},
        {"loop_safety_counter", LoopSafetyCounter},
        {"phi_after_empty_block", PhiAfterEmptyBlock},
        {"buffers", Buffers},
        {"write_tracking", WriteTracking},
        {"textures", Textures},
        {"rescaling_push_constants", RescalingPushConstants},
        {"runtime_descriptors", RuntimeDescriptors},
        {"vertex_io", VertexIo},
        {"captured_vertex_store", CapturedVertexStore},
        {"render_area", RenderArea},
        {"fragment_io", FragmentIo},
    };
    // Asked once: a validator that predates SPIR-V 1.6 only sees the other modules
    const bool knows_spirv_1_6 = Validator() != nullptr && ValidatorKnowsSpirv16(Validator());
    if (Validator() != nullptr && !knows_spirv_1_6) {
        std::fprintf(stderr,
                     "spirv-val predates SPIR-V 1.6: modules of 1.6 are only checked here\n");
    }
    int failures = 0;
    int modules = 0;
    for (const Case& test : cases) {
        for (const uint32_t version : {SPIRV_1_3, SPIRV_1_4, SPIRV_1_6}) {
            if (version < test.min_spirv) {
                continue;
            }
            ++modules;
            const std::string name =
                std::string{test.name} + " (SPIR-V " + VersionName(version) + ")";
            std::vector<std::string> errors;
            try {
                const std::vector<uint32_t> words = Compile(test, version);
                errors = Inspect(words);
                // Validated even after a failed check, to show what spirv-val catches itself
                const std::string file = "spirv_entry_point_interface_" + std::string{test.name} +
                                         "_" + std::to_string(version >> 8 & 0xff);
                if (!Validate(words, file, knows_spirv_1_6)) {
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
    }
    std::fprintf(stderr, "%d/%d entry point interface modules failed\n", failures, modules);
    return failures == 0 ? 0 : 1;
}
