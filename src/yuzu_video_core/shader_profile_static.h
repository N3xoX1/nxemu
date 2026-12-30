// SPDX-License-Identifier: GPL-2.0-or-later
// Every program set of a game, from its files alone, with no recorded session. Compute programs are
// there too, with the very state of their dispatches: the files hold it all.
// A set holds the shaders a draw binds together, as the files tell; programs the files store one by
// one are matched by what they pass to each other. A set gets a made-up draw state: triangles, one plain
// format per color the fragment program writes, and the vertex types the vertex program's own code
// gives away. A driver that keeps compiled shaders apart from the draw's state then has little left
// to do when the real draw comes.
#pragma once
#include "common/json.h"
#include "yuzu_video_core/shader_profile.h"
#include "yuzu_video_core/shader_profile_discovery.h"
#include <array>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace VideoCommon::ShaderProfile
{
struct StaticShader
{
    std::shared_ptr<const std::string> code;
    JsonValue environment; // as a profile holds it
};
struct StaticPipeline
{
    bool compute{}, matched{}, unlikely{}; // matched/unlikely: MatchedSet
    std::vector<std::string> programs; // keys, in stage order
    std::array<uint64_t, 6> shader_hashes{}; // graphics: by stage, as a decoded profile gives them
    std::vector<uint32_t> guest_words;       // graphics
    std::array<uint32_t, 3> workgroup_size{};
    uint32_t shared_memory_size{};
};
struct StaticPipelines
{
    std::map<std::string, StaticShader> shaders;
    std::vector<StaticPipeline> pipelines;
    size_t matched{}; // sets made up from programs stored one by one
    std::map<std::string, size_t> left_out; // reason, to how many
};
// Changes when the shaders found or the states made up for them do. A profile made from the game's
// files names the one that made it.
inline constexpr uint32_t SearchMethod = 3;
// Switch 1 vertex and fragment sets, and Switch 1 compute programs. progress is called from several
// threads; returning false stops the work, which then throws.
StaticPipelines MakeStaticPipelines(const HarvestReport & harvest, const ResourceProgress & progress = {});
// How long a recipe takes to compile, against the others: the time follows the size of the code.
uint64_t RecipeWork(const Recipe & recipe);
// Player/cache hints for StaticRecipes: skip already-compiled pipelines and prioritize shaders seen in play.
struct StaticOrderOptions
{
    std::set<std::array<uint64_t, 6>> skip_graphics;
    std::set<uint64_t> skip_compute;
    std::set<uint64_t> preferred_shaders;
};
// A program larger than this is not made ready ahead of time: it waits until the game draws it. Games
// may ship one with every option of their materials that they never draw, and a host compiler can
// spend minutes and gigabytes on it. In Super Mario Odyssey one program has 372 KiB, and the next of
// 27886 has 41 KiB.
constexpr size_t MaxPreparedProgram = 128 * 1024;
// The same pipelines ready to build, as an imported profile would give them, in priority order:
// 0) player-preferred shaders, 1) compute & explicit container groups, 2) matched likely pairs,
// 3) unlikely pairs with a player-preferred shader, 4) the other unlikely pairs; smallest work first
// within each tier. foreground_count, when set, receives how many come before the unlikely ones.
std::vector<Recipe> OrderRecipes(std::vector<FoundRecipe> found, const StaticOrderOptions & order = {}, size_t * foreground_count = nullptr);
std::vector<FoundRecipe> StaticRecipes(const StaticPipelines & found);
} // namespace VideoCommon::ShaderProfile
