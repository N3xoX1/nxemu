// SPDX-License-Identifier: GPL-2.0-or-later

// Guest shader analysis must stop on its own, whatever the program holds:
// - brx: an indirect branch table is searched by walking back from the BRX to the program's
//   start. A program whose first location is 8 (at address 0) must not step back past it: the
//   location would wrap to the top of the address space and the walk would read on for 2^29 words.
// - cfg: control flow analysis follows a program until every path ends. A program with no
//   reachable end, followed by memory that decodes (NOPs, or any other valid word), must be refused
//   within the 1 MiB window the shader cache searches for a program's end.
// - inline: calls are inlined at each call site. Functions that each call the next one twice make a
//   tree that doubles with every level; such a program must be refused before it is built.
// An optional argument runs only the section of that name.

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/maxwell/control_flow.h"
#include "yuzu_shader_recompiler/frontend/maxwell/decode.h"
#include "yuzu_shader_recompiler/frontend/maxwell/indirect_branch_table_track.h"
#include "yuzu_shader_recompiler/frontend/maxwell/location.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate_program.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/object_pool.h"

VideoSettings videoSettings{};

namespace {
using Shader::Maxwell::Location;
using Shader::Maxwell::Opcode;

unsigned failures{};
void Check(bool ok, const std::string& label) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", label.c_str());
    }
}

// The fixed bits of an opcode, as maxwell.inc writes them (top 16 bits, '-' is free).
constexpr u64 Bits(std::string_view text) {
    u64 value{};
    u64 bit{u64{1} << 63};
    for (const char c : text) {
        if (c == ' ') {
            continue;
        }
        if (c == '1') {
            value |= bit;
        }
        bit >>= 1;
    }
    return value;
}

constexpr u64 PT{u64{7} << 16}; // always true predicate
constexpr u64 FLOW_T{0xF};      // flow test: always

constexpr u64 Nop() {
    return Bits("0101 0000 1011 0---") | PT;
}
constexpr u64 Exit() {
    return Bits("1110 0011 0000 ----") | PT | FLOW_T;
}
constexpr u64 Ret() {
    return Bits("1110 0011 0010 ----") | PT | FLOW_T;
}
constexpr u64 Brx(u64 reg) {
    return Bits("1110 0010 0101 ----") | PT | (reg << 8) | FLOW_T;
}
// LDC.32 dest = c[index][src + offset]
constexpr u64 Ldc(u64 dest, u64 src, u64 index, u64 offset) {
    return Bits("1110 1111 1001 0---") | PT | dest | (src << 8) | (offset << 20) | (index << 36) |
           (u64{4} << 48);
}
constexpr u64 ShlImm(u64 dest, u64 src, u64 shift) {
    return Bits("0011 100- 0100 1---") | PT | dest | (src << 8) | (shift << 20);
}
constexpr u64 ImnmxImm(u64 dest, u64 src, u64 limit) {
    return Bits("0011 100- 0010 0---") | PT | dest | (src << 8) | (limit << 20);
}
// CAL to the instruction at `target`, from the one at `pc`.
u64 Cal(Location pc, Location target) {
    const s64 offset{static_cast<s64>(target.Offset()) - static_cast<s64>(pc.Offset()) - 8};
    return Bits("1110 0010 0110 ----") | ((static_cast<u64>(offset) & 0xFFFFFF) << 20);
}

struct TooManyReads : std::runtime_error {
    TooManyReads() : std::runtime_error{"read more words than the cap"} {}
};

// A compute program at `start`. Words past the program read as `filler`; more reads than
// `max_reads` throw TooManyReads (an analysis that doesn't stop).
class ProgramEnvironment final : public Shader::Environment {
public:
    ProgramEnvironment(u32 start, const std::vector<u64>& program, u64 filler_, size_t max_reads_)
        : filler{filler_}, max_reads{max_reads_} {
        stage = Shader::Stage::Compute;
        start_address = start;
        Location pc{start};
        for (const u64 word : program) {
            words.emplace(pc.Offset(), word);
            ++pc;
        }
    }
    u64 ReadInstruction(u32 address) override {
        if (++reads > max_reads) {
            throw TooManyReads{};
        }
        lowest = std::min(lowest, address);
        const auto it{words.find(address)};
        return it != words.end() ? it->second : filler;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

    size_t reads{};
    u32 lowest{~0U};

private:
    std::map<u32, u64> words;
    u64 filler{};
    size_t max_reads{};
};

enum class Outcome { Built, Refused, Runaway, OtherError };

const char* Name(Outcome outcome) {
    switch (outcome) {
    case Outcome::Built:
        return "built";
    case Outcome::Refused:
        return "refused";
    case Outcome::Runaway:
        return "runaway";
    default:
        return "other error";
    }
}

Outcome AnalyzeOnly(ProgramEnvironment& env, std::string* message = nullptr) {
    try {
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_blocks;
        Shader::Maxwell::Flow::CFG cfg{env, flow_blocks, env.StartAddress()};
        return Outcome::Built;
    } catch (const TooManyReads&) {
        return Outcome::Runaway;
    } catch (const Shader::Exception& e) {
        if (message) {
            *message = e.what();
        }
        return Outcome::Refused;
    } catch (const std::exception& e) {
        if (message) {
            *message = e.what();
        }
        return Outcome::OtherError;
    }
}

void BranchTable() {
    // An untrackable BRX in a program at address 0 (first location 8) and in programs above it.
    for (const u32 start : {0U, 8U, 0x20U, 0x100U}) {
        ProgramEnvironment env{start, {Nop(), Nop(), Brx(1)}, 0, 4096};
        std::string message;
        const Outcome outcome{AnalyzeOnly(env, &message)};
        Check(outcome == Outcome::Refused,
              "untrackable BRX at start " + std::to_string(start) + ": " + Name(outcome) + " " +
                  message);
        Check(env.lowest >= Location{start}.Offset(),
              "untrackable BRX at start " + std::to_string(start) + " read below the program at " +
                  std::to_string(env.lowest));
    }
    // The table load is the program's first instruction: the shift is searched from there.
    {
        ProgramEnvironment env{0, {Ldc(1, 2, 1, 0x20), Brx(1)}, 0, 4096};
        const std::optional table{Shader::Maxwell::TrackIndirectBranchTable(
            env, Location{0} + 1, Location{0})};
        Check(!table.has_value(), "LDC at the first location: no table");
        Check(env.reads <= 4, "LDC at the first location: " + std::to_string(env.reads) +
                                  " reads, at most 4 expected");
    }
    // A full pattern whose bound is the first instruction is still tracked.
    {
        ProgramEnvironment env{0, {ImnmxImm(3, 4, 5), ShlImm(2, 3, 2), Ldc(1, 2, 1, 0x20), Brx(1)},
                               0, 4096};
        const std::optional table{Shader::Maxwell::TrackIndirectBranchTable(
            env, Location{0} + 3, Location{0})};
        Check(table.has_value() && table->cbuf_index == 1 && table->cbuf_offset == 0x20 &&
                  table->num_entries == 6,
              "full pattern at address 0 is tracked");
    }
}

void ControlFlow() {
    std::printf("cfg: Decode(0) %s\n", [] {
        try {
            (void)Shader::Maxwell::Decode(0);
            return "decodes";
        } catch (const Shader::Exception&) {
            return "throws";
        }
    }());
    // A program that ends is unchanged.
    {
        ProgramEnvironment env{0, {Nop(), Nop(), Exit()}, 0, 1U << 20};
        const Outcome outcome{AnalyzeOnly(env)};
        Check(outcome == Outcome::Built, std::string{"program with EXIT: "} + Name(outcome));
    }
    // No end: followed by zeros, then by NOPs. 4M reads is far past the 1 MiB window (131072 words).
    for (const auto& [name, filler] : {std::pair{"zeros", u64{0}}, std::pair{"NOPs", Nop()}}) {
        ProgramEnvironment env{0, {Nop(), Nop(), Nop()}, filler, 4U << 20};
        std::string message;
        const auto begin{std::chrono::steady_clock::now()};
        const Outcome outcome{AnalyzeOnly(env, &message)};
        const double ms{std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                  begin)
                            .count()};
        std::printf("cfg: no end, then %s: %s after %zu reads, %.0f ms %s\n", name, Name(outcome),
                    env.reads, ms, message.c_str());
        Check(outcome == Outcome::Refused,
              std::string{"no end, then "} + name + ": " + Name(outcome));
        Check(env.reads <= 131072 + 16, std::string{"no end, then "} + name + ": " +
                                            std::to_string(env.reads) + " reads");
    }
    // A program that is longer than 1 MiB never comes from guest memory (TryFindSize stops there),
    // but one just under it is still analyzed.
    {
        std::vector<u64> program(98'000, Nop());
        program.push_back(Exit());
        ProgramEnvironment env{0, program, 0, 1U << 20};
        const Outcome outcome{AnalyzeOnly(env)};
        Check(outcome == Outcome::Built,
              std::string{"98k instructions then EXIT: "} + Name(outcome));
    }
}

// main calls f1 twice; f(i) calls f(i+1) twice; f(depth) returns. Inlined, that is 2^depth copies.
std::vector<u64> CallTree(int depth) {
    std::vector<u64> words;
    const auto at{[](size_t index) { return Location{0} + static_cast<int>(index); }};
    const auto function_start{[](int f) { return static_cast<size_t>(3 * f); }};
    for (int f = 0; f < depth; ++f) {
        const size_t base{function_start(f)};
        const Location callee{at(function_start(f + 1))};
        words.push_back(Cal(at(base), callee));
        words.push_back(Cal(at(base + 1), callee));
        words.push_back(f == 0 ? Exit() : Ret());
    }
    words.push_back(Ret());
    return words;
}

Outcome Translate(ProgramEnvironment& env, double& ms, std::string& message) {
    const auto begin{std::chrono::steady_clock::now()};
    Outcome outcome{};
    try {
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_blocks;
        Shader::ObjectPool<Shader::IR::Inst> insts;
        Shader::ObjectPool<Shader::IR::Block> blocks;
        Shader::Maxwell::Flow::CFG cfg{env, flow_blocks, env.StartAddress()};
        Shader::HostTranslateInfo host{};
        host.support_float64 = true;
        host.support_int64 = true;
        [[maybe_unused]] const Shader::IR::Program program{
            Shader::Maxwell::TranslateProgram(insts, blocks, env, cfg, host)};
        outcome = Outcome::Built;
    } catch (const Shader::Exception& e) {
        message = e.what();
        outcome = Outcome::Refused;
    } catch (const std::exception& e) {
        message = e.what();
        outcome = Outcome::OtherError;
    }
    ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
    return outcome;
}

void Inlining() {
    // Small trees are built as before.
    for (const int depth : {1, 4, 8}) {
        ProgramEnvironment env{0, CallTree(depth), 0, 1U << 20};
        double ms{};
        std::string message;
        const Outcome outcome{Translate(env, ms, message)};
        std::printf("inline: depth %d (%d copies): %s, %.1f ms %s\n", depth, 1 << depth,
                    Name(outcome), ms, message.c_str());
        Check(outcome == Outcome::Built, "call tree depth " + std::to_string(depth) + ": " +
                                             Name(outcome) + " " + message);
    }
    // 2^16 copies of one block each: refused quickly instead of built for seconds.
    {
        ProgramEnvironment env{0, CallTree(16), 0, 1U << 20};
        double ms{};
        std::string message;
        const Outcome outcome{Translate(env, ms, message)};
        std::printf("inline: depth 16 (65536 copies): %s, %.1f ms %s\n", Name(outcome), ms,
                    message.c_str());
        Check(outcome == Outcome::Refused, std::string{"call tree depth 16: "} + Name(outcome));
        Check(ms < 1000.0, "call tree depth 16 took " + std::to_string(ms) + " ms");
    }
}
} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const auto run{[&](const char* name, void (*section)()) {
        if (argc < 2 || std::strcmp(argv[1], name) == 0) {
            try {
                section();
            } catch (const std::exception& e) {
                Check(false, std::string{name} + " threw: " + e.what());
            }
        }
    }};
    run("brx", BranchTable);
    run("cfg", ControlFlow);
    run("inline", Inlining);
    if (failures != 0) {
        std::printf("shader analysis bounds: %u failures\n", failures);
        return 1;
    }
    std::printf("shader analysis bounds: all checks passed\n");
    return 0;
}
