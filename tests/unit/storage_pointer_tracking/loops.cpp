// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <cstdio>
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"

namespace IR = Shader::IR;
struct Fixture {
    Shader::ObjectPool<IR::Inst> pool{128};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    IR::Program program;
    Fixture() { program.post_order_blocks.push_back(&block); }
    IR::U32 Base(uint32_t offset = 0x650) {
        return ir.GetCbuf(ir.Imm32(0), ir.Imm32(offset));
    }
    IR::Inst& Phi() {
        block.AppendNewInst(IR::Opcode::Phi, {});
        auto& phi = block.Instructions().back();
        phi.SetFlags(IR::Type::U32);
        return phi;
    }
    IR::U32 Value(IR::Inst& inst) { return IR::U32{IR::Value{&inst}}; }
    IR::U32 Identity(IR::Inst& inst) {
        block.AppendNewInst(IR::Opcode::Identity, {IR::Value{&inst}});
        return Value(block.Instructions().back());
    }
    void Incoming(IR::Inst& phi, const IR::U32& value) {
        phi.AddPhiOperand(&block, value);
    }
    bool Run(const IR::U32& low, unsigned accesses = 1, uint32_t expected_offset = 0x650) {
        const auto address = ir.PackUint2x32(ir.CompositeConstruct(low, Base(0x654)));
        for (unsigned i = 0; i < accesses; ++i)
            (void)ir.GlobalAtomicIAdd(address, ir.Imm32(1));
        Shader::HostTranslateInfo host{};
        host.min_ssbo_alignment = 16;
        Shader::Optimization::GlobalMemoryToStorageBufferPass(program, host);
        unsigned storage{}, global{};
        for (const auto& inst : block.Instructions()) {
            storage += inst.GetOpcode() == IR::Opcode::StorageAtomicIAdd32;
            global += inst.GetOpcode() == IR::Opcode::GlobalAtomicIAdd32;
        }
        if (storage == accesses && global == 0) {
            const auto& descriptors = program.info.storage_buffers_descriptors;
            return descriptors.size() == 1 && descriptors[0].cbuf_index == 0 &&
                   descriptors[0].cbuf_offset == expected_offset && descriptors[0].is_written;
        }
        return false;
    }
};

/// if (cond) { load the pointer }  merge  if (use condition) { access }
struct PredicatedFixture {
    enum class Use { Same, Not, Other, Always };

    Shader::ObjectPool<IR::Inst> pool{128};
    IR::Block entry{pool}, load{pool}, merge{pool}, use{pool};

    bool Run(Use predicate, bool negated_load = false, bool back_edge = false) {
        using Type = IR::AbstractSyntaxNode::Type;
        IR::IREmitter ir{entry};
        const auto cbuf = [](IR::IREmitter& at, uint32_t offset) {
            return at.GetCbuf(at.Imm32(0), at.Imm32(offset));
        };
        const IR::U1 cond = ir.IEqual(cbuf(ir, 0), ir.Imm32(0));
        const IR::U1 other = ir.IEqual(cbuf(ir, 4), ir.Imm32(0));
        const IR::U1 inverse = ir.LogicalNot(cond);
        const IR::U32 stale = cbuf(ir, 0x660);
        const IR::U1 load_cond = ir.ConditionRef(negated_load ? inverse : cond);
        IR::IREmitter load_ir{load};
        const IR::U32 pointer = cbuf(load_ir, 0x650);
        merge.AppendNewInst(IR::Opcode::Phi, {});
        IR::Inst& phi = merge.Instructions().back();
        phi.SetFlags(IR::Type::U32);
        phi.AddPhiOperand(&load, pointer);
        // A value that comes from a later block belongs to another iteration of a loop
        phi.AddPhiOperand(back_edge ? &use : &entry, stale);
        IR::IREmitter merge_ir{merge};
        const IR::U1 use_cond = merge_ir.ConditionRef(predicate == Use::Same  ? cond
                                                      : predicate == Use::Not ? inverse
                                                                              : other);
        IR::IREmitter use_ir{use};
        const IR::U64 address = use_ir.PackUint2x32(
            use_ir.CompositeConstruct(IR::U32{IR::Value{&phi}}, cbuf(use_ir, 0x654)));
        (void)use_ir.GlobalAtomicIAdd(address, use_ir.Imm32(1));

        IR::Program program;
        program.blocks = {&entry, &load, &merge, &use};
        program.post_order_blocks = {&use, &merge, &load, &entry};
        const auto add_block = [&](IR::Block* block) {
            IR::AbstractSyntaxNode node{};
            node.type = Type::Block;
            node.data.block = block;
            program.syntax_list.push_back(node);
        };
        const auto add_if = [&](const IR::U1& condition, IR::Block* body, IR::Block* end) {
            IR::AbstractSyntaxNode node{};
            node.type = Type::If;
            node.data.if_node.cond = condition;
            node.data.if_node.body = body;
            node.data.if_node.merge = end;
            program.syntax_list.push_back(node);
        };
        const auto add = [&](Type type) {
            IR::AbstractSyntaxNode node{};
            node.type = type;
            program.syntax_list.push_back(node);
        };
        add_block(&entry);
        add_if(load_cond, &load, &merge);
        add_block(&load);
        add(Type::EndIf);
        add_block(&merge);
        if (predicate != Use::Always) {
            add_if(use_cond, &use, nullptr);
        }
        add_block(&use);
        if (predicate != Use::Always) {
            add(Type::EndIf);
        }
        add(Type::Return);

        Shader::HostTranslateInfo host{};
        host.min_ssbo_alignment = 16;
        Shader::Optimization::GlobalMemoryToStorageBufferPass(program, host);
        const boost::container::static_vector<Shader::StorageBufferDescriptor, Shader::Info::MAX_SSBOS>&
            descriptors = program.info.storage_buffers_descriptors;
        const bool replaced = std::ranges::any_of(use.Instructions(), [](const IR::Inst& inst) {
            return inst.GetOpcode() == IR::Opcode::StorageAtomicIAdd32;
        });
        return replaced && descriptors.size() == 1 && descriptors[0].cbuf_offset == 0x650;
    }
};

int main() {
    unsigned failures{};
    const auto check = [&](bool ok, const char* label) {
        if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", label); }
    };
    {
        Shader::Info info{};
        info.uses_global_memory = true;
        info.stores_global_memory = true;
        info.nvn_buffer_base = 0x110;
        info.nvn_buffer_used.set(0);
        info.nvn_buffer_used.set(1);
        for (uint32_t i = 0; i < Shader::Info::MAX_SSBOS - 1; ++i) {
            info.storage_buffers_descriptors.push_back({.cbuf_index = 1, .cbuf_offset = i * 8, .count = 1});
        }
        info.storage_buffers_descriptors.push_back({.cbuf_index = 0, .cbuf_offset = 0x120, .count = 1});
        Shader::Optimization::AddNVNStorageBuffers(info);
        check(info.storage_buffers_descriptors.size() == Shader::Info::MAX_SSBOS &&
                  info.storage_buffers_descriptors.back().is_written,
              "a full table skips a missing fallback and still upgrades a later match");
        check(info.constant_buffer_used_sizes[0] == 0x12c &&
                  info.constant_buffer_used_sizes[1] == (Shader::Info::MAX_SSBOS - 1) * 8,
              "only NVN descriptors need a size word");
    }
    { Fixture f; check(f.Run(f.Base()), "direct base remains supported"); }
    for (bool identity : {false, true}) {
        Fixture f;
        const auto base = f.Base();
        auto& phi = f.Phi();
        f.Incoming(phi, base);
        f.Incoming(phi, identity ? f.Identity(phi) : f.Value(phi));
        check(f.Run(f.Value(phi)), "unchanged loop pointer retains its descriptor");
    }
    {
        Fixture f;
        const auto base = f.Base();
        auto& loop = f.Phi();
        f.Incoming(loop, base);
        f.Incoming(loop, f.Identity(loop));
        auto& outer = f.Phi();
        f.Incoming(outer, base);
        f.Incoming(outer, f.Value(loop));
        check(f.Run(f.Value(outer)), "outer merge agrees with invariant loop base");
    }
    {
        Fixture f; auto& phi = f.Phi();
        f.Incoming(phi, f.Value(phi));
        check(!f.Run(f.Value(phi)), "unanchored loop is rejected");
    }
    {
        Fixture f; const auto base = f.Base(); const auto other = f.Base(0x660);
        auto& phi = f.Phi();
        f.Incoming(phi, base); f.Incoming(phi, other); f.Incoming(phi, f.Value(phi));
        check(!f.Run(f.Value(phi)), "different descriptors remain rejected");
    }
    {
        Fixture f; const auto base = f.Base(); auto& phi = f.Phi();
        f.Incoming(phi, base);
        f.Incoming(phi, f.ir.IAdd(f.Value(phi), f.ir.Imm32(4)));
        check(!f.Run(f.Value(phi)), "changed loop pointer remains rejected");
    }
    {
        Fixture f; const auto base = f.Base(); auto& a = f.Phi(); auto& b = f.Phi();
        f.Incoming(a, base); f.Incoming(a, f.Value(b));
        f.Incoming(b, f.Value(a));
        check(!f.Run(f.Value(a)), "mutual recursion remains conservative");
    }
    {
        Fixture f; const auto base = f.Base();
        const auto address = f.ir.PackUint2x32(f.ir.CompositeConstruct(base, f.Base(0x654)));
        const auto loaded = f.ir.LoadGlobal32(address);
        auto& phi = f.Phi();
        f.Incoming(phi, base); f.Incoming(phi, loaded); f.Incoming(phi, f.Value(phi));
        check(!f.Run(f.Value(phi)), "pointer loaded from memory is not its source descriptor");
    }
    for (uint32_t offset : {0x310U, 0x650U}) {
        Fixture f;
        auto low = f.Base(offset);
        for (unsigned i = 0; i < 512; ++i) low = f.ir.IAdd(low, f.ir.Imm32(4));
        check(f.Run(low, 256, offset), "repeated biased/unbiased address preserves descriptor");
    }
    {
        Fixture f;
        check(!f.Run(f.ir.Imm32(7), 256), "repeated untracked address remains global");
    }
    {
        using Use = PredicatedFixture::Use;
        const auto run = [](auto... args) {
            PredicatedFixture fixture;
            return fixture.Run(args...);
        };
        check(run(Use::Same), "pointer loaded and used under one predicate");
        check(run(Use::Not, true), "same with the negated predicate");
        check(!run(Use::Not), "a use under the opposite predicate reads the stale value");
        check(!run(Use::Same, true), "a load under the opposite predicate is not used");
        check(!run(Use::Other), "an unrelated predicate says nothing");
        check(!run(Use::Always), "a use without a predicate can read the stale value");
        check(!run(Use::Same, false, true), "a loop header says nothing about its values");
    }
    return failures ? 1 : 0;
}
