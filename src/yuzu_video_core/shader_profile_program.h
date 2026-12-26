// SPDX-License-Identifier: GPL-2.0-or-later
// What the game files alone tell of a program, without any draw.
#pragma once
#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include "common/json.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/attribute.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/modifiers.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_video_core/shader_profile_reuse.h"

namespace VideoCommon::StaticProgram {
// Runs unchanged at another start address of the same alignment mod 32: no absolute jump or PC
// read outside scheduling words (the check the first draw makes, CanRebase, is stricter).
inline bool Relocatable(std::string_view code, uint32_t start, bool compute = false) {
    for (size_t i = compute ? 0 : 10; i * 8 + 8 <= code.size(); ++i) {
        if ((start + i * 8) % 32 == 0) continue;
        uint64_t word;
        std::memcpy(&word, code.data() + i * 8, 8);
        if (ShaderProfile::DependsOnAddress(word)) return false;
    }
    return true;
}

// What a dispatch of a Switch 1 compute program is made with. Its NVN control section holds all of it.
struct Dispatch {
    std::array<uint32_t, 3> workgroup{};
    uint32_t shared_memory{}, local_memory{};

    static std::optional<Dispatch> Read(std::string_view control) {
        std::array<uint32_t, 7> words; // from +0x748: x, y, z, shared memory, -, -, local memory
        constexpr size_t Offset = 0x748;
        if (control.size() < Offset + sizeof(words)) return std::nullopt;
        std::memcpy(words.data(), control.data() + Offset, sizeof(words));
        Dispatch dispatch{{words[0], words[1], words[2]}, (words[3] + 0xff) & ~0xffU, words[6]};
        for (const uint32_t size : dispatch.workgroup) if (size == 0 || size > 1024) return std::nullopt;
        if (words[3] > 0x10000 || dispatch.local_memory > 0x100000) return std::nullopt;
        return dispatch;
    }
};

// Answers a translation from the game files and records what it asked.
class Environment final : public Shader::Environment {
public:
    Environment(std::string_view code_, Shader::Stage stage_, uint32_t start, std::string_view constants_, uint32_t bank_,
                      uint32_t viewport_, Shader::TextureType type_, const Dispatch& dispatch_ = {})
        : code{code_}, constants{constants_}, bank{bank_}, viewport{viewport_}, type{type_}, dispatch{dispatch_} {
        stage = stage_;
        start_address = start;
        is_proprietary_driver = bank == 2;
        if (stage != Shader::Stage::Compute) {
            if (code.size() < sizeof(sph)) throw std::runtime_error("program shorter than its header");
            std::memcpy(&sph, code.data(), sizeof(sph));
        }
        const uint64_t local = sph.LocalMemorySize() + sph.common3.shader_local_memory_crs_size;
        if (local > UINT32_MAX) throw std::runtime_error("local memory");
        local_memory = stage == Shader::Stage::Compute ? dispatch.local_memory : static_cast<uint32_t>(local);
    }
    uint64_t ReadInstruction(uint32_t address) override {
        if (address < start_address || address - start_address + 8 > code.size())
            throw std::runtime_error("read outside the program");
        uint64_t word;
        std::memcpy(&word, code.data() + (address - start_address), 8);
        return word;
    }
    uint32_t ReadCbufValue(uint32_t index, uint32_t offset) override {
        const uint64_t key = (uint64_t{index} << 32) | offset;
        uint32_t value{};
        if (index == bank) {
            // A texture handle: made up from its slot, so that each slot names its own texture.
            if (!in_query) throw std::runtime_error("texture bank read outside a texture query");
            value = (offset / 4 + 1) & 0xfffff;
        } else if (index == 1) {
            if (offset % 4 || offset + 4 > constants.size()) throw std::runtime_error("constant outside the program's own");
            std::memcpy(&value, constants.data() + offset, 4);
        } else {
            throw std::runtime_error("constant bank " + std::to_string(index));
        }
        cbuf_values[key] = value;
        return value;
    }
    uint32_t ReadTextureQuery(const Shader::TextureHandleSource& source, Shader::TextureQueryKind kind) override {
        in_query = true;
        try {
            const uint32_t answer = Shader::Environment::ReadTextureQuery(source, kind);
            in_query = false;
            return answer;
        } catch (...) {
            in_query = false;
            throw;
        }
    }
    Shader::TextureType ReadTextureType(uint32_t handle) override {
        const Shader::TextureType answer = buffers.contains(handle) ? Shader::TextureType::Buffer : type;
        texture_types[handle] = answer;
        return answer;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t) override {
        throw std::runtime_error("image format");
    }
    bool IsTexturePixelFormatInteger(uint32_t handle) override {
        return static_cast<uint32_t>(ReadTexturePixelFormat(handle)) != 0;
    }
    uint32_t ReadViewportTransformState() override { return viewport; }
    uint32_t TextureBoundBuffer() const override { return bank; }
    uint32_t LocalMemorySize() const override { return local_memory; }
    uint32_t SharedMemorySize() const override { return dispatch.shared_memory; }
    std::array<uint32_t, 3> WorkgroupSize() const override { return dispatch.workgroup; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t, uint32_t) override { return std::nullopt; }
    void Dump(uint64_t, uint64_t) override {}

    // A program fetches texels from a buffer as from a 1D texture, and games use buffers for that.
    // Returns whether the translated program has such a fetch, to be translated again.
    bool TakeFetchesAsBuffers(const Shader::IR::Program& program) {
        namespace IR = Shader::IR;
        const size_t known = buffers.size();
        for (const IR::Block* block : program.blocks) {
            for (const IR::Inst& inst : *block) {
                if (inst.GetOpcode() != IR::Opcode::ImageFetch) continue;
                const IR::TextureInstInfo flags = inst.Flags<IR::TextureInstInfo>();
                if (flags.type != Shader::TextureType::Color1D) continue;
                const Shader::TextureDescriptor& texture = program.info.texture_descriptors.at(flags.descriptor_index);
                Shader::TextureHandleSource source{};
                source.has_secondary = texture.has_secondary;
                source.cbuf_index = texture.cbuf_index;
                source.cbuf_offset = texture.cbuf_offset;
                source.shift_left = texture.shift_left;
                source.secondary_cbuf_index = texture.secondary_cbuf_index;
                source.secondary_cbuf_offset = texture.secondary_cbuf_offset;
                source.secondary_shift_left = texture.secondary_shift_left;
                source.handle_or_bits = texture.handle_or_bits;
                source.mask = texture.mask;
                source.secondary_mask = texture.secondary_mask;
                source.extra_terms = texture.extra_terms;
                in_query = true;
                buffers.insert(ResolveTextureHandle(source));
                in_query = false;
            }
        }
        return buffers.size() != known;
    }

    // The environment as a profile model holds it.
    JsonValue Model(const std::string& key) const {
        JsonValue env;
        env["cbuf_replacements"] = JsonValue(JsonValueType::Array);
        env["cbuf_values"] = JsonValue(JsonValueType::Array);
        for (const auto& [k, v] : cbuf_values) {
            JsonValue pair(JsonValueType::Array);
            pair.Append(JsonValue(std::to_string(k)));
            pair.Append(JsonValue(v));
            env["cbuf_values"].Append(std::move(pair));
        }
        env["guest_read_highest"] = static_cast<uint32_t>(start_address + code.size() - 8);
        env["guest_read_lowest"] = start_address;
        env["guest_start_address"] = start_address;
        env["local_memory_size"] = local_memory;
        env["shader"] = key;
        env["stage"] = static_cast<uint32_t>(stage);
        env["texture_bound"] = bank;
        env["texture_pixel_formats"] = JsonValue(JsonValueType::Array);
        env["texture_types"] = JsonValue(JsonValueType::Array);
        for (const auto& [h, t] : texture_types) {
            JsonValue pair(JsonValueType::Array);
            pair.Append(JsonValue(h));
            pair.Append(JsonValue(static_cast<uint32_t>(t)));
            env["texture_types"].Append(std::move(pair));
        }
        env["viewport_transform_state"] = viewport;
        if (stage == Shader::Stage::Compute) {
            env["shared_memory_size"] = dispatch.shared_memory;
            env["workgroup_size"] = JsonValue(JsonValueType::Array);
            for (const uint32_t size : dispatch.workgroup) env["workgroup_size"].Append(JsonValue(size));
        }
        return env;
    }

private:
    std::string_view code, constants;
    uint32_t bank, viewport, local_memory{};
    Shader::TextureType type;
    Dispatch dispatch;
    bool in_query{};
    std::map<uint64_t, uint32_t> cbuf_values;
    std::map<uint32_t, Shader::TextureType> texture_types;
    std::set<uint32_t> buffers;
};

// How a vertex program reads each generic attribute.
enum class InputType : uint8_t { Float, Unsigned, Signed };

// The type of each attribute, which a pipeline must know: an integer when the program only uses the
// attribute's bits in integer operations. An attribute also read as a float is one.
inline std::array<InputType, 32> InputTypes(const Shader::IR::Program& program) {
    namespace IR = Shader::IR;
    const auto attribute_bit = [](const IR::Inst& inst) -> uint32_t {
        if (inst.GetOpcode() != IR::Opcode::GetAttribute) return 0;
        const IR::Attribute attribute = inst.Arg(0).Attribute();
        return IR::IsGeneric(attribute) ? 1U << IR::GenericAttributeIndex(attribute) : 0;
    };
    const auto copies = [](IR::Opcode op) { return op == IR::Opcode::Phi || op == IR::Opcode::Identity; };
    const auto known = [](const std::map<const IR::Inst*, uint32_t>& values, const IR::Value& arg) -> uint32_t {
        if (arg.IsImmediate()) return 0;
        const std::map<const IR::Inst *, uint32_t>::const_iterator found = values.find(arg.InstRecursive());
        return found == values.end() ? 0 : found->second;
    };
    // Which attributes each value carries, as a float and as raw bits. Copies between blocks can
    // form loops: repeat until nothing changes.
    std::map<const IR::Inst*, uint32_t> floats, bits;
    for (bool changed = true; changed;) {
        changed = false;
        const auto add = [&](std::map<const IR::Inst*, uint32_t>& values, const IR::Inst& inst, uint32_t mask) {
            if (!mask) return;
            uint32_t& value = values[&inst];
            changed |= (value | mask) != value;
            value |= mask;
        };
        for (const IR::Block* block : program.blocks) {
            for (const IR::Inst& inst : *block) {
                const IR::Opcode op = inst.GetOpcode();
                add(floats, inst, attribute_bit(inst));
                if (op == IR::Opcode::BitCastU32F32) add(bits, inst, known(floats, inst.Arg(0)) | known(bits, inst.Arg(0)));
                if (op == IR::Opcode::BitCastF32U32) add(floats, inst, known(bits, inst.Arg(0)));
                if (!copies(op)) continue;
                for (size_t arg = 0; arg < inst.NumArgs(); ++arg) {
                    add(floats, inst, known(floats, inst.Arg(arg)));
                    add(bits, inst, known(bits, inst.Arg(arg)));
                }
            }
        }
    }
    uint32_t read_float = 0, read_unsigned = 0, read_signed = 0;
    for (const IR::Block* block : program.blocks) {
        for (const IR::Inst& inst : *block) {
            const IR::Opcode op = inst.GetOpcode();
            // Passed on unchanged: says nothing of the type
            if (copies(op) || op == IR::Opcode::BitCastU32F32 || op == IR::Opcode::BitCastF32U32 || op == IR::Opcode::SetAttribute) continue;
            const bool is_signed = op == IR::Opcode::ConvertF32S32 || op == IR::Opcode::ShiftRightArithmetic32 || op == IR::Opcode::BitFieldSExtract;
            for (size_t arg = 0; arg < inst.NumArgs(); ++arg) {
                read_float |= known(floats, inst.Arg(arg));
                (is_signed ? read_signed : read_unsigned) |= known(bits, inst.Arg(arg));
            }
        }
    }
    std::array<InputType, 32> types{};
    for (uint32_t i = 0; i < 32; ++i) {
        const uint32_t bit = 1U << i;
        if ((read_float & bit) == 0) types[i] = (read_signed & bit) ? InputType::Signed : (read_unsigned & bit) ? InputType::Unsigned : InputType::Float;
    }
    return types;
}

// A host with everything the translation asks about.
inline Shader::HostTranslateInfo Host() {
    Shader::HostTranslateInfo host{};
    host.support_float64 = host.support_float16 = host.support_int64 = true;
    host.support_snorm_render_buffer = host.support_viewport_index_layer = true;
    host.min_ssbo_alignment = 16;
    host.support_geometry_shader_passthrough = host.support_conditional_barrier = true;
    host.max_storage_images_per_stage = 8;
    host.support_null_descriptor = host.support_separate_sampler = true;
    return host;
}
} // namespace VideoCommon::StaticProgram
