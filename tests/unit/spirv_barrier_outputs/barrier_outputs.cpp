// SPDX-License-Identifier: GPL-2.0-or-later

// Barriers and indexed attribute stores through the production SPIR-V backend:
// - BAR and MEMBAR.CTA use the Workgroup memory scope only where Vulkan allows it without the
//   Vulkan memory model: compute programs. A tessellation control BAR orders its outputs with
//   the Invocation memory scope and no semantics, as glslang emits barrier(); MEMBAR.CTA in a
//   graphics stage orders at the Device scope.
// - Global memory helpers can index one descriptor array of the storage buffers, with one access
//   whatever the number of buffers. Their search is run here on ranges at the limits.
// - The quick build of a program calls these helpers, and changes nothing else.
// - A program that stores attributes by index keeps the attributes it also stores directly as
//   outputs, even when the header's output map leaves them out, and the indexed store function
//   only switches over the outputs the map lists.
// - A program can read the tessellation levels.
// If NXEMU_SPIRV_VAL names spirv-val, each module is also validated with it. An optional argument
// runs only the section of that name.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/bindings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/backend/spirv/quick_build.h"
#include "yuzu_shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/object_pool.h"

VideoSettings videoSettings{};
namespace IR = Shader::IR;

namespace {
unsigned failures{};
void Check(bool ok, const std::string& label) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", label.c_str());
    }
}

class HeaderEnvironment final : public Shader::Environment {
public:
    explicit HeaderEnvironment(Shader::Stage program_stage) {
        stage = program_stage;
    }
    Shader::ProgramHeader& Header() {
        return sph;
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

struct Module {
    std::vector<uint32_t> words;
    std::map<uint32_t, uint32_t> constants; // id -> 32-bit value
};

void Validate(const std::vector<uint32_t>& words, const std::string& name) {
    const char* const validator{std::getenv("NXEMU_SPIRV_VAL")};
    if (!validator) {
        return;
    }
    const std::string path{"barrier_outputs_" + name + ".spv"};
    {
        std::ofstream file{path, std::ios::binary};
        file.write(reinterpret_cast<const char*>(words.data()),
                   static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
    }
    // The renderer needs uniformBufferStandardLayout for its views of constant buffers
    const std::string command{std::string{"\""} + validator +
                              "\" --target-env vulkan1.1 --uniform-buffer-standard-layout " + path};
    Check(std::system(command.c_str()) == 0, name + " passes spirv-val");
}

Module Emit(IR::Program& program, const std::string& name, Shader::Profile profile = {}) {
    profile.supported_spirv = 0x00010300;
    profile.max_user_clip_distances = 8;
    Shader::RuntimeInfo runtime{};
    Shader::Backend::Bindings bindings{};
    Module module;
    module.words = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    for (size_t i = 5; i < module.words.size();) {
        const uint32_t count{module.words[i] >> 16};
        if (count == 0 || i + count > module.words.size()) {
            throw std::runtime_error("malformed module");
        }
        if (static_cast<spv::Op>(module.words[i] & 0xffff) == spv::Op::OpConstant && count == 4) {
            module.constants[module.words[i + 2]] = module.words[i + 3];
        }
        i += count;
    }
    Validate(module.words, name);
    return module;
}

// Calls visit(opcode, words) for each instruction
template <typename Visit>
void ForEach(const Module& module, Visit&& visit) {
    for (size_t i = 5; i < module.words.size();) {
        const uint32_t count{module.words[i] >> 16};
        visit(static_cast<spv::Op>(module.words[i] & 0xffff), module.words.data() + i);
        i += count;
    }
}

struct Program {
    Shader::ObjectPool<IR::Inst> inst_pool{64};
    Shader::ObjectPool<IR::Block> block_pool{4};
    IR::Block* block{block_pool.Create(inst_pool)};
    IR::Program program{};

    explicit Program(Shader::Stage stage) {
        program.stage = stage;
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
    }
};

const char* StageName(Shader::Stage stage) {
    switch (stage) {
    case Shader::Stage::Compute:
        return "compute";
    case Shader::Stage::TessellationControl:
        return "tessellation control";
    case Shader::Stage::Fragment:
        return "fragment";
    default:
        return "vertex";
    }
}

struct FoundElement {
    uint64_t buffer{};
    uint64_t element{};
    bool operator==(const FoundElement&) const = default;
};

// Runs the helper that loads 32 bits of global memory from an array of buffers, and returns the
// element it reads, or nothing when no buffer holds the address.
std::optional<FoundElement> FindElement(const Module& module, const std::map<uint64_t, uint32_t>& cbuf,
                                        uint64_t address, std::array<uint32_t, 4> sizes = {}) {
    std::map<uint32_t, uint32_t> bits, pointees, bindings;
    uint32_t skip_to{};
    std::map<uint32_t, uint64_t> values, uniforms, buffers;
    uint32_t uint_type{};
    uint32_t return_type{};
    bool is_running{}, is_done{}, is_found{};
    std::optional<FoundElement> result;
    ForEach(module, [&](spv::Op op, const uint32_t* w) {
        const auto set{[&](uint64_t value) {
            values[w[2]] = bits.at(w[1]) == 32 ? value & 0xffff'ffff : value;
        }};
        const auto get{[&](uint32_t word) { return values.at(w[word]); }};
        switch (op) {
        case spv::Op::OpDecorate:
            if (w[2] == static_cast<uint32_t>(spv::Decoration::Binding)) {
                bindings[w[1]] = w[3];
            }
            return;
        case spv::Op::OpVariable:
            if (w[3] == static_cast<uint32_t>(spv::StorageClass::StorageBuffer)) {
                buffers[w[2]] = bindings.at(w[2]) - 1;
            }
            return;
        case spv::Op::OpTypeBool: bits[w[1]] = 1; return;
        case spv::Op::OpTypeInt:
            bits[w[1]] = w[2];
            uint_type = w[2] == 32 && w[3] == 0 ? w[1] : uint_type;
            return;
        case spv::Op::OpTypeVector: bits[w[1]] = bits.contains(w[2]) ? bits[w[2]] * w[3] : 0; return;
        case spv::Op::OpTypePointer: pointees[w[1]] = w[3]; return;
        case spv::Op::OpConstant:
            values[w[2]] = w[3] | (w[0] >> 16 == 5 ? uint64_t{w[4]} << 32 : 0);
            return;
        case spv::Op::OpConstantNull: values[w[2]] = 0; return;
        case spv::Op::OpFunction: return_type = w[1]; return;
        case spv::Op::OpFunctionParameter:
            is_running = !is_done && return_type == uint_type && bits[w[1]] == 64;
            values[w[2]] = address;
            return;
        case spv::Op::OpFunctionEnd:
            is_done |= is_running;
            is_running = false;
            return;
        default: break;
        }
        if (!is_running || result) {
            return;
        }
        if (skip_to != 0) {
            if (op == spv::Op::OpLabel && w[1] == skip_to) {
                skip_to = 0;
            }
            return;
        }
        switch (op) {
        case spv::Op::OpArrayLength:
            set(sizes.at(buffers.at(w[3])) / 4);
            break;
        case spv::Op::OpAccessChain:
            if (const uint32_t count{w[0] >> 16}; count == 5) {
                buffers[w[2]] = get(4);
            } else if (buffers.contains(w[3])) {
                if (is_found) {
                    result = FoundElement{buffers.at(w[3]), get(5)};
                }
            } else {
                uniforms[w[2]] = get(5) * (bits.at(pointees.at(w[1])) / 8);
            }
            break;
        case spv::Op::OpLoad: {
            if (!uniforms.contains(w[3])) {
                break;
            }
            const uint64_t offset{uniforms.at(w[3])};
            set(cbuf.at(offset) |
                (bits.at(w[1]) == 64 ? uint64_t{cbuf.at(offset + 4)} << 32 : 0));
            break;
        }
        case spv::Op::OpBitcast:
        case spv::Op::OpUConvert: set(get(3)); break;
        case spv::Op::OpCompositeExtract: set(get(3) >> (32 * w[4])); break;
        case spv::Op::OpIAdd: set(get(3) + get(4)); break;
        case spv::Op::OpISub: set(get(3) - get(4)); break;
        case spv::Op::OpIMul: set(get(3) * get(4)); break;
        case spv::Op::OpBitwiseAnd: set(get(3) & get(4)); break;
        case spv::Op::OpBitwiseOr: set(get(3) | get(4)); break;
        case spv::Op::OpShiftLeftLogical: set(get(3) << get(4)); break;
        case spv::Op::OpLogicalAnd: set(get(3) && get(4)); break;
        case spv::Op::OpIEqual: set(get(3) == get(4)); break;
        case spv::Op::OpINotEqual: set(get(3) != get(4)); break;
        case spv::Op::OpUGreaterThanEqual: set(get(3) >= get(4)); break;
        case spv::Op::OpULessThanEqual: set(get(3) <= get(4)); break;
        case spv::Op::OpShiftRightLogical: set(get(3) >> get(4)); break;
        case spv::Op::OpULessThan: set(get(3) < get(4)); break;
        case spv::Op::OpSelect: set(get(3) ? get(4) : get(5)); break;
        case spv::Op::OpExtInst:
            Check(w[4] == 38, "the search only uses UMin");
            set(std::min(get(5), get(6)));
            break;
        case spv::Op::OpBranchConditional:
            is_found = values.at(w[1]) != 0;
            if (!is_found) {
                skip_to = w[3];
            }
            break;
        case spv::Op::OpLabel:
        case spv::Op::OpSelectionMerge:
        case spv::Op::OpReturnValue: break;
        default: throw std::runtime_error("unexpected instruction in the search");
        }
    });
    Check(is_done, "the module has a helper that loads 32 bits");
    return result;
}

// Four storage buffers after a constant buffer, the third one written. The program copies a value
// between two addresses and adds to a third one.
void StorageBufferArray() {
    const auto emit{[](bool index_array, bool cas_loop, const char* name, uint32_t stride = 16,
                       bool has_written = true, uint32_t first = 0x200) {
        HeaderEnvironment env{Shader::Stage::Compute};
        Program source{Shader::Stage::Compute};
        IR::IREmitter ir{*source.block};
        const auto address{[&](uint32_t offset) {
            return IR::U64{ir.PackUint2x32(ir.CompositeConstruct(
                ir.GetCbuf(ir.Imm32(0), ir.Imm32(offset)), ir.GetCbuf(ir.Imm32(0), ir.Imm32(offset + 4))))};
        }};
        ir.WriteGlobal64(address(0x100), ir.LoadGlobal64(address(0x108)));
        (void)ir.GlobalAtomicIAdd(address(0x110), IR::U32U64{ir.Imm32(3)});
        source.Finish();
        Shader::Optimization::CollectShaderInfoPass(env, source.program);
        Shader::Info& info{source.program.info};
        info.uses_global_increment = cas_loop;
        info.used_storage_buffer_types |= IR::Type::U32 | IR::Type::U32x2 | IR::Type::U32x4;
        info.used_constant_buffer_types |= IR::Type::U32 | IR::Type::U32x2;
        for (uint32_t i = 0; i < 4; ++i) {
            info.storage_buffers_descriptors.push_back(
                {.cbuf_index = 0, .cbuf_offset = first + i * stride, .count = 1, .is_written = has_written && i == 2});
        }
        Shader::Profile profile{};
        profile.support_int64 = true;
        profile.support_descriptor_aliasing = true;
        profile.min_ssbo_alignment = 16;
        profile.index_storage_buffer_array = index_array;
        Module module{Emit(source.program, name, profile)};
        Check(info.storage_buffer_array == (index_array && !cas_loop),
              std::string{name} + ": the layout knows whether the buffers are an array");
        return module;
    }};
    struct Counts {
        int buffers{}, first_binding{}, stores{}, atomics{}, non_uniform{};
        bool capability{}, arrays_of_four{true};
    };
    const auto count{[](const Module& module) {
        Counts result;
        std::map<uint32_t, uint32_t> pointers, lengths, bindings;
        std::vector<std::pair<uint32_t, uint32_t>> buffers;
        ForEach(module, [&](spv::Op op, const uint32_t* w) {
            switch (op) {
            case spv::Op::OpCapability:
                result.capability |=
                    w[1] == static_cast<uint32_t>(spv::Capability::StorageBufferArrayNonUniformIndexing);
                break;
            case spv::Op::OpTypePointer: pointers[w[1]] = w[3]; break;
            case spv::Op::OpTypeArray: lengths[w[1]] = module.constants.at(w[3]); break;
            case spv::Op::OpVariable:
                if (w[3] == static_cast<uint32_t>(spv::StorageClass::StorageBuffer)) {
                    buffers.emplace_back(w[1], w[2]);
                }
                break;
            case spv::Op::OpDecorate:
                if (w[2] == static_cast<uint32_t>(spv::Decoration::Binding)) {
                    bindings[w[1]] = w[3];
                }
                result.non_uniform += w[2] == static_cast<uint32_t>(spv::Decoration::NonUniform);
                break;
            case spv::Op::OpStore: ++result.stores; break;
            case spv::Op::OpAtomicIAdd: ++result.atomics; break;
            default: break;
            }
        });
        result.buffers = static_cast<int>(buffers.size());
        for (const auto& [type, id] : buffers) {
            const std::map<uint32_t, uint32_t>::iterator length{lengths.find(pointers.at(type))};
            result.arrays_of_four &= length != lengths.end() && length->second == 4;
            result.first_binding += bindings.at(id) == 1;
        }
        return result;
    }};
    const Counts separate{count(emit(false, false, "buffers_separate"))};
    Check(!separate.capability && separate.non_uniform == 0 && separate.buffers % 4 == 0 &&
              !separate.arrays_of_four,
          "other drivers keep one descriptor per buffer");
    const Counts array{count(emit(true, false, "buffers_array"))};
    Check(array.buffers * 4 == separate.buffers && array.arrays_of_four &&
              array.first_binding == array.buffers,
          "every view of the buffers is an array of all of them, at the first binding");
    Check(array.capability && array.non_uniform != 0, "the index of the array is not uniform");
    Check(array.stores == separate.stores && array.atomics == 1,
          "a helper accesses the array once");
    const Counts scattered{count(emit(true, false, "buffers_scattered", 32))};
    Check(scattered.buffers == array.buffers && scattered.stores == array.stores,
          "buffers that are not in a table are an array too");
    const Counts read_only{count(emit(true, false, "buffers_read_only", 16, false))};
    Check(read_only.buffers == array.buffers && read_only.stores == 0 && read_only.atomics == 0,
          "buffers that are only read are never written");
    for (const uint32_t stride : {16U, 32U}) {
        const Module module{emit(true, false, "buffers_search", stride)};
        struct Range {
            uint64_t base;
            uint32_t size;
        };
        static constexpr std::array<Range, 4> ranges{{
            {0xffff'ffff'ffff'ffff, 0xffff'ffff}, // Never set by the game
            {0x1'0000'0008, 0xffff'ffff},
            {0x3'0000'0010, 64},
            {0x1000, 6},
        }};
        std::map<uint64_t, uint32_t> cbuf;
        for (uint32_t i = 0; i < ranges.size(); ++i) {
            cbuf[0x200 + i * stride] = static_cast<uint32_t>(ranges[i].base);
            cbuf[0x204 + i * stride] = static_cast<uint32_t>(ranges[i].base >> 32);
            cbuf[0x208 + i * stride] = ranges[i].size;
        }
        const auto finds{[&](uint64_t address, std::optional<FoundElement> expected) {
            return FindElement(module, cbuf, address) == expected;
        }};
        Check(finds(0x1000, FoundElement{3, 0}), "a range that ends past 2^64 hides no buffer");
        Check(finds(0x1'0000'0018, FoundElement{1, 6}), "the offset starts at the aligned address");
        Check(finds(0x2'0000'0000, std::nullopt), "an offset past 32 bits does not wrap around");
        Check(finds(0x3'0000'0010, FoundElement{2, 0}) && finds(0x3'0000'004c, FoundElement{2, 15}),
              "both ends of a buffer are found");
        Check(finds(0x3'0000'000c, std::nullopt) && finds(0x3'0000'0050, std::nullopt),
              "addresses next to a buffer are in no buffer");
        Check(finds(0x1004, std::nullopt), "an access must fit in its buffer");
    }
    for (const bool array_layout : {false, true}) {
        const Module mixed{emit(array_layout, false, array_layout ? "mixed_array" : "mixed_separate",
                                16, true, 0x600)};
        // Only the first descriptor has a size word. The others have no bytes at +8.
        const std::map<uint64_t, uint32_t> cbuf{
            {0x600, 0x100000}, {0x604, 1}, {0x608, 0x140000},
            {0x610, 0x120008}, {0x614, 1}, {0x620, 0x130000}, {0x624, 1},
            {0x630, 0}, {0x634, 0}};
        const auto find = [&](uint64_t addr) {
            return FindElement(mixed, cbuf, addr, {0x140000, 0x10000, 1, 0x1000});
        };
        Check(find(0x1'0012'0008) == FoundElement{1, 2}, "closest complete binding wins");
        Check(find(0x1'0012'0004) == FoundElement{0, 0x8001}, "alignment bytes are excluded");
        Check(find(0x1'0012'fffc) == FoundElement{1, 0x3fff}, "last full word is accessible");
        Check(find(0x1'0013'0000) == FoundElement{0, 0xc000}, "one-byte dummy binding cannot win");
        Check(find(0x1'0014'0000) == FoundElement{0, 0x10000}, "shorter binding cannot shadow");
        Check(!find(4), "zero base cannot match a dummy buffer");
    }
    const Counts loop{count(emit(true, true, "buffers_cas_loop"))};
    Check(!loop.capability && loop.buffers == separate.buffers,
          "compare-exchange loops keep separate buffers");
}

void QuickBuild() {
    const auto emit{[](uint32_t num_accesses, uint32_t num_other_calls = 0) {
        HeaderEnvironment env{Shader::Stage::Compute};
        Program source{Shader::Stage::Compute};
        IR::IREmitter ir{*source.block};
        for (uint32_t i = 0; i < num_accesses; ++i) {
            const IR::U64 address{ir.PackUint2x32(ir.CompositeConstruct(
                ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x100 + i * 8)), ir.Imm32(1)))};
            ir.WriteGlobal32(address, ir.Imm32(i));
        }
        const IR::U32 cbuf{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0))};
        for (uint32_t i = 0; i < num_other_calls; ++i) {
            (void)ir.GetCbuf(cbuf, ir.Imm32(i * 4));
        }
        source.Finish();
        Shader::Optimization::CollectShaderInfoPass(env, source.program);
        Shader::Info& info{source.program.info};
        info.used_storage_buffer_types |= IR::Type::U32 | IR::Type::U32x2 | IR::Type::U32x4;
        info.used_constant_buffer_types |= IR::Type::U32 | IR::Type::U32x2;
        for (uint32_t i = 0; i < 4; ++i) {
            info.storage_buffers_descriptors.push_back(
                {.cbuf_index = 0, .cbuf_offset = 0x400 + i * 16, .count = 1, .is_written = true});
        }
        Shader::Profile profile{};
        profile.support_int64 = true;
        profile.support_descriptor_aliasing = true;
        profile.min_ssbo_alignment = 16;
        profile.index_storage_buffer_array = true;
        return Emit(source.program, "quick_final", profile);
    }};
    using Shader::Backend::SPIRV::QuickBuildModule;
    Check(QuickBuildModule(emit(31).words, 4).empty(), "few accesses keep a single build");
    Check(QuickBuildModule(emit(1, 31).words, 4).empty(), "calls to other functions do not count");
    const Module final_build{emit(32, 1)};
    Module quick{final_build};
    quick.words = QuickBuildModule(final_build.words, 4);
    Check(quick.words.size() == final_build.words.size(), "many accesses get a quick build");
    if (quick.words.empty()) {
        return;
    }
    Validate(quick.words, "quick");
    size_t num_changes{}, num_helpers{};
    for (size_t i = 0; i < quick.words.size(); ++i) {
        num_changes += quick.words[i] != final_build.words[i];
    }
    uint32_t address_type{};
    size_t num_functions{};
    bool calls{}, is_first_parameter{};
    ForEach(quick, [&](spv::Op op, const uint32_t* w) {
        if (op == spv::Op::OpTypeInt && w[2] == 64) {
            address_type = w[1];
        } else if (op == spv::Op::OpFunction) {
            calls = w[3] == static_cast<uint32_t>(spv::FunctionControlMask::DontInline);
            num_helpers += calls;
            ++num_functions;
            is_first_parameter = true;
        } else if (op == spv::Op::OpFunctionParameter && is_first_parameter) {
            Check(calls == (w[1] == address_type), "only the helpers of global memory are called");
            is_first_parameter = false;
        }
    });
    Check(num_helpers == 6 && num_functions > num_helpers + 1 && num_changes == num_helpers,
          "nothing else changes");
    for (size_t i = 5; i < final_build.words.size(); i += final_build.words[i] >> 16) {
        const spv::Op op{static_cast<spv::Op>(final_build.words[i] & 0xffff)};
        if (op == spv::Op::OpTypeInt || op == spv::Op::OpFunction ||
            op == spv::Op::OpFunctionParameter || op == spv::Op::OpFunctionCall) {
            std::vector<uint32_t> cut{final_build.words};
            cut.resize(i + 1);
            cut.back() = (cut.back() & 0xffff) | 1 << 16;
            Check(QuickBuildModule(cut, 1'000'000).empty(), "a cut instruction is refused");
        }
    }
    quick.words[5] = 0;
    Check(QuickBuildModule(quick.words, 4).empty(), "a broken module is refused");
}

void Barriers() {
    // BAR: compute and tessellation control, the stages that allow a control barrier
    for (const Shader::Stage stage : {Shader::Stage::Compute, Shader::Stage::TessellationControl}) {
        Program source{stage};
        source.block->PrependNewInst(source.block->end(), IR::Opcode::Barrier, {});
        source.Finish();
        const std::string name{std::string{"BAR in "} + StageName(stage)};
        const Module module{Emit(source.program, stage == Shader::Stage::Compute ? "bar_compute"
                                                                                 : "bar_tess")};
        int barriers{};
        ForEach(module, [&](spv::Op op, const uint32_t* w) {
            if (op != spv::Op::OpControlBarrier) {
                return;
            }
            ++barriers;
            const uint32_t execution{module.constants.at(w[1])};
            const uint32_t memory{module.constants.at(w[2])};
            const uint32_t semantics{module.constants.at(w[3])};
            Check(execution == static_cast<uint32_t>(spv::Scope::Workgroup),
                  name + ": Workgroup execution scope");
            if (stage == Shader::Stage::Compute) {
                Check(memory == static_cast<uint32_t>(spv::Scope::Workgroup),
                      name + ": Workgroup memory scope");
                Check(semantics != 0, name + ": orders workgroup memory");
            } else {
                Check(memory == static_cast<uint32_t>(spv::Scope::Invocation),
                      name + ": Invocation memory scope, got " + std::to_string(memory));
                Check(semantics == 0, name + ": no semantics, got " + std::to_string(semantics));
            }
        });
        Check(barriers == 1, name + ": one control barrier");
    }
    // MEMBAR.CTA: the Workgroup scope only in compute
    for (const Shader::Stage stage :
         {Shader::Stage::Compute, Shader::Stage::Fragment, Shader::Stage::VertexB}) {
        Program source{stage};
        source.block->PrependNewInst(source.block->end(), IR::Opcode::WorkgroupMemoryBarrier, {});
        source.Finish();
        const std::string name{std::string{"MEMBAR.CTA in "} + StageName(stage)};
        const Module module{Emit(source.program, std::string{"membar_"} +
                                                     (stage == Shader::Stage::Compute ? "compute"
                                                      : stage == Shader::Stage::Fragment
                                                          ? "fragment"
                                                          : "vertex"))};
        int barriers{};
        ForEach(module, [&](spv::Op op, const uint32_t* w) {
            if (op != spv::Op::OpMemoryBarrier) {
                return;
            }
            ++barriers;
            const uint32_t scope{module.constants.at(w[1])};
            const uint32_t expected{static_cast<uint32_t>(
                stage == Shader::Stage::Compute ? spv::Scope::Workgroup : spv::Scope::Device)};
            Check(scope == expected, name + ": memory scope " + std::to_string(scope) +
                                         ", expected " + std::to_string(expected));
        });
        Check(barriers == 1, name + ": one memory barrier");
    }
}

// A tessellation evaluation program whose header lists generic 0 as its only output, stores
// generic 0 by index, and the position and generic 1 directly.
void IndexedStores() {
    HeaderEnvironment env{Shader::Stage::TessellationEval};
    env.Header().vtg.omap_generic_vector[0] = 0x0f;
    Program source{Shader::Stage::TessellationEval};
    IR::IREmitter ir{*source.block};
    const IR::U32 vertex{ir.Imm32(0)};
    for (uint32_t component = 0; component < 4; ++component) {
        ir.SetAttribute(IR::Attribute::PositionX + component, ir.Imm32(1.0f), vertex);
    }
    ir.SetAttribute(IR::Attribute::Generic1X, ir.Imm32(0.5f), vertex);
    ir.SetAttributeIndexed(ir.Imm32(static_cast<uint32_t>(IR::Attribute::Generic0X) * 4),
                           ir.Imm32(2.0f), vertex);
    source.Finish();
    Shader::Optimization::CollectShaderInfoPass(env, source.program);
    const Shader::Info& info{source.program.info};
    Check(info.stores_indexed_attributes, "the program stores attributes by index");
    Check(info.stores.Generic(0), "generic 0, listed by the header, is an output");
    Check(info.stores.AnyComponent(IR::Attribute::PositionX),
          "the position, stored directly, stays an output");
    Check(info.stores.Generic(1), "generic 1, stored directly, stays an output");
    Check(info.indexed_stores.Generic(0), "indexed stores may write generic 0");
    Check(!info.indexed_stores.Generic(1), "indexed stores can't reach generic 1");
    Check(!info.indexed_stores.AnyComponent(IR::Attribute::PositionX),
          "indexed stores can't reach the position");

    const Module module{Emit(source.program, "indexed_stores")};
    // The indexed store function switches over generic 0 only: one case
    int cases{-1};
    ForEach(module, [&](spv::Op op, const uint32_t* w) {
        if (op == spv::Op::OpSwitch) {
            cases = static_cast<int>(((w[0] >> 16) - 3) / 2);
        }
    });
    Check(cases == 1, "the indexed store switch has one case, got " + std::to_string(cases));
}

// The tessellation levels are outputs that a control program can read back, and inputs of the
// evaluation program.
void TessellationLevels() {
    const auto emit{[](Shader::Stage stage, IR::Patch patch, bool writes, const char* name) {
        HeaderEnvironment env{stage};
        Program source{stage};
        IR::IREmitter ir{*source.block};
        if (writes) {
            ir.SetPatch(patch, ir.Imm32(2.0f));
        }
        const IR::F32 level{ir.GetPatch(patch)};
        if (stage == Shader::Stage::TessellationControl) {
            ir.SetPatch(IR::Patch::Component0, level);
        } else {
            ir.SetAttribute(IR::Attribute::PositionX, level, ir.Imm32(0));
        }
        source.Finish();
        Shader::Optimization::CollectShaderInfoPass(env, source.program);
        return Emit(source.program, name);
    }};
    const auto count{[](const Module& module, spv::BuiltIn built_in, spv::StorageClass storage) {
        std::map<uint32_t, uint32_t> variables;
        ForEach(module, [&](spv::Op op, const uint32_t* w) {
            if (op == spv::Op::OpVariable) {
                variables[w[2]] = w[3];
            }
        });
        int found{};
        ForEach(module, [&](spv::Op op, const uint32_t* w) {
            if (op == spv::Op::OpDecorate &&
                w[2] == static_cast<uint32_t>(spv::Decoration::BuiltIn) &&
                w[3] == static_cast<uint32_t>(built_in)) {
                found += variables.at(w[1]) == static_cast<uint32_t>(storage) ? 1 : 100;
            }
        });
        return found;
    }};
    using spv::BuiltIn;
    using spv::StorageClass;
    const Module control{emit(Shader::Stage::TessellationControl, IR::Patch::TessellationLodRight,
                              true, "tess_control_outer")};
    Check(count(control, BuiltIn::TessLevelOuter, StorageClass::Output) == 1,
          "a control program reads its outer levels from one output");
    Check(count(control, BuiltIn::TessLevelInner, StorageClass::Output) == 0,
          "levels that are not used are not declared");
    const Module unwritten{emit(Shader::Stage::TessellationControl,
                                IR::Patch::TessellationLodInteriorV, false, "tess_control_inner")};
    Check(count(unwritten, BuiltIn::TessLevelInner, StorageClass::Output) == 1,
          "a control program can read a level it does not write");
    const Module outer{emit(Shader::Stage::TessellationEval, IR::Patch::TessellationLodLeft, false,
                            "tess_eval_outer")};
    Check(count(outer, BuiltIn::TessLevelOuter, StorageClass::Input) == 1,
          "an evaluation program reads the outer levels from an input");
    const Module inner{emit(Shader::Stage::TessellationEval, IR::Patch::TessellationLodInteriorU,
                            false, "tess_eval_inner")};
    Check(count(inner, BuiltIn::TessLevelInner, StorageClass::Input) == 1,
          "an evaluation program reads the inner levels from an input");
}

} // Anonymous namespace

int main(int argc, char** argv) {
    const auto run{[&](const char* name, void (*section)()) {
        if (argc < 2 || std::strcmp(argv[1], name) == 0) {
            try {
                section();
            } catch (const std::exception& e) {
                Check(false, std::string{name} + " threw: " + e.what());
            }
        }
    }};
    run("buffers", StorageBufferArray);
    run("quick", QuickBuild);
    run("barriers", Barriers);
    run("indexed", IndexedStores);
    run("levels", TessellationLevels);
    if (failures != 0) {
        std::printf("barrier outputs: %u failures\n", failures);
        return 1;
    }
    std::printf("barrier outputs: all checks passed\n");
    return 0;
}
