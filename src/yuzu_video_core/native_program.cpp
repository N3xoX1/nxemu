// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <span>
#include <utility>

#include "common/cityhash.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ampere/direct/translate.h"
#include "yuzu_shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "yuzu_shader_recompiler/frontend/ampere/program_address_map.h"
#include "yuzu_shader_recompiler/frontend/ampere/program_capture.h"
#include "yuzu_shader_recompiler/frontend/ampere/program_override.h"
#include "yuzu_shader_recompiler/frontend/ampere/trap_guards.h"
#include "yuzu_shader_recompiler/program_header.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/native_program.h"

namespace VideoCommon {

using Shader::Ampere::Instruction;
using Shader::Ampere::ProgramCaptureState;

namespace {

constexpr uint32_t OPCODE_BPT = 0x95c;

// Changes the hashes of converted programs whenever their layout does
constexpr uint64_t HASH_VERSION = 0x4f554e4345000002ULL;
// The same for programs kept as Ampere code
constexpr uint64_t DIRECT_HASH_VERSION = 0x4f554e4344000001ULL;

/// NXEMU_AMPERE_DIRECT=1: translate Switch 2 programs from their Ampere code where the direct
/// translator handles every instruction, instead of converting them to Maxwell code first
bool DirectTranslationEnabled() {
    static const bool enabled = [] {
        const char* const value = std::getenv("NXEMU_AMPERE_DIRECT");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

bool DirectTranslationStage(Shader::Stage stage) {
    // TEMP: NXEMU_AMPERE_DIRECT_STAGES bit mask (1 vertex, 2 fragment, 4 compute) for bisecting
    static const unsigned mask = [] {
        const char* const value = std::getenv("NXEMU_AMPERE_DIRECT_STAGES");
        return value != nullptr ? static_cast<unsigned>(std::strtoul(value, nullptr, 0)) : 7u;
    }();
    switch (stage) {
    case Shader::Stage::VertexB:
        return (mask & 1) != 0;
    case Shader::Stage::Fragment:
        return (mask & 2) != 0;
    case Shader::Stage::Compute:
        return (mask & 4) != 0;
    default:
        return false;
    }
}

// TEMP: NXEMU_AMPERE_DIRECT_BISECT "bits:value": only programs whose address hash has those low bits
bool DirectTranslationBisect(uint64_t address) {
    static const std::pair<unsigned, unsigned> select = [] {
        const char* const value = std::getenv("NXEMU_AMPERE_DIRECT_BISECT");
        if (value == nullptr) {
            return std::pair<unsigned, unsigned>{0, 0};
        }
        char* end = nullptr;
        const unsigned bits = static_cast<unsigned>(std::strtoul(value, &end, 0));
        const unsigned want = *end == ':' ? static_cast<unsigned>(std::strtoul(end + 1, nullptr, 0)) : 0;
        return std::pair<unsigned, unsigned>{bits, want};
    }();
    if (select.first == 0) {
        return true;
    }
    const uint64_t hash = address;
    return (hash & ((1u << select.first) - 1)) == select.second;
}

/// The header, then each instruction as two words: what the direct translator reads
std::vector<uint64_t> LayOutAmpereCode(const Shader::ProgramHeader& header, std::span<const Instruction> instructions) {
    std::vector<uint64_t> code(sizeof(header) / sizeof(uint64_t));
    std::memcpy(code.data(), &header, sizeof(header));
    code.reserve(code.size() + instructions.size() * 2);
    for (const Instruction& instruction : instructions) {
        code.push_back(instruction.words[0] | (uint64_t{instruction.words[1]} << 32));
        code.push_back(instruction.words[2] | (uint64_t{instruction.words[3]} << 32));
    }
    return code;
}

// Reads a program one page at a time, so code the GPU wrote is flushed once per page.
class InstructionReader {
public:
    explicit InstructionReader(Tegra::MemoryManager& gpu_memory) : m_gpu_memory{gpu_memory} {}

    /// Returns false when the instruction is not mapped.
    bool Read(GPUVAddr address, Instruction& instruction) {
        if (address < m_begin || address + sizeof(Instruction) > m_end) {
            Load(address);
        }
        if (address + sizeof(Instruction) > m_end) {
            return false;
        }
        instruction = m_page[(address - m_begin) / sizeof(Instruction)];
        return true;
    }

private:
    static constexpr GPUVAddr READ_SIZE = 0x1000;

    void Load(GPUVAddr address) {
        const GPUVAddr next_page = (address | (READ_SIZE - 1)) + 1;
        m_begin = address;
        m_end = address;
        if (next_page - address >= sizeof(Instruction) &&
            m_gpu_memory.IsFullyMappedRange(address, next_page - address)) {
            m_gpu_memory.ReadBlock(address, m_page.data(), next_page - address);
            m_end = next_page;
        }
    }

    Tegra::MemoryManager& m_gpu_memory;
    std::array<Instruction, READ_SIZE / sizeof(Instruction)> m_page;
    GPUVAddr m_begin{};
    GPUVAddr m_end{};
};

std::vector<uint32_t> TrapOffsets(std::span<const Instruction> instructions) {
    std::vector<uint32_t> offsets;
    for (uint32_t index = 0; index < instructions.size(); ++index) {
        if (instructions[index].Bits(0, 12) == OPCODE_BPT) {
            offsets.push_back(index * static_cast<uint32_t>(sizeof(Instruction)));
        }
    }
    return offsets;
}

Shader::Ampere::TessellationStage TessellationStageOf(Shader::Stage stage) {
    switch (stage) {
    case Shader::Stage::TessellationControl:
        return Shader::Ampere::TessellationStage::Control;
    case Shader::Stage::TessellationEval:
        return Shader::Ampere::TessellationStage::Evaluation;
    default:
        return Shader::Ampere::TessellationStage::None;
    }
}

std::vector<uint64_t> LayOutCode(const Shader::ProgramHeader& header, const Shader::Ampere::LoweredProgram& lowered) {
    std::vector<uint64_t> code(sizeof(header) / sizeof(uint64_t));
    std::memcpy(code.data(), &header, sizeof(header));
    for (const uint64_t instruction : lowered.instructions) {
        if ((code.size() * sizeof(uint64_t)) % 32 == 0) {
            // Maxwell keeps a scheduling word in front of every three instructions
            code.push_back(0);
        }
        code.push_back(instruction);
    }
    code.push_back(0);
    Shader::Ampere::AppendNativeAddressMap(code, lowered.source_instruction_offsets);
    return code;
}

} // Anonymous namespace

std::vector<Instruction> ReadNativeCode(Tegra::MemoryManager& gpu_memory, GPUVAddr address) {
    std::vector<Instruction> instructions;
    InstructionReader reader{gpu_memory};
    ProgramCaptureState capture;
    for (uint32_t index = 0; index < ProgramCaptureState::MaximumInstructions; ++index) {
        Instruction instruction;
        if (!reader.Read(address + index * sizeof(Instruction), instruction)) {
            break;
        }
        instructions.push_back(instruction);
        const ProgramCaptureState::Result result = capture.Observe(instruction, index);
        if (result == ProgramCaptureState::Result::InvalidTarget) {
            throw Shader::RuntimeError("Shader at 0x{:x} branches out of bounds at 0x{:x}", address,
                                       index * sizeof(Instruction));
        }
        if (result == ProgramCaptureState::Result::Complete) {
            break;
        }
    }
    if (instructions.empty()) {
        throw Shader::RuntimeError("Shader at 0x{:x} is not mapped", address);
    }
    return instructions;
}

void CheckTrapGuards(const NativeProgram& program, const ReadConstant& read_constant) {
    if (!Shader::Ampere::VerifyTrapGuards(program.trap_prefix, read_constant)) {
        throw Shader::Ampere::TrapGuardError{};
    }
}

std::shared_ptr<const NativeProgram> LoadNativeProgram(Tegra::MemoryManager& gpu_memory, GPUVAddr address,
                                                       Shader::Stage stage, const ReadConstant& read_constant) {
    const bool is_compute = stage == Shader::Stage::Compute;
    const uint32_t header_size = is_compute ? 0 : NATIVE_HEADER_SIZE;
    Shader::ProgramHeader header{};
    if (!is_compute) {
        gpu_memory.ReadBlock(address, &header, sizeof(header));
    }
    const GPUVAddr code_address = address + header_size;
    const std::vector<Instruction> instructions = ReadNativeCode(gpu_memory, code_address);

    std::shared_ptr<NativeProgram> program = std::make_shared<NativeProgram>();
    const std::vector<uint32_t> traps = TrapOffsets(instructions);
    if (!traps.empty()) {
        if (!is_compute) {
            throw Shader::RuntimeError("Shader at 0x{:x} has a trap", address);
        }
        const size_t prefix_size = traps.back() / sizeof(Instruction) + 1;
        program->trap_prefix.assign(instructions.begin(), instructions.begin() + prefix_size);
        CheckTrapGuards(*program, read_constant);
    }

    const uint64_t temp_content_hash = Common::CityHash64(reinterpret_cast<const char*>(instructions.data()), instructions.size() * sizeof(Instruction)); // TEMP
    if (const char* temp_dump = std::getenv("NXEMU_AMPERE_DUMP")) { // TEMP: append programs in the bench corpus format (u32 size, code)
        static std::mutex temp_dump_mutex;
        static std::set<uint64_t> temp_dumped;
        std::scoped_lock temp_lock{temp_dump_mutex};
        if (temp_dumped.insert(temp_content_hash).second) {
            if (std::FILE* file = std::fopen(temp_dump, "ab")) {
                const uint32_t size = static_cast<uint32_t>(instructions.size() * sizeof(Instruction));
                std::fwrite(&size, sizeof(size), 1, file);
                std::fwrite(instructions.data(), 1, size, file);
                std::fclose(file);
            }
        }
    }
    if (DirectTranslationEnabled() && traps.empty() && DirectTranslationStage(stage) && DirectTranslationBisect(temp_content_hash)) {
        try {
            Shader::Ampere::CheckTranslatable(instructions, stage, header);
            std::vector<uint64_t> code = LayOutAmpereCode(header, instructions);
            program->hash = Common::CityHash64(reinterpret_cast<const char*>(code.data()),
                                               code.size() * sizeof(uint64_t)) ^
                            DIRECT_HASH_VERSION;
            program->key = Shader::Ampere::NativeProgramKey(instructions);
            program->code = std::make_shared<const std::vector<uint64_t>>(std::move(code));
            program->source_size = header_size + instructions.size() * sizeof(Instruction);
            program->ampere_code = true;
            LOG_INFO(HW_GPU, "Kept shader at 0x{:x} as Ampere code: {} bytes stage {} content {:016x}", address, program->source_size, static_cast<int>(stage), temp_content_hash); // TEMP INFO
            return program;
        } catch (const Shader::Exception& exception) {
            LOG_INFO(HW_GPU, "Shader at 0x{:x} converted to Maxwell code: {}", address, exception.what());
        }
    }

    const Shader::Ampere::LoweredProgram lowered =
        Shader::Ampere::LowerToMaxwell(instructions, {
                                                         .geometry = stage == Shader::Stage::Geometry,
                                                         .tensor = true,
                                                         .native_code_address = code_address,
                                                         .verified_traps = traps,
                                                         .tessellation_stage = TessellationStageOf(stage),
                                                     });
    if (!lowered) {
        const size_t index = lowered.error_offset / sizeof(Instruction);
        const std::array<uint32_t, 4> words =
            index < instructions.size() ? instructions[index].words : std::array<uint32_t, 4>{};
        throw Shader::RuntimeError(
            "Shader at 0x{:x} cannot be converted at 0x{:x}: {} [op {:03x}, {:08x} {:08x} {:08x} {:08x}]", address,
            lowered.error_offset, lowered.error, words[0] & 0xFFF, words[0], words[1], words[2], words[3]);
    }

    std::vector<uint64_t> code = LayOutCode(header, lowered);
    program->hash =
        Common::CityHash64(reinterpret_cast<const char*>(code.data()), code.size() * sizeof(uint64_t)) ^ HASH_VERSION;
    program->key = Shader::Ampere::NativeProgramKey(instructions);
    program->code = std::make_shared<const std::vector<uint64_t>>(std::move(code));
    program->source_size = header_size + lowered.source_size;
    if (lowered.required_texture_buffer != ~0U) {
        program->texture_bound = lowered.required_texture_buffer;
    }
    LOG_DEBUG(HW_GPU, "Converted shader at 0x{:x}: {} bytes, key {:016x}", address, program->source_size, program->key);
    return program;
}

} // namespace VideoCommon
