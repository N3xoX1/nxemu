// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string_view>
#include <vector>
#include <cstdint>

namespace Shader::Ampere {

struct GeometryExitEnvelope {
    struct Exit {
        uint32_t offset;
        uint32_t predicate;
    };
    std::vector<Exit> exits;
    uint32_t handler{};
    bool has_returns{};
    uint32_t error_offset{};
    std::string_view error;

    explicit operator bool() const { return error.empty(); }
};

inline constexpr uint32_t GeometryExitSetupInstructions = 5;

template <typename Code>
GeometryExitEnvelope AnalyzeGeometryExit(const Code& code) {
    constexpr uint32_t ModeMask = 0xc00001ffU;
    constexpr size_t Setup = GeometryExitSetupInstructions;
    GeometryExitEnvelope result;
    const auto fail = [&](size_t index, std::string_view reason) {
        result.exits.clear();
        result.handler = 0;
        result.has_returns = false;
        result.error_offset = static_cast<uint32_t>(index * 16);
        result.error = reason;
        return result;
    };
    const auto bits = [&](size_t index, uint32_t offset, uint32_t count) {
        const auto& words = code[index].words;
        uint64_t value = words[offset / 32];
        if (offset / 32 + 1 < 4) value |= uint64_t{words[offset / 32 + 1]} << 32;
        return static_cast<uint32_t>((value >> (offset % 32)) & ((uint64_t{1} << count) - 1));
    };
    const auto is = [&](size_t index, uint32_t word0, uint32_t word1, uint32_t word2) {
        const auto& words = code[index].words;
        return words[0] == word0 && words[1] == word1 && words[2] == word2 &&
               (words[3] & ModeMask) == 0;
    };
    const auto is_exit = [&](size_t index) {
        const auto& words = code[index].words;
        return (words[0] & ~0xf000U) == 0x94d && words[1] == 0 && words[2] == 0x03800000 &&
               (words[3] & ModeMask) == 0 && bits(index, 12, 4) != 15;
    };
    const auto is_return = [&](size_t index) {
        const auto& words = code[index].words;
        const uint64_t raw = words[1] | (uint64_t{words[2] & 0x3ffff} << 32);
        const int64_t relative = static_cast<int64_t>(raw << 14) >> 14;
        return (words[0] & 0x00ffffffU) == 0x00007950 && bits(index, 24, 8) < 249 &&
               (words[2] & ~0x3ffffU) == 0x03c00000 && (words[3] & ModeMask) == 0 &&
               static_cast<int64_t>(index + 1) * 16 + relative == 0;
    };

    const size_t count = code.size();
    if (count < Setup + 4) return fail(count, "native exit envelope truncated");
    const uint32_t target = code[1].words[1];
    if (!is(0, 0x734e, 0, 0) || !is(1, 0x37802, target, 0xf00) || !is(2, 0x7210, 3, 0x07f1e0ff) ||
        !(is(3, 0x01017210, 0xff, 0x007fe4ff) || is(3, 0xff017224, 0xff, 0x000e0401)) ||
        !is(4, 0x7357, 0, 0))
        return fail(0, "native exit handler installation");
    const size_t handler = target / 16;
    if (target % 16 || handler <= Setup + 1 || handler + 3 != count)
        return fail(1, "native exit handler location");
    if (!is(handler, 0x00ff7324, 0xff, 0) || !is(handler + 1, 0x7957, 0, 0) ||
        !is(handler + 2, 0x794d, 0, 0x03800000))
        return fail(handler, "native exit handler body");
    if (!(is_exit(handler - 1) && bits(handler - 1, 12, 4) == 7) && !is_return(handler - 1))
        return fail(handler - 1, "native exit handler reached by fallthrough");

    for (size_t index = Setup; index < handler; ++index) {
        const uint32_t opcode = bits(index, 0, 12), family = opcode & 0x1ff;
        if (family == 0x14e || (family >= 0x154 && family <= 0x157))
            return fail(index, "native exit handler state access in body");
        if (opcode == 0x94d) {
            if (!is_exit(index)) return fail(index, "native body EXIT mode");
            result.exits.push_back({static_cast<uint32_t>(index * 16), bits(index, 12, 4)});
            continue;
        }
        if (is_return(index)) {
            result.has_returns = true;
            continue;
        }
        if (family < 0x140 || family >= 0x160 || opcode == 0x941 || opcode == 0x942 ||
            opcode == 0x948)
            continue;
        const auto& words = code[index].words;
        const bool noinc_call = opcode == 0x944 && (words[2] & 0x400000) != 0;
        if (opcode != 0x945 && opcode != 0x947 && !noinc_call)
            return fail(index, "native control flow in exit envelope body");
        if (opcode == 0x947 && bits(index, 32, 2) == 2)
            continue;
        const uint64_t raw = (words[1] & (opcode == 0x947 ? ~3U : ~0U)) |
                        (uint64_t{words[2] & 0x3ffff} << 32);
        const int64_t relative = opcode == 0x945 ? int64_t{static_cast<int32_t>(words[1])}
                                             : static_cast<int64_t>(raw << 14) >> 14;
        const int64_t destination = static_cast<int64_t>(index) * 16 + 16 + relative;
        if (destination % 16 || destination < static_cast<int64_t>(Setup * 16) ||
            destination >= static_cast<int64_t>(handler * 16))
            return fail(index, "native branch leaves exit envelope body");
    }

    uint32_t live_registers = 0b1011, live_predicates = 0b1;
    for (size_t index = Setup; live_registers || live_predicates; ++index) {
        const uint32_t opcode = bits(index, 0, 12), family = opcode & 0x1ff;
        const uint32_t form = (opcode >> 9) & 7, guard = bits(index, 12, 4);
        uint32_t reads = 0, read_predicates = 0, writes = 0, write_predicates = 0;
        const auto read_register = [&](uint32_t reg) { if (reg < 32) reads |= 1U << reg; };
        const auto write_register = [&](uint32_t reg) { if (reg < 32) writes |= 1U << reg; };
        const auto read_predicate = [&](uint32_t pred) { if (pred < 7) read_predicates |= 1U << pred; };
        const auto write_predicate = [&](uint32_t pred) { if (pred < 7) write_predicates |= 1U << pred; };
        const auto read_sources = [&](bool has_c) {
            read_register(bits(index, 24, 8));
            if (form == 1) read_register(bits(index, 32, 8));
            if (form == 2 || form == 3 || form == 7) read_register(bits(index, 64, 8));
            if (has_c && (form == 1 || form == 4 || form == 5 || form == 6)) read_register(bits(index, 64, 8));
        };
        read_predicate(guard & 7);
        if (is_exit(index)) {
            if (guard != 7)
                return fail(index, "native instruction before exit setup state is dead");
            // The handler finalizes the output through R0; the rest of the setup state may stay
            // live when the body ends without reading it.
            if ((live_registers & 1) || (read_predicates & live_predicates))
                return fail(index, "native exit handler reads exit setup state");
            break;
        }
        if (opcode == 0x919 || opcode == 0x920 || opcode == 0x923) {
            if (opcode != 0x919) read_register(bits(index, 24, 8));
            write_register(bits(index, 16, 8));
        } else if (opcode == 0x805 || opcode == 0xab9 || opcode == 0x945) {
        } else if ((family == 0x020 || family == 0x021 || family == 0x023) && form != 0) {
            // FMUL, FADD, FFMA.
            read_sources(family == 0x023);
            write_register(bits(index, 16, 8));
        } else if (family == 0x00b && form != 0) {
            // FSETP, as ISETP below.
            read_sources(false);
            read_predicate(bits(index, 87, 3));
            write_predicate(bits(index, 81, 3));
            write_predicate(bits(index, 84, 3));
        } else if (opcode == 0x381 || opcode == 0x981) {
            const uint32_t address = bits(index, 24, 8), size = bits(index, 73, 3);
            if (opcode == 0x381) read_predicate(7 - bits(index, 64, 3));
            if (address != 255) {
                read_register(address);
                read_register(address + 1);
            }
            const uint32_t results = size < 5 ? 1 : size == 5 ? 2 : size == 6 ? 4 : 0;
            for (uint32_t i = 0; i < results; ++i) write_register(bits(index, 16, 8) + i);
        } else if (family == 0x002 && (form == 1 || form == 4 || form == 5 || form == 6)) {
            if (form == 1) read_register(bits(index, 32, 8));
            write_register(bits(index, 16, 8));
        } else if ((family == 0x024 || family == 0x016) && form != 0) {
            read_sources(true);
            if (family == 0x024 && bits(index, 74, 1)) read_predicate(bits(index, 87, 3));
            write_register(bits(index, 16, 8));
        } else if (family == 0x105 && (form == 1 || form == 5 || form == 6)) {
            // F2I: register, constant buffer or uniform source in operand b; a is unused.
            if (form == 1) read_register(bits(index, 32, 8));
            write_register(bits(index, 16, 8));
        } else if (family == 0x011 && form != 0) {
            // LEA (.X reads the carry predicate), optional carry out.
            read_sources(true);
            if (bits(index, 74, 1)) read_predicate(bits(index, 87, 3));
            write_register(bits(index, 16, 8));
            write_predicate(bits(index, 81, 3));
        } else if (opcode == 0xb82) {
            // LDC with a register index; a 64-bit load writes a pair.
            if (bits(index, 24, 8) != 255) read_register(bits(index, 24, 8));
            write_register(bits(index, 16, 8));
            if (bits(index, 73, 3) == 5) write_register(bits(index, 16, 8) + 1);
        } else if (family == 0x012 && form != 0) {
            // LOP3.LUT with an optional predicate result.
            read_sources(true);
            write_register(bits(index, 16, 8));
            write_predicate(bits(index, 81, 3));
        } else if (opcode == 0x321) {
            // ALD: loads 1-4 components into Rd.. from the vertex in b, indexed by a unless RZ.
            read_register(bits(index, 24, 8));
            read_register(bits(index, 32, 8));
            for (uint32_t i = 0; i <= bits(index, 74, 2); ++i) write_register(bits(index, 16, 8) + i);
        } else if (opcode == 0x324 || opcode == 0x924) {
            // OUT.EMIT/CUT: reads the output handle in a (and a register stream in b), writes the
            // next handle to Rd.
            read_sources(false);
            write_register(bits(index, 16, 8));
        } else if (opcode == 0x322) {
            // AST: stores 1-4 components from operand b for the vertex in c, at the physical
            // address in a with .PHYS; writes nothing.
            const uint32_t value = bits(index, 32, 8), components = bits(index, 74, 2) + 1;
            read_register(bits(index, 24, 8));
            if (value != 255)
                for (uint32_t i = 0; i < components; ++i) read_register(value + i);
            read_register(bits(index, 64, 8));
        } else if (family == 0x00c && form != 0 && !bits(index, 72, 1)) {
            read_sources(false);
            read_predicate(bits(index, 87, 3));
            write_predicate(bits(index, 81, 3));
            write_predicate(bits(index, 84, 3));
        } else {
            return fail(index, "native instruction before exit setup state is dead");
        }
        if ((reads & live_registers) || (read_predicates & live_predicates))
            return fail(index, "native body reads exit setup state");
        if (guard == 7) {
            live_registers &= ~writes;
            live_predicates &= ~write_predicates;
        }
    }
    result.handler = target;
    return result;
}

} // namespace Shader::Ampere
