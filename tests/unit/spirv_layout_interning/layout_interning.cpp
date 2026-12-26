// SPDX-FileCopyrightText: Copyright 2026 NXEmu Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Sirit interns types: two arrays of the same element type and length are one id, and a
// decoration on that id applies to both. Buffer and push constant arrays carry an ArrayStride.
// Without VK_KHR_workgroup_memory_explicit_layout, shared memory is a plain Workgroup array of
// words, which must have no layout at all (VUID-StandaloneSpirv-None-10684). Each module here puts
// shared memory next to a laid out word array of the same length, emitted by the production
// SPIR-V backend: the rescaling words, the write tracking words of every slot count, the runtime
// image write mask, the write tracking bitmap and a constant buffer word view. Local memory, a
// Private array, is checked the same way next to explicitly laid out shared memory, and controls
// of other lengths keep the checker honest.
//
// Every module is checked directly: no variable in a storage class without explicit layout
// (Workgroup without the explicit layout capability, Private, Function, UniformConstant) may reach
// a type decorated with ArrayStride, MatrixStride, Offset, Block or BufferBlock, and no Input or
// Output variable may reach a struct member with an Offset. If NXEMU_SPIRV_VAL names spirv-val,
// each module is also validated with it; older versions predate the Workgroup rule and accept
// these modules. If NXEMU_SPIRV_DUMP names a directory, each module is written there.

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/bindings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/object_pool.h"

VideoSettings videoSettings{};
namespace IR = Shader::IR;
using Shader::Backend::SPIRV::MAX_WRITE_TRACK_SLOTS;
using Shader::Backend::SPIRV::NUM_IMAGE_SCALING_WORDS;
using Shader::Backend::SPIRV::NUM_TEXTURE_SCALING_WORDS;
using Shader::Backend::SPIRV::WRITE_TRACK_WORDS;

namespace {
struct Case {
    std::string name;
    /// Bytes of shared memory
    uint32_t shared_bytes{};
    /// Declares shared memory with VK_KHR_workgroup_memory_explicit_layout
    bool explicit_layout{};
    /// Bytes of local memory, zero for none
    uint32_t local_bytes{};
    /// Reads the rescaling words: a push constant block with arrays of 4 and 2 words
    bool rescaling{};
    /// Written storage buffers with tracking, as on Metal and MoltenVK
    uint32_t write_slots{};
    /// Words of the runtime image write mask
    uint32_t image_mask_words{};
    /// A constant buffer read as words, through an aliased view of 65536 bytes
    bool cbuf_words{};
};

std::vector<uint32_t> Compile(const Case& test) {
    Shader::ObjectPool<IR::Inst> inst_pool{64};
    Shader::ObjectPool<IR::Block> block_pool{4};
    IR::Block* const block = block_pool.Create(inst_pool);
    IR::IREmitter ir{*block};
    IR::Program program{};
    for (uint32_t slot = 0; slot < test.write_slots; ++slot) {
        block->PrependNewInst(block->end(), IR::Opcode::WriteStorage32,
                              {ir.Imm32(slot), ir.Imm32(slot * 4), ir.Imm32(0x1234U + slot)});
        program.info.storage_buffers_descriptors.push_back({
            .cbuf_index = 0,
            .cbuf_offset = slot * 16,
            .count = 1,
            .is_written = true,
        });
    }
    if (test.write_slots != 0) {
        program.info.used_storage_buffer_types |= IR::Type::U32;
    }
    program.stage = Shader::Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.shared_memory_size = test.shared_bytes;
    program.local_memory_size = test.local_bytes;
    program.info.uses_local_memory = test.local_bytes != 0;
    program.info.uses_rescaling_uniform = test.rescaling;
    program.info.runtime_image_write_mask_words = test.image_mask_words;
    if (test.cbuf_words) {
        program.info.constant_buffer_descriptors.push_back({.index = 0, .count = 1});
        program.info.used_constant_buffer_types |= IR::Type::U32;
    }
    program.blocks.push_back(block);
    program.post_order_blocks.push_back(block);
    program.syntax_list.push_back(
        {.data{.block = block}, .type = IR::AbstractSyntaxNode::Type::Block});
    program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});

    // Variables of every storage class may be listed in the interface from SPIR-V 1.4
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010400;
    profile.support_descriptor_aliasing = true;
    profile.support_explicit_workgroup_layout = test.explicit_layout;
    profile.track_storage_writes = test.write_slots != 0;
    Shader::RuntimeInfo runtime{};
    Shader::Backend::Bindings bindings{};
    std::vector<uint32_t> words = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    if (program.info.write_tracking_slots != test.write_slots) {
        throw std::runtime_error("tracks " + std::to_string(program.info.write_tracking_slots) +
                                 " slots instead of " + std::to_string(test.write_slots));
    }
    return words;
}

std::string StorageClassName(spv::StorageClass storage) {
    switch (storage) {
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
    case spv::StorageClass::Function:
        return "Function";
    case spv::StorageClass::PushConstant:
        return "PushConstant";
    case spv::StorageClass::StorageBuffer:
        return "StorageBuffer";
    default:
        return "storage class " + std::to_string(static_cast<uint32_t>(storage));
    }
}

// Checks the layout rules directly; returns every violation
std::vector<std::string> Inspect(const std::vector<uint32_t>& words) {
    std::map<uint32_t, std::set<spv::Decoration>> decorations;
    std::map<uint32_t, std::set<spv::Decoration>> member_decorations; // union over the members
    std::map<uint32_t, std::vector<uint32_t>> children;                    // aggregate -> element types
    std::map<uint32_t, uint32_t> pointees;
    std::vector<std::pair<uint32_t, spv::StorageClass>> variables;    // (pointer type, storage class)
    bool explicit_workgroup{};
    for (size_t i = 5; i < words.size();) {
        const uint32_t count = words[i] >> 16;
        if (count == 0 || i + count > words.size()) {
            return {"malformed instruction stream"};
        }
        const spv::Op op = static_cast<spv::Op>(words[i] & 0xffff);
        const uint32_t* const w = words.data() + i;
        switch (op) {
        case spv::Op::OpCapability:
            if (static_cast<spv::Capability>(w[1]) ==
                spv::Capability::WorkgroupMemoryExplicitLayoutKHR) {
                explicit_workgroup = true;
            }
            break;
        case spv::Op::OpDecorate:
            decorations[w[1]].insert(static_cast<spv::Decoration>(w[2]));
            break;
        case spv::Op::OpMemberDecorate:
            member_decorations[w[1]].insert(static_cast<spv::Decoration>(w[3]));
            break;
        case spv::Op::OpTypeArray:
        case spv::Op::OpTypeRuntimeArray:
            children[w[1]] = {w[2]};
            break;
        case spv::Op::OpTypeStruct:
            children[w[1]].assign(w + 2, w + count);
            break;
        case spv::Op::OpTypePointer:
            pointees[w[1]] = w[3];
            break;
        case spv::Op::OpVariable:
            variables.emplace_back(w[1], static_cast<spv::StorageClass>(w[3]));
            break;
        default:
            break;
        }
        i += count;
    }
    static constexpr std::pair<spv::Decoration, const char*> LAYOUT[]{
        {spv::Decoration::ArrayStride, "ArrayStride"},
        {spv::Decoration::MatrixStride, "MatrixStride"},
        {spv::Decoration::Offset, "Offset"},
        {spv::Decoration::Block, "Block"},
        {spv::Decoration::BufferBlock, "BufferBlock"},
    };
    std::set<std::string> errors;
    for (const auto& [pointer, storage] : variables) {
        bool laid_out{};
        bool interface{};
        switch (storage) {
        case spv::StorageClass::Uniform:
        case spv::StorageClass::StorageBuffer:
        case spv::StorageClass::PushConstant:
        case spv::StorageClass::PhysicalStorageBuffer:
            laid_out = true;
            break;
        case spv::StorageClass::Workgroup:
            laid_out = explicit_workgroup;
            break;
        case spv::StorageClass::Input:
        case spv::StorageClass::Output:
            interface = true;
            break;
        default:
            break;
        }
        if (laid_out) {
            continue;
        }
        std::vector<uint32_t> pending{pointees[pointer]};
        std::set<uint32_t> seen;
        while (!pending.empty()) {
            const uint32_t type = pending.back();
            pending.pop_back();
            if (!seen.insert(type).second) {
                continue;
            }
            const std::string where = StorageClassName(storage) + " variable reaches %" +
                                      std::to_string(type);
            for (const auto& [decoration, name] : LAYOUT) {
                // Input and Output variables may be Blocks, and spirv-val accepts an ArrayStride
                // on their arrays
                const bool allowed = interface && decoration != spv::Decoration::Offset;
                if (!allowed && decorations[type].contains(decoration)) {
                    errors.insert(where + " decorated " + name);
                }
                if (!allowed && member_decorations[type].contains(decoration)) {
                    errors.insert(where + " with a member decorated " + name);
                }
            }
            for (const uint32_t child : children[type]) {
                pending.push_back(child);
            }
        }
    }
    return {errors.begin(), errors.end()};
}

void Dump(const std::vector<uint32_t>& words, const std::string& path) {
    std::ofstream file{path, std::ios::binary};
    file.write(reinterpret_cast<const char*>(words.data()),
               static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
}

bool Validate(const std::vector<uint32_t>& words, const std::string& name) {
    const char* const validator = std::getenv("NXEMU_SPIRV_VAL");
    if (validator == nullptr || *validator == '\0') {
        return true;
    }
    const std::string path = name + ".spv";
    Dump(words, path);
    // Constant buffer views have the strides of their elements, as the device's
    // uniformBufferStandardLayout allows
    const std::string command = std::string{"\""} + validator +
                                "\" --uniform-buffer-standard-layout"
                                " --target-env vulkan1.1spv1.4 \"" +
                                path + "\"";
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
    std::vector<Case> cases;
    // The rescaling words: shared memory of their lengths, and of a length between them
    cases.push_back({.name = "rescaling_images", .shared_bytes = NUM_IMAGE_SCALING_WORDS * 4,
                     .rescaling = true});
    cases.push_back({.name = "rescaling_textures", .shared_bytes = NUM_TEXTURE_SCALING_WORDS * 4,
                     .rescaling = true});
    cases.push_back({.name = "rescaling_apart", .shared_bytes = 12, .rescaling = true});
    // The last bytes of a word still take a whole word
    cases.push_back({.name = "rescaling_partial_word", .shared_bytes = 13, .rescaling = true});
    // The write tracking words, two a slot
    for (uint32_t slots = 1; slots <= MAX_WRITE_TRACK_SLOTS; ++slots) {
        cases.push_back({.name = "write_slots" + std::to_string(slots),
                         .shared_bytes = slots * 2 * 4,
                         .write_slots = slots});
    }
    cases.push_back({.name = "write_slots3_apart", .shared_bytes = 1024, .write_slots = 3});
    // The write tracking bitmap. No guest asks for this much shared memory, but the type is the
    // same whatever the length.
    cases.push_back({.name = "write_bitmap", .shared_bytes = WRITE_TRACK_WORDS * 4,
                     .write_slots = 1});
    // The runtime image write mask, one word for 32 images
    cases.push_back({.name = "image_mask", .shared_bytes = 3 * 4, .image_mask_words = 3});
    // The word view of a constant buffer, aliased over the whole 64 KiB
    cases.push_back({.name = "cbuf_words", .shared_bytes = 65536, .cbuf_words = true});
    cases.push_back({.name = "cbuf_words_apart", .shared_bytes = 65532, .cbuf_words = true});
    // With the explicit layout extension shared memory is laid out like the buffers, and local
    // memory of the same length must stay plain
    cases.push_back({.name = "explicit_rescaling", .shared_bytes = 16, .explicit_layout = true,
                     .local_bytes = 16, .rescaling = true});
    cases.push_back({.name = "explicit_write_slots2", .shared_bytes = 16, .explicit_layout = true,
                     .local_bytes = 16, .write_slots = 2});
    // Local memory next to plain shared memory and laid out words of its length
    cases.push_back({.name = "local_rescaling", .shared_bytes = 16, .local_bytes = 16,
                     .rescaling = true});

    const char* const dump = std::getenv("NXEMU_SPIRV_DUMP");
    int failures = 0;
    for (const Case& test : cases) {
        std::vector<std::string> errors;
        try {
            const std::vector<uint32_t> words = Compile(test);
            if (dump != nullptr && *dump != '\0') {
                Dump(words, std::string{dump} + "/" + test.name + ".spv");
            }
            errors = Inspect(words);
            // Validated even after a direct failure, to show what spirv-val catches itself
            if (!Validate(words, "spirv_layout_interning_" + test.name)) {
                errors.push_back("spirv-val rejected the module");
            }
        } catch (const std::exception& e) {
            errors.push_back(std::string{"emission threw: "} + e.what());
        }
        failures += errors.empty() ? 0 : 1;
        for (const std::string& error : errors) {
            std::fprintf(stderr, "FAIL %s: %s\n", test.name.c_str(), error.c_str());
        }
    }
    std::fprintf(stderr, "%d/%zu layout interning modules failed\n", failures, cases.size());
    return failures == 0 ? 0 : 1;
}
