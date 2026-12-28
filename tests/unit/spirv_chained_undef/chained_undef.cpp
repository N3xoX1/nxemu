// SPDX-License-Identifier: GPL-2.0-or-later

// Two ifs in a row on the same condition, each leaving a value the shader never set, through the
// production SPIR-V backend. NVIDIA's compiler can corrupt the heap on two such OpPhi of OpUndef
// (Prince of Persia: The Lost Crown), so a profile with has_broken_chained_undef gives zero to the
// second one. The first one, and ifs on other conditions, keep OpUndef: it costs the driver nothing.
// If NXEMU_SPIRV_VAL names spirv-val, each module is also validated with it.

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <spirv/unified1/spirv.hpp11>

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/bindings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/object_pool.h"

VideoSettings videoSettings{};
namespace IR = Shader::IR;
using Node = IR::AbstractSyntaxNode;

namespace {
int failures{};
void Check(bool ok, const char* label) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", label);
    }
}

// if (a) x = 1; if (a or b) y = 1; with x and y undefined before
std::vector<uint32_t> Emit(bool broken, bool same_condition) {
    Shader::ObjectPool<IR::Inst> insts{64};
    Shader::ObjectPool<IR::Block> blocks{8};
    IR::Block* block[5];
    for (IR::Block*& it : block) {
        it = blocks.Create(insts);
    }
    const auto append = [](IR::Block* to, IR::Opcode op) -> IR::Inst* {
        return &*to->PrependNewInst(to->end(), op);
    };
    const IR::U1 a{append(block[0], IR::Opcode::UndefU1)};
    const IR::U1 b{append(block[0], IR::Opcode::UndefU1)};
    const IR::U32 undefined{append(block[0], IR::Opcode::UndefU32)};
    for (const size_t merge : {2, 4}) {
        append(block[merge - 1], IR::Opcode::Void);
        IR::Inst* const phi = append(block[merge], IR::Opcode::Phi);
        phi->SetFlags(IR::Type::U32);
        phi->AddPhiOperand(block[merge - 2], undefined);
        phi->AddPhiOperand(block[merge - 1], IR::Value{1U});
    }

    IR::Program program{};
    program.stage = Shader::Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {block[0], block[1], block[2], block[3], block[4]};
    program.post_order_blocks = {block[4], block[3], block[2], block[1], block[0]};
    program.syntax_list = {
        {.data{.block = block[0]}, .type = Node::Type::Block},
        {.data{.if_node{a, block[1], block[2]}}, .type = Node::Type::If},
        {.data{.block = block[1]}, .type = Node::Type::Block},
        {.data{.end_if{block[2]}}, .type = Node::Type::EndIf},
        {.data{.block = block[2]}, .type = Node::Type::Block},
        {.data{.if_node{same_condition ? a : b, block[3], block[4]}}, .type = Node::Type::If},
        {.data{.block = block[3]}, .type = Node::Type::Block},
        {.data{.end_if{block[4]}}, .type = Node::Type::EndIf},
        {.data{.block = block[4]}, .type = Node::Type::Block},
        {.type = Node::Type::Return},
    };
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.has_broken_chained_undef = broken;
    Shader::Backend::Bindings bindings{};
    return Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings);
}

void Validate(const std::vector<uint32_t>& words) {
    const char* const validator = std::getenv("NXEMU_SPIRV_VAL");
    if (!validator || !*validator) {
        return;
    }
    const char* const path = "spirv_chained_undef.spv";
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(words.data()),
                                                static_cast<std::streamsize>(words.size() * 4));
    const std::string command = std::string{"\""} + validator + "\" --target-env vulkan1.1 " + path;
    Check(std::system(command.c_str()) == 0, "the module passes spirv-val");
    std::remove(path);
}

void Test(bool broken, bool same_condition) {
    const std::vector<uint32_t> words = Emit(broken, same_condition);
    std::map<uint32_t, uint32_t> constants; // id -> value
    std::set<uint32_t> undefined;
    std::vector<uint32_t> before; // what each OpPhi takes when its if is not entered
    for (size_t i = 5; i < words.size() && (words[i] >> 16) != 0; i += words[i] >> 16) {
        const uint32_t* const w = &words[i];
        switch (static_cast<spv::Op>(w[0] & 0xffff)) {
        case spv::Op::OpConstant:
            constants[w[2]] = w[3];
            break;
        case spv::Op::OpUndef:
            undefined.insert(w[2]);
            break;
        case spv::Op::OpPhi:
            before.push_back(w[3]);
            break;
        default:
            break;
        }
    }
    Check(before.size() == 2, "two OpPhi");
    if (before.size() == 2) {
        Check(undefined.contains(before[0]), "the first OpPhi keeps the undefined value");
        if (broken && same_condition) {
            const std::map<uint32_t, uint32_t>::const_iterator value = constants.find(before[1]);
            Check(value != constants.end() && value->second == 0, "the second OpPhi takes zero");
        } else {
            Check(undefined.contains(before[1]), "the second OpPhi keeps the undefined value");
        }
    }
    Validate(words);
}
} // namespace

int main() {
    for (const bool broken : {false, true}) {
        for (const bool same_condition : {false, true}) {
            Test(broken, same_condition);
        }
    }
    std::printf("chained undefined values: %d failures\n", failures);
    return failures == 0 ? 0 : 1;
}
