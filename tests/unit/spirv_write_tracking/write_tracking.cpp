// SPDX-FileCopyrightText: Copyright 2026 NXEmu Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Compute shaders whose storage writes are tracked get a helper that marks the written pages and
// a push constant array with two words per tracking slot. Every slot count is emitted through the
// production SPIR-V backend, alone and next to other laid out arrays of the same type and length:
// the rescaling words (one and two slots) and explicitly laid out shared memory. Sirit interns
// identical types, so such arrays share one id. Two modules without tracking cover the same
// sharing elsewhere: shared memory as long as the rescaling words, and a MoltenVK constant buffer
// view as long as the pointer windows. Every module is checked directly for two rules: each merge
// instruction directly precedes its branch, and no id or struct member carries the same decoration
// twice. If NXEMU_SPIRV_VAL names spirv-val, each module is also validated with it; spirv-val
// stops at the first error of a module, so it alone does not show every violation.

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <tuple>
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

namespace {
struct Case {
    std::string name;
    /// Written storage buffers, one tracking slot each; zero disables tracking
    uint32_t slots{};
    /// Bytes of shared memory, declared with an explicit layout
    uint32_t shared_bytes{};
    /// Compute shader that reads the rescaling words
    bool rescaling{};
    /// Fragment shader with a MoltenVK profile, whose constant buffer is a uvec4 array as long as
    /// the pointer windows
    bool molten_windows{};
};

std::vector<uint32_t> Compile(const Case& test) {
    Shader::ObjectPool<IR::Inst> inst_pool{64};
    Shader::ObjectPool<IR::Block> block_pool{4};
    IR::Block* const block = block_pool.Create(inst_pool);
    IR::IREmitter ir{*block};
    IR::Program program{};
    if (test.molten_windows) {
        ir.Prologue();
    }
    for (uint32_t slot = 0; slot < test.slots; ++slot) {
        block->PrependNewInst(block->end(), IR::Opcode::WriteStorage32,
                              {ir.Imm32(slot), ir.Imm32(slot * 4), ir.Imm32(0x1234U + slot)});
        program.info.storage_buffers_descriptors.push_back({
            .cbuf_index = 0,
            .cbuf_offset = slot * 16,
            .count = 1,
            .is_written = true,
        });
    }
    if (test.molten_windows) {
        ir.Epilogue();
    }
    program.stage = test.molten_windows ? Shader::Stage::Fragment : Shader::Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.info.uses_rescaling_uniform = test.rescaling;
    program.shared_memory_size = test.shared_bytes;
    program.blocks.push_back(block);
    program.post_order_blocks.push_back(block);
    if (test.slots != 0) {
        program.info.used_storage_buffer_types |= IR::Type::U32;
    }
    program.syntax_list.push_back(
        {.data{.block = block}, .type = IR::AbstractSyntaxNode::Type::Block});
    program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});

    // The fields WriteTrackingSlots needs, as the Metal and MoltenVK compute profiles set them
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.track_storage_writes = true;
    profile.avoid_global_memory_helper_inlining = true;
    profile.support_descriptor_aliasing = true;
    if (test.shared_bytes != 0) {
        // SPV_KHR_workgroup_memory_explicit_layout needs SPIR-V 1.4
        profile.supported_spirv = 0x00010400;
        profile.support_explicit_workgroup_layout = true;
    }
    if (test.molten_windows) {
        // Pointer windows are only searched by graphics stages
        profile.disable_uniform_buffer_descriptor_aliasing = true;
        program.info.uses_pointer_windows = true;
        program.info.constant_buffer_descriptors.push_back({.index = 0, .count = 1});
        program.info.constant_buffer_used_sizes[0] =
            static_cast<uint32_t>(Shader::NUM_POINTER_WINDOWS * 16);
    }
    Shader::RuntimeInfo runtime{};
    Shader::Backend::Bindings bindings{};
    std::vector<uint32_t> words = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    if (program.info.write_tracking_slots != test.slots) {
        throw std::runtime_error("tracks " + std::to_string(program.info.write_tracking_slots) +
                                 " slots instead of " + std::to_string(test.slots));
    }
    return words;
}

std::string Literal(const uint32_t* words) {
    return reinterpret_cast<const char*>(words);
}

// Checks the structural rules directly; returns every violation
std::vector<std::string> Inspect(const std::vector<uint32_t>& words, uint32_t slots) {
    std::vector<std::string> errors;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> decorations;              // (id, decoration) -> count
    std::map<std::tuple<uint32_t, uint32_t, uint32_t>, uint32_t> member_decorations; // (struct, member, decoration)
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> strides;                  // (array, stride) -> count
    std::map<uint32_t, std::vector<uint32_t>> struct_members;
    std::map<uint32_t, uint32_t> array_lengths, constants;
    uint32_t track_struct{}, track_member{~0U}, calls{};
    spv::Op previous{spv::Op::OpNop};
    for (size_t i = 5; i < words.size();) {
        const uint32_t count = words[i] >> 16;
        if (count == 0 || i + count > words.size()) {
            return {"malformed instruction stream"};
        }
        const spv::Op op = static_cast<spv::Op>(words[i] & 0xffff);
        const uint32_t* const w = words.data() + i;
        if (previous == spv::Op::OpSelectionMerge && op != spv::Op::OpBranchConditional &&
            op != spv::Op::OpSwitch) {
            errors.push_back("OpSelectionMerge at word " + std::to_string(i) +
                             " is followed by opcode " + std::to_string(static_cast<uint32_t>(op)) +
                             " instead of its branch");
        }
        if (previous == spv::Op::OpLoopMerge && op != spv::Op::OpBranch &&
            op != spv::Op::OpBranchConditional) {
            errors.push_back("OpLoopMerge at word " + std::to_string(i) +
                             " is followed by opcode " + std::to_string(static_cast<uint32_t>(op)) +
                             " instead of its branch");
        }
        switch (op) {
        case spv::Op::OpDecorate:
            ++decorations[{w[1], w[2]}];
            if (static_cast<spv::Decoration>(w[2]) == spv::Decoration::ArrayStride) {
                ++strides[{w[1], w[3]}];
            }
            break;
        case spv::Op::OpMemberDecorate:
            ++member_decorations[{w[1], w[2], w[3]}];
            break;
        case spv::Op::OpMemberName:
            if (Literal(w + 3) == "write_track") {
                track_struct = w[1];
                track_member = w[2];
            }
            break;
        case spv::Op::OpTypeStruct:
            struct_members[w[1]].assign(w + 2, w + count);
            break;
        case spv::Op::OpTypeArray:
            array_lengths[w[1]] = w[3];
            break;
        case spv::Op::OpConstant:
            if (count == 4) {
                constants[w[2]] = w[3];
            }
            break;
        case spv::Op::OpFunctionCall:
            ++calls;
            break;
        default:
            break;
        }
        previous = op;
        i += count;
    }
    for (const auto& [key, times] : decorations) {
        if (times > 1) {
            errors.push_back("%" + std::to_string(key.first) + " is decorated " +
                             std::to_string(times) + " times with decoration " +
                             std::to_string(key.second));
        }
    }
    for (const auto& [key, times] : member_decorations) {
        if (times > 1) {
            errors.push_back("member " + std::to_string(std::get<1>(key)) + " of %" +
                             std::to_string(std::get<0>(key)) + " is decorated " +
                             std::to_string(times) + " times with decoration " +
                             std::to_string(std::get<2>(key)));
        }
    }
    if (slots == 0) {
        if (track_struct != 0) {
            errors.push_back("declares tracking slots without tracking");
        }
        return errors;
    }
    // The member still holds two words a slot, four bytes apart
    if (track_struct == 0 || track_member >= struct_members[track_struct].size()) {
        errors.push_back("no write_track push constant member");
        return errors;
    }
    const uint32_t array = struct_members[track_struct][track_member];
    if (!array_lengths.contains(array) || constants[array_lengths[array]] != slots * 2) {
        errors.push_back("write_track member is not an array of two words a slot");
    }
    if (!strides.contains({array, 4U})) {
        errors.push_back("write_track array has no ArrayStride of 4");
    }
    // One call to the helper after each tracked store
    if (calls != slots) {
        errors.push_back(std::to_string(calls) + " calls to the tracking helper for " +
                         std::to_string(slots) + " stores");
    }
    return errors;
}

bool Validate(const std::vector<uint32_t>& words, const std::string& name) {
    const char* const validator = std::getenv("NXEMU_SPIRV_VAL");
    if (validator == nullptr || *validator == '\0') {
        return true;
    }
    const std::string path = name + ".spv";
    {
        std::ofstream file{path, std::ios::binary};
        file.write(reinterpret_cast<const char*>(words.data()),
                   static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
    }
    // The version word of the header
    const char* const target = words[1] >= 0x00010400 ? "vulkan1.1spv1.4" : "vulkan1.1";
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
    std::vector<Case> cases;
    for (uint32_t slots = 1; slots <= MAX_WRITE_TRACK_SLOTS; ++slots) {
        // Two slots share the length of the rescaled textures' words, one the images' words
        cases.push_back({.name = "slots" + std::to_string(slots), .slots = slots});
        // Shared memory as long as the slot words
        cases.push_back({.name = "slots" + std::to_string(slots) + "_shared",
                         .slots = slots,
                         .shared_bytes = slots * 2 * 4});
    }
    // Shared memory of another length
    cases.push_back({.name = "slots3_shared_apart", .slots = 3, .shared_bytes = 1024});
    // Without tracking: shared memory as long as the rescaled textures' words
    cases.push_back({.name = "rescaling_shared", .shared_bytes = 16, .rescaling = true});
    cases.push_back({.name = "molten_windows", .molten_windows = true});

    int failures = 0;
    for (const Case& test : cases) {
        std::vector<std::string> errors;
        try {
            const std::vector<uint32_t> words = Compile(test);
            errors = Inspect(words, test.slots);
            // Validated even after a structural failure, to show what spirv-val catches itself
            if (!Validate(words, "spirv_write_tracking_" + test.name)) {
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
    std::fprintf(stderr, "%d/%zu write tracking modules failed\n", failures, cases.size());
    return failures == 0 ? 0 : 1;
}
