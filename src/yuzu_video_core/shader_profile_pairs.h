// SPDX-License-Identifier: GPL-2.0-or-later
// Which vertex and fragment programs a game draws together, when its files store them one by one: a
// driver compiles the two at once, so only the very pair a draw binds helps it.
#pragma once
#include <cstdint>
#include "yuzu_video_core/shader_profile_discovery.h"
#include <bitset>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace VideoCommon::ShaderProfile
{
// What a vertex program writes for a fragment program, or what a fragment program reads.
struct ProgramInterface
{
    bool vertex{};
    std::bitset<128> vectors; // components, four a vector
    // Unreal Engine: the names of the vectors (hashed) with their places, sorted.
    std::vector<std::pair<uint64_t, uint32_t>> names;
    // Whether this fragment program reads only what `from` writes.
    bool Reads(const ProgramInterface & from) const;
    bool operator==(const ProgramInterface &) const = default;
};
// Empty for the programs that have no such partner. `names`: Harvest::Program::names.
std::optional<ProgramInterface> ReadInterface(uint8_t platform, uint8_t stage, std::string_view code, std::string_view names = {});

struct PairProgram
{
    std::string_view key;
    const ProgramInterface * io;
    std::string_view name{}; // of the shader, when the files give one
    uint64_t copies{1};           // HarvestedProgram::copies
};
enum class PairOrder
{
    Stored, // the order of a file: games write what they draw together close
    None,
};
// Gives up to four vertex programs for each fragment program, the best (rank 0) first: the closest
// name, then what writes the least nobody reads. A doubled distance counts as one component, twice as
// many copies as half of one less. Tuned on 4,000 pairs 22 games really drew.
void PairPrograms(const std::vector<PairProgram> & programs, PairOrder order,
                  const std::function<void(std::string_view fragment, std::string_view vertex, size_t rank)> & pair);

// The name of a shader in the name of its file: the same for the programs of one shader.
std::string ShaderName(std::string_view file);

struct MatchedSet
{
    std::vector<std::string> programs; // keys, in stage order
    bool unlikely{}; // drawn less often than the others
};
// Sets for the programs stored one by one: a fragment program gets the vertex programs PairPrograms
// gave it, or else those that suit it best. A vertex program left gets a fragment program it
// suits, or none. So the work follows the number of programs, not of the sets they could form, which
// are all given only when a game has few.
// `step` is called often, from several threads; it throws to stop.
std::vector<MatchedSet> MatchedSets(const HarvestReport & harvest, const std::function<void()> & step = {});
} // namespace VideoCommon::ShaderProfile
