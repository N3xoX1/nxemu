/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/a64_block_log.h"

#include <fmt/format.h>

#include "dynarmic/common/x64_disassemble.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/microinstruction.h"
#include <nxemu-cpu/disasm/Arm64Instruction.h>

namespace Dynarmic::Backend::X64 {

namespace {

size_t Bytes(const u8* begin, const u8* end) {
    return begin != nullptr && end != nullptr && end > begin ? static_cast<size_t>(end - begin) : 0;
}

void AppendHost(std::string& out, const u8* begin, const u8* end) {
    if (const size_t size = Bytes(begin, end)) {
        for (const std::string& line : Common::DisassembleX64(begin, size)) {
            out += "        ";
            out += line;
            out += '\n';
        }
    }
}

void AppendGuest(std::string& out, const A64::TranslatedInstruction& instruction) {
    if (!instruction.word) {
        out += fmt::format("{:016X}  ????????  <unreadable>\n", instruction.pc);
        return;
    }
    const Arm64Instruction disassembled(instruction.pc, *instruction.word);
    std::string text = disassembled.Name();
    const std::string param = disassembled.Param();
    if (text.empty()) {
        text = "<invalid>";
    } else if (!param.empty()) {
        text += " " + param;
    }
    out += fmt::format("{:016X}  {:08X}  {:<40} ; {}\n", instruction.pc, *instruction.word, text, instruction.name ? instruction.name : "<unallocated>");
}

void AppendGuestUpTo(std::string& out, const std::vector<A64::TranslatedInstruction>& guest, size_t& next_guest, size_t last_index) {
    for (; next_guest <= last_index && next_guest < guest.size(); next_guest++) {
        AppendGuest(out, guest[next_guest]);
    }
}

}  // namespace

std::string FormatA64BlockLog(const IR::Block& block, const A64BlockLog& log) {
    const u64 start_pc = A64::LocationDescriptor{block.Location()}.PC();
    const size_t guest_count = log.guest.size();
    const bool host_per_inst = log.inst_starts.size() == block.size();

    std::string out;
    out += fmt::format("Guest: {} instructions from {:016X}\n", guest_count, start_pc);
    out += fmt::format("IR: {} after translation, {} after optimisation\n", log.ir_after_translation, block.size());
    out += fmt::format("Host: {:016X}, code {:#x} bytes, exit {:#x}, far {:#x}\n", reinterpret_cast<u64>(log.entrypoint),
                       Bytes(log.entrypoint, log.exit_begin), Bytes(log.exit_begin, log.exit_end), Bytes(log.far_begin, log.far_end));
    out += "------ code ------\n";

    size_t next_guest = 0;
    size_t i = 0;
    // The optimisation passes keep IR order, so guest indices never go backwards in this loop.
    for (const IR::Inst& inst : block) {
        if (inst.GetGuestIndex() != IR::Inst::no_guest_index) {
            AppendGuestUpTo(out, log.guest, next_guest, inst.GetGuestIndex());
        }
        out += "    ";
        out += IR::DumpInst(inst);
        out += '\n';
        if (host_per_inst) {
            AppendHost(out, log.inst_starts[i], i + 1 < log.inst_starts.size() ? log.inst_starts[i + 1] : log.exit_begin);
        }
        i++;
    }
    AppendGuestUpTo(out, log.guest, next_guest, guest_count);
    if (!host_per_inst) {
        out += "------ host code ------\n";
        AppendHost(out, log.entrypoint, log.exit_begin);
    }

    out += fmt::format("------ exit: {} ------\n", IR::DumpTerminal(block));
    AppendHost(out, log.exit_begin, log.exit_end);
    if (Bytes(log.far_begin, log.far_end) != 0) {
        out += "------ far code ------\n";
        AppendHost(out, log.far_begin, log.far_end);
    }
    return out;
}

}  // namespace Dynarmic::Backend::X64
