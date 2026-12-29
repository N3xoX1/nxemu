// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "yuzu_video_core/shader_profile.h"
#include "yuzu_video_core/shader_profile_limits.h"
#include <cstdio>
#include <functional>
#include <span>
class JsonValue;
namespace VideoCommon::ShaderProfile
{
// Locators per program: one per game version that contains it, tried in order.
inline constexpr size_t MaxProgramLocators = 8;
// What one profile may hold. Export drops the oldest game versions to fit.
struct ProfileLimits
{
    // A TotK capture of 20k recipes holds 6k programs; a full game can pass 65536.
    size_t recipes = MaxRecipes, unresolved = 65536, programs = 262144, environments = 262144, map_entries = 8000000;
    uint64_t code_bytes = uint64_t{2} << 30; // the largest games pass 512 MiB
};
// The NXShader payload (docs/nxshader-format.md): tagged sections of bounded
// little-endian tables, in the NXSHADR1 container. Resources name NCAs and count
// from their start, so a profile works with an NSP or an XCI of the same game
// version. Programs are named by the SHA-256 of their bytes, guest state by
// Maxwell registers and texture descriptor fields: nothing of one emulator.
ProfileInspection InspectCompact(std::string_view payload, uint64_t title_id);
std::string PackCompact(const JsonValue & profile, int compression_level = 19);
// The inverse of PackCompact on a checked payload, for merging profiles. Program
// keys are ProgramKey(code) since no instruction bytes are available.
JsonValue DecodeCompact(std::string_view payload, uint64_t title_id);
// The identity NXShader stores for program bytes: the first 8 bytes of their
// SHA-256. Enough to tell apart the programs of a game and to check the bytes read.
inline constexpr size_t ProgramIdentityBytes = 8;
std::string ProgramIdentity(std::string_view code);
// The model key DecodeCompact gives these bytes: that identity in hex, then zeros.
std::string ProgramKey(std::string_view code);
// The shader hash a decoded model gives a program key.
uint64_t ProgramKeyHash(std::string_view key);
// The hash the shader cache names a program by.
uint64_t ProgramHash(std::string_view code);
// An environment of a profile model with its program, as the shader cache stores it.
SharedShaderBytes EnvironmentBytes(const JsonValue & environment, std::shared_ptr<const std::string> program);
std::vector<Recipe> ReadCompact(std::string_view payload, const std::filesystem::path & root,
                                uint64_t title_id, size_t * unresolved_count, Timing::Metrics * timings,
                                const ResourceProgress & progress = {}, ImportReport* report = nullptr, std::string_view target_context = {}, const std::set<std::string>* existing_recipes = nullptr,
                         const ProgramMap* existing_programs = nullptr, bool allow_cross_version = false, const MissingProgramResolver& find_missing = {}, bool retain_guest_registers = false,
                         bool leave_searched = false);
// The files of the game ReadSearched reads: contents already open, and those of the containers in
// root when it is set. search gives the programs of a few game files, by ProgramIdentity: for those
// in archives a place in a content cannot name.
struct GameContents
{
    struct Open
    {
        uint64_t size{};
        std::function<void(uint64_t offset, std::span<char>)> read; // from any thread
    };
    std::vector<Open> open;
    std::filesystem::path root;
    std::function<ProgramMap(const std::set<std::string> & files, const ResourceProgress &)> search;
};
// The result of a search of the whole game, when the file holds one for this version made by this
// search method or a newer one: what MakeStaticPipelines would find, without the search. Another
// dump of the version (cartridge, eShop) has another context: its version numbers then name it.
// Empty otherwise, and when any of its programs is not where the file says.
std::vector<FoundRecipe> ReadSearched(std::string_view payload, const GameContents & game, uint64_t title_id,
                                      const GameVersion & version, uint32_t method, const ResourceProgress & progress = {});
// Whether ReadSearched may give something: reads no game file.
bool HoldsSearch(std::string_view payload, uint64_t title_id, const GameVersion & version, uint32_t method);
} // namespace VideoCommon::ShaderProfile
