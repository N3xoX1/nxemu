// SPDX-License-Identifier: GPL-2.0-or-later

// Which guest programs write memory, told from their code alone: a draw whose vertex or geometry
// shader writes a buffer must not be skipped while its pipeline compiles.

#include <cstdint>
#include <cstdio>
#include <vector>

#include "nxemu-video/video_settings.h"
#include "yuzu_video_core/shader_memory_writes.h"

VideoSettings videoSettings{};

namespace {
constexpr uint64_t NOP{0x50B0000000070F00ULL};
constexpr uint64_t EXIT{0xE30000000007000FULL};
constexpr uint64_t STG{0xEED8000000000000ULL};
constexpr uint64_t ATOM{0xED00000000000000ULL};
constexpr uint64_t RED{0xEBF8000000000000ULL};
constexpr uint64_t SUST{0xEB20000000000000ULL};
constexpr uint64_t LDG{0xEED0000000000000ULL};
constexpr uint64_t STL{0xEF50000000000000ULL};
constexpr uint64_t AST{0xEFF0000000000000ULL};
constexpr uint64_t UNKNOWN{0xFFFFFFFFFFFFFFFFULL};

unsigned failures{};
void Check(const char* name, bool expected, const std::vector<uint64_t>& code, uint32_t address) {
    if (VideoCommon::WritesGuestMemory(code, address) != expected) {
        ++failures;
        std::printf("FAIL: %s\n", name);
    }
}
} // Anonymous namespace

int main() {
    // Address 0x80 holds a schedule word, as every fourth word after it
    Check("no write", false, {0, NOP, LDG, EXIT}, 0x80);
    Check("buffer store", true, {0, NOP, STG, EXIT}, 0x80);
    Check("buffer atomic", true, {0, ATOM, NOP, EXIT}, 0x80);
    Check("buffer atomic without a result", true, {0, RED, NOP, EXIT}, 0x80);
    Check("image store", true, {0, NOP, NOP, SUST}, 0x80);
    Check("store after a branch end", true, {0, EXIT, NOP, NOP, 0, STG, NOP, EXIT}, 0x80);
    Check("stage outputs and stack", false, {0, AST, STL, EXIT}, 0x80);
    Check("schedule word looking like a store", false, {STG, NOP, NOP, NOP, STG, EXIT}, 0x80);
    Check("program that starts past the schedule word", true, {STG, NOP, EXIT}, 0x88);
    Check("unknown word before a store", true, {0, UNKNOWN, STG, EXIT}, 0x80);
    Check("empty", false, {}, 0x80);
    std::printf("%u failures\n", failures);
    return failures != 0;
}
