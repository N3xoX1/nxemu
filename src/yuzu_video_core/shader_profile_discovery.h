// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "nxemu-module-spec/base.h"
#include "yuzu_video_core/shader_profile_export.h"
#include "yuzu_video_core/shader_profile_identity.h"
#include "yuzu_video_core/shader_profile.h"
#include "yuzu_video_core/shader_profile_compact.h"
#include <map>
#include <functional>
#include <set>

namespace VideoCommon::ShaderProfile
{
// Offline only: select the local base/update whose program headers match the
// recorded context. Never guess from a display version or the newest filename.
void ResolveRecordedSources(ExportOptions & options);
// The context of the base and update the options name; empty when either is not a game of that title.
std::string SourceContext(const ExportOptions & options);
// Searches shader archives in the active game and update for unresolved program identities.
ProgramMap FindActiveRomfsPrograms(ISystemloader& loader, uint64_t title_id,
                                   const std::set<std::string>& missing,
                                   const ResourceProgress& progress);
// Offline plaintext-container backend. Virtual BKTR ranges are resolved to
// verified physical spans; GPU addresses are never used as file offsets.
// Programs whose "references" the caller filled are not searched for.
void Discover(const ExportOptions & options, JsonValue & profile,
              const std::map<std::string, std::string> & codes, ExportReport & report);
// After an import: where the imported file found each program (code digest -> locator, as the
// file stores it), so exporting the version verifies them instead of searching the game again.
// Known programs keep their locator; Discover still checks every one before using it.
void SeedDiscoveryIndex(const std::filesystem::path & index, const std::map<std::string, JsonValue> & references);
// Every shader program of one game version (the base, patched by the update when one is
// given) found from its files alone: no recording (shader_profile_harvest.h). Switch 1 programs
// are keyed by ProgramKey, Switch 2 ones by "nx2:" and the SHA-256 of control and code.
struct HarvestedProgram
{
    std::string code, control, origin, constants;
    std::string reference; // Harvest::ReferenceKey
    uint8_t platform{}, stage{};
    uint64_t copies{}; // in the files, or materials of a library that use it
    // Where the code is, as a profile names it; null when only Discover may find it (bytes under
    // more than one compression, or one no locator knows).
    JsonValue locator;
};
struct HarvestReport
{
    std::map<std::string, HarvestedProgram> programs;
    std::set<std::vector<std::string>> groups; // program keys drawn together, in stage order
    std::set<std::string> alone; // Harvest::Scan::alone
    // For a fragment program of these, the vertex programs it is likely drawn with, with how many
    // are likelier (PairPrograms).
    std::map<std::string, std::map<std::string, size_t>> neighbours;
    // Every Harvest::ReferenceKey seen, to its program: one program can have several.
    std::map<std::string, std::string> references;
    std::map<std::string, uint64_t> formats; // containers read, by kind
    uint64_t files{}, read_bytes{}, decoded_bytes{}, containers{}, occurrences{}, by_content{};
    uint64_t debug_groups{}; // left out of groups: Harvest::Scan::debug_groups
    std::vector<std::string> errors;
};
// leaf, when set, also sees every searched resource (decoded, out of its archives) with its origin,
// one at a time.
HarvestReport HarvestPrograms(const ExportOptions & options,
                              const std::function<void(std::string_view, const std::string &)> & leaf = {});
// The files of the game being started, as the loader has them open: the update the player chose,
// whatever holds it. base is null when the game is not identified (RomFS mods, unknown dumps).
struct ActiveGameFiles
{
    InterfacePtr<IFileSysNCA> base, update;
};
ActiveGameFiles OpenActiveGameFiles(ISystemloader & loader, uint64_t title_id);
// The same search in them. The programs have no locator. progress(bytes searched, bytes) is called
// from several threads, one at a time; returning false stops the search, which then throws. While
// `playing`, the reads leave the loader to the game.
HarvestReport HarvestPrograms(const ActiveGameFiles & files, uint64_t title_id, const ResourceProgress & progress, const std::atomic<bool> * playing = nullptr);
// The same files, for ReadSearched. The arguments must stay while they are read.
GameContents OpenGameContents(const ActiveGameFiles & files, uint64_t title_id, const std::atomic<bool> * playing = nullptr);
GameContents OpenGameContents(const ExportOptions & options);
// The name in the game of the file a program comes from.
std::string OriginFile(const std::string & origin);
// The same search in files given one by one, such as those of an extracted game.
struct LooseFile
{
    std::string name;
    uint64_t size{};
    std::function<std::string(uint64_t offset, uint64_t size)> read; // from any thread
};
struct LooseFiles
{
    std::vector<LooseFile> executables, romfs;
};
HarvestReport HarvestPrograms(const LooseFiles & files, const ResourceProgress & progress = {});
} // namespace VideoCommon::ShaderProfile
