// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Instruction semantics adapted from Mesa mme_tu104_sim.c and mme_tu104.c:
// Copyright © 2022 Collabora Ltd. SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstddef>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>


namespace Tegra {

// TU104/GA10x MME has two ALUs and two outputs per 96-bit instruction.
class TuringMacroInterpreter {
public:
    using Word = std::uint32_t;
    struct Result {
        bool success;
        Word pc;
        std::size_t consumed;
        std::string_view error;
    };

    // Source operand numbers: 0-23 registers, 24 zero, 25 the lane's immediate, 26 the other
    // lane's, 27 both as 32 bits, 28 and 29 the loads. 30 and 31 are not valid.
    static constexpr Word ZERO = 24, IMM_OWN = 25, IMM_OTHER = 26, IMM_32 = 27, LOAD0 = 28;
    // Operands an instruction may read without a check: the constant sources and the loads
    static constexpr Word ALWAYS_READABLE = 0x3f000000;

    // One instruction's fields, decoded once and reused until its words are uploaded again
    // (macro code runs thousands of times a frame; decoding it every time was most of the
    // interpreter). Small, so the instructions a macro runs share few cache lines.
    struct Decoded {
        std::array<std::uint16_t, 2> imm;
        // Sources index the operand file of Execute, where 25 is the first lane's immediate and
        // 26 the second's: the second lane's own and other immediates are swapped here.
        std::array<std::uint8_t, 2> op, dst, src_a, src_b, out_method, out_emit;
        std::uint8_t pred_reg, pred_mode;
        // Lane/output enable masks when the predicate register is non-zero / zero.
        std::uint8_t mask_true, mask_false;
        // By lane: it only clears the carry (adds zero to zero into the zero register)
        std::uint8_t clears_carry;
        // By lane: a destination or output selector that is not valid
        std::uint8_t invalid_dst, invalid_out;
        bool end;
        bool valid;
        std::array<bool, 2> load;
    };

    static Decoded Decode(const std::array<Word, 3>& bits) {
        const auto field = [&](Word low, Word count) {
            std::uint64_t value = bits[low / 32];
            if (low / 32 < 2) value |= std::uint64_t{bits[low / 32 + 1]} << 32;
            return Word((value >> (low % 32)) & ((std::uint64_t{1} << count) - 1));
        };
        const auto pair16 = [&](Word low0, Word low1, Word count) {
            return std::array<std::uint16_t, 2>{std::uint16_t(field(low0, count)), std::uint16_t(field(low1, count))};
        };
        const auto pair8 = [&](Word low0, Word low1, Word count) {
            return std::array<std::uint8_t, 2>{std::uint8_t(field(low0, count)), std::uint8_t(field(low1, count))};
        };
        Decoded d{};
        d.valid = true;
        d.imm = pair16(30, 66, 16);
        d.op = pair8(10, 46, 5);
        d.dst = pair8(15, 51, 5);
        d.src_a = pair8(20, 56, 5);
        d.src_b = pair8(25, 61, 5);
        d.out_method = pair8(82, 89, 3);
        d.out_emit = pair8(85, 92, 4);
        d.pred_reg = std::uint8_t(field(5, 5));
        d.pred_mode = std::uint8_t(field(1, 4));
        d.end = field(0, 1) != 0;
        constexpr std::array<std::string_view, 16> predicates{
            "UUUU", "TTTT", "FFFF", "TTUU", "FFUU", "TFUU", "TUUU", "FUUU",
            "UUTT", "UUTF", "UUTU", "UUFT", "UUFF", "UUFU", "UUUT", "UUUF"};
        d.mask_true = d.mask_false = 15;
        if (d.pred_mode) {
            d.mask_true = d.mask_false = 0;
            for (Word i = 0; i < 4; ++i) {
                if (predicates[d.pred_mode][i] != 'T') d.mask_true |= 1U << i;
                if (predicates[d.pred_mode][i] != 'F') d.mask_false |= 1U << i;
            }
        }
        for (Word i = 0; i < 2; ++i) {
            const Word reg = 28 + i, out = 3 + i;
            d.load[i] = d.pred_reg == reg || d.src_a[0] == reg || d.src_a[1] == reg ||
                        d.src_b[0] == reg || d.src_b[1] == reg || d.out_method[0] == out ||
                        d.out_method[1] == out || d.out_emit[0] == out || d.out_emit[1] == out;
        }
        for (Word lane = 0; lane < 2; ++lane) {
            if (d.op[lane] == 0 && d.src_a[lane] == ZERO && d.src_b[lane] == ZERO && d.dst[lane] == ZERO) {
                d.clears_carry |= 1U << lane;
            }
            if (d.dst[lane] > ZERO) d.invalid_dst |= 1U << lane;
            if (d.out_method[lane] == 7 || d.out_emit[lane] == 7 || d.out_emit[lane] > 10) {
                d.invalid_out |= 1U << lane;
            }
            const auto own = [&](std::uint8_t source) -> std::uint8_t {
                if (lane == 0) return source;
                return source == IMM_OWN ? IMM_OTHER : source == IMM_OTHER ? IMM_OWN : source;
            };
            d.src_a[lane] = own(d.src_a[lane]);
            d.src_b[lane] = own(d.src_b[lane]);
        }
        return d;
    }

    template <typename Read, typename Emit>
    // `parameters` is the load FIFO; `emit` may append to it (MME_DMA_READ_FIFOED).
    Result Execute(std::span<const Word> code, Word start,
                   std::vector<Word>& parameters, Read read, Emit emit) {
        // Registers, then the other sources of an operand (see ZERO and the ones after it)
        std::array<Word, 32> operands{};
        Word initialized{}, carry{}, method{}, increment{};
        Word pc = start, loop_count{}, loop_start{}, loop_end{};
        std::size_t consumed{};
        bool end_next{};
        const auto fail = [&](std::string_view message) { return Result{false, pc, consumed, message}; };
        // Only an operand that is not readable can fail to read, the first one read reports it
        const auto bad_operand = [&](Word bits) {
            const Word source = Word(std::countr_zero(bits));
            return fail(source < ZERO ? "uninitialized register read" : "invalid source register");
        };
        if (decoded.size() < code.size() / 3) decoded.resize(code.size() / 3);
        for (Word steps = 0; steps < step_limit; ++steps) {
            if (static_cast<std::size_t>(pc) * 3 + 2 >= code.size()) {
                return fail("instruction outside uploaded RAM");
            }
            Decoded& d = decoded[pc];
            if (!d.valid) d = Decode({code[pc * 3 + 2], code[pc * 3 + 1], code[pc * 3]});
            std::array<Word, 2> load{}, alu{};
            for (Word i = 0; i < 2; ++i) {
                if (d.load[i]) {
                    if (consumed >= parameters.size()) return fail("parameter FIFO underflow");
                    load[i] = parameters[consumed++];
                }
            }
            operands[IMM_OWN] = Word(std::int32_t(std::int16_t(d.imm[0])));
            operands[IMM_OTHER] = Word(std::int32_t(std::int16_t(d.imm[1])));
            operands[IMM_32] = (Word{d.imm[0]} << 16) | d.imm[1];
            operands[LOAD0] = load[0];
            operands[LOAD0 + 1] = load[1];
            // Both ALUs read their operands before either destination is committed. Carry
            // chaining remains explicit between the lanes.
            const Word readable = initialized | ALWAYS_READABLE;
            if (d.pred_mode && !(readable & (1U << d.pred_reg))) [[unlikely]] {
                return bad_operand(1U << d.pred_reg);
            }
            const Word mask = d.pred_mode ? (operands[d.pred_reg] ? d.mask_true : d.mask_false) : 15;
            std::array<Word, 2> xs{}, ys{};
            for (Word lane = 0; lane < 2; ++lane) {
                if (!(mask & (1U << lane))) continue;
                const Word a = 1U << d.src_a[lane], b = 1U << d.src_b[lane];
                if ((a | b) & ~readable) [[unlikely]] return bad_operand(a & ~readable ? a : b);
                xs[lane] = operands[d.src_a[lane]];
                ys[lane] = operands[d.src_b[lane]];
            }
            Word next_pc = pc + 1;
            bool branch_cancels_end{}, stopped{};
            for (Word lane = 0; lane < 2; ++lane) {
                if (!(mask & (1U << lane))) continue;
                if (d.clears_carry & (1U << lane)) {
                    carry = 0;
                    continue;
                }
                const Word x = xs[lane], y = ys[lane];
                const Word imm = d.imm[lane];
                Word value{};
                const auto condition = [&](Word comparison) {
                    switch (comparison) {
                    case 17: case 25: return std::int32_t(x) < std::int32_t(y);
                    case 18: case 26: return x < y;
                    case 19: case 27: return std::int32_t(x) <= std::int32_t(y);
                    case 20: case 28: return x <= y;
                    default: return x == y;
                    }
                };
                switch (d.op[lane]) {
                case 0: value = x + y; carry = value < x; break;
                case 1: value = x + y + carry; break;
                case 2: value = x - y; carry = value > x; break;
                case 3: value = x - y - carry; break;
                case 4: case 6: {
                    const std::uint64_t a = d.op[lane] == 4 ? std::uint64_t(std::int64_t(std::int32_t(x))) : x;
                    const std::uint64_t b = d.op[lane] == 4 ? std::uint64_t(std::int64_t(std::int32_t(y))) : y;
                    const auto product = a * b;
                    value = Word(product); carry = Word(product >> 32); break;
                }
                case 5: value = carry; break;
                case 7:
                    // EXTENDED: x = 0x1000 is the load barrier (Mesa mme_tu104_load_barrier),
                    // nothing to do in a sequential interpreter.
                    if (x != 0x1000) return fail("unsupported extended operation");
                    break;
                case 8: value = Word(std::countl_zero(x)); break;
                case 9: value = x << (y & 31); break;
                case 10: value = x >> (y & 31); break;
                case 11: value = Word(std::int32_t(x) >> (y & 31)); break;
                case 12: value = x & y; break;
                case 13: value = ~(x & y); break;
                case 14: value = x | y; break;
                case 15: value = x ^ y; break;
                case 16: {
                    const Word dest = (imm >> 10) & 63, count = (imm >> 5) & 31;
                    const Word source = imm & 31;
                    if (dest >= 32) return fail("invalid merge destination");
                    const Word bits_mask = (1U << count) - 1;
                    value = (x & ~(bits_mask << dest)) | (((y >> source) & bits_mask) << dest);
                    break;
                }
                case 17: case 18: case 19: case 20: case 21:
                    value = condition(d.op[lane]) ? ~0U : 0; break;
                case 22: value = read((x + y) & 0xffff); break;
                case 23:
                    if (loop_count || imm < 2) return fail("invalid loop");
                    // The native SDK emits zero-count loops around FIFO reads.
                    // Unlike Mesa's test simulator, these must skip the body.
                    if (x == 0) { next_pc = pc + imm; break; }
                    loop_count = x - 1; loop_start = pc; loop_end = pc + imm - 1;
                    break;
                case 24: next_pc = pc + (imm & 0x7fff); break;
                case 25: case 26: case 27: case 28: case 29:
                    if (condition(d.op[lane]) == bool(imm & 0x8000)) {
                        const auto offset = std::int32_t(imm << 19) >> 19;
                        if (offset == -4096) stopped = true;
                        else {
                            next_pc = Word(std::int32_t(pc) + offset);
                            // Native back edges use bit 14 to suppress the
                            // fallthrough termination when the branch is taken.
                            branch_cancels_end = (imm & 0x4000) != 0;
                        }
                    }
                    break;
                case 30:
                    if (x >= active_dram->size()) return fail("data RAM read out of bounds");
                    value = (*active_dram)[x];
                    break;
                case 31:
                    if (x >= active_dram->size()) return fail("data RAM write out of bounds");
                    (*active_dram)[x] = y;
                    break;
                }
                alu[lane] = value;
                if (d.dst[lane] < ZERO) { operands[d.dst[lane]] = value; initialized |= 1U << d.dst[lane]; }
                else if (d.invalid_dst & (1U << lane)) return fail("invalid destination register");
            }
            const auto output = [&](Word selector) -> Word {
                switch (selector) {
                case 1: return alu[0]; case 2: return alu[1];
                case 3: return load[0]; case 4: return load[1];
                case 5: return d.imm[0]; case 6: return d.imm[1];
                case 8: return d.imm[0] >> 12; case 9: return d.imm[1] >> 12;
                default: return (Word{d.imm[0]} << 16) | d.imm[1];
                }
            };
            for (Word lane = 0; lane < 2; ++lane) {
                if (!(mask & (4U << lane))) continue;
                if (d.invalid_out & (1U << lane)) return fail("invalid output selector");
                if (d.out_method[lane]) {
                    const Word address = output(d.out_method[lane]);
                    method = address & 0xfff; increment = (address >> 12) & 15;
                }
                if (d.out_emit[lane]) {
                    if (!emit(method, output(d.out_emit[lane]))) return fail("unsupported emitted method");
                    method += increment;
                }
            }
            if (end_next || stopped) return {true, pc, consumed, {}};
            end_next = d.end && !branch_cancels_end;
            if (loop_count && pc == loop_end) { --loop_count; next_pc = loop_start + 1; }
            pc = next_pc;
        }
        return fail("instruction limit exceeded");
    }

    /// Decodes the instruction again when it next runs: its words were uploaded
    void Invalidate(std::size_t instruction) {
        if (instruction < decoded.size()) {
            decoded[instruction].valid = false;
        }
    }

    /// Instructions a call may run before it fails.
    Word step_limit{1000000};
    using DataRam = std::array<Word, 0xc00>;
    // Macro code is shared by the channels of a process, but each channel keeps its own data RAM:
    // the caller sets its channel's before Execute.
    DataRam* active_dram{};
    // Decoded instructions by PC, for the code of the engine owning the interpreter
    std::vector<Decoded> decoded;
};

/// The macros uploaded to one engine class
class TuringMacroEngine {
public:
    void SetCodePointer(std::uint32_t instruction) {
        write_offset = std::size_t{instruction} * 3;
    }

    void AddCode(std::uint32_t word) {
        if (write_offset < code.size()) {
            interpreter.Invalidate(write_offset / 3);
            code[write_offset++] = word;
        }
    }

    void BindMacro(std::uint32_t index, std::uint32_t start) {
        if (index < positions.size()) {
            positions[index] = start;
        }
    }

    /// Uploaded code from instruction `start`, three words an instruction
    [[nodiscard]] std::span<const std::uint32_t> CodeFrom(std::uint32_t start) const {
        const std::size_t offset = std::min<std::size_t>(std::size_t{start} * 3, code.size());
        return std::span<const std::uint32_t>(code).subspan(offset);
    }

    [[nodiscard]] std::uint32_t StartOf(std::uint32_t macro) const {
        return positions[macro % positions.size()];
    }

    /// `emit` writes a method and returns false when the macro may not write it.
    template <typename Read, typename Emit>
    TuringMacroInterpreter::Result Execute(TuringMacroInterpreter::DataRam& data_ram, std::uint32_t start,
                                           std::vector<std::uint32_t>& parameters, Read read, Emit emit) {
        interpreter.active_dram = &data_ram;
        return interpreter.Execute(code, start, parameters, read, emit);
    }

private:
    std::array<std::uint32_t, 0x8000> code{};
    std::size_t write_offset{};
    std::array<std::uint32_t, 0x80> positions{};
    TuringMacroInterpreter interpreter;
};

} // namespace Tegra
