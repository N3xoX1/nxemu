// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/json.h"
#include "yuzu_video_core/shader_profile.h"
#include "yuzu_video_core/shader_profile_journal.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>

namespace VideoCommon::ShaderProfile
{
// All callbacks execute on the caller's offline worker, never on a draw thread.
using Progress = std::function<bool(const char * phase, uint64_t completed, uint64_t total)>;
struct ExportOptions
{
    // previous: the installed profile, kept first in the export. Optional.
    std::filesystem::path cache, recording, game_root, output, index, previous;
    std::string base, update, label, context, revision, note;
    uint64_t title_id{};
    // The update kept inside an .nx container that the capture used; 0: the most recent one.
    uint32_t nx_update_version{};
    bool allow_partial{}, compact{}, automatic_sources{};
    bool full_game{}; // The author recorded the whole game.
    // Leave out synthetic recipes no draw confirmed (origin 1): the file then holds only what was
    // drawn, recorded or predicted and seen drawn. Players' exports do; a base pack does not.
    bool drop_unconfirmed{};
    // Search only the program contents of the title, as the search of a running game does.
    bool program_only{};
    int compression_level{19}; // Offline export only.
    Progress progress;
};
struct ExportReport
{
    uint64_t programs{}, environments{}, graphics{}, compute{}, unresolved{}, missing{};
    uint64_t reused{}, searched_resources{}, decoded_bytes{}, bytes{};
    uint64_t resolved_hle_aliases{}; // Observations recovered via a replacement-free HLE source.
    uint64_t inherited{}, versions{}; // Recipes kept from the previous profile; game versions covered.
    enum class Previous { None, Merged, Unreadable } previous{};
    uint64_t dropped_recipes{}, dropped_versions{}; // Older game versions removed to fit the limits.
    uint64_t dropped_unconfirmed{}; // Synthetic recipes no draw confirmed, left out by drop_unconfirmed.
    uint64_t dropped_unrepresentable{}; // Recipes whose guest state has no Maxwell register form, left out.
    double seconds{};
};
// Throws on cancellation/error; publication is atomic and never replaces an output.
ExportReport Export(const ExportOptions & options);
// Keeps what an import found of each version, so that exporting it later neither loses a recipe nor
// searches the game again. entries: the imported recipes of each version, by its context.
void SaveImportedRecipes(const std::filesystem::path & cache, uint64_t title, const std::filesystem::path & file,
                         std::string_view current_context, const std::vector<Recipe> & recipes,
                         const std::map<std::string, std::vector<Journal::Entry>> & entries);
// Environment ids from content only (sorted maps, no header digest), with
// shader keys renamed by `shaders`; environments of `dropped` shaders and the
// recipes using them are removed.
void CanonicalizeEnvironments(JsonValue & profile, const std::map<std::string, std::string> & shaders = {},
                              const std::set<std::string> & dropped = {});
// Puts `previous` (a DecodeCompact result) before `current` (canonical), each
// recipe keeping its game version. Returns how many previous recipes were kept.
uint64_t MergeProfiles(JsonValue previous, JsonValue & current);
struct ProfileLimits;
struct TrimReport
{
    uint64_t recipes{}, versions{};
};
// Removes programs and environments no recipe uses, then, while the profile
// exceeds `limits`, the oldest game version other than `keep` (the order in
// which versions first appear) with the recipes recorded only with it.
TrimReport TrimToLimits(JsonValue & profile, const std::string & keep, const ProfileLimits & limits);
// Removes the synthetic recipes no draw confirmed (origin 1); returns how many. TrimToLimits then
// removes the programs and environments only they used.
uint64_t DropUnconfirmed(JsonValue & profile);
// Removes the graphics recipes whose guest state NXShader cannot store as Maxwell registers;
// returns how many. Without this, one such state would make the whole file fail to write.
uint64_t DropUnrepresentable(JsonValue & profile);
// Stable ASCII, sorted-key JSON for offline diagnostic and local metadata.
std::string Canonical(const JsonValue & value);
JsonValue ParseMetadata(std::string_view bytes, size_t limit = 32 * 1024 * 1024);
void Publish(const std::filesystem::path & output, std::string_view bytes);
} // namespace VideoCommon::ShaderProfile
