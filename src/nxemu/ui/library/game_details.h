#pragma once
#include <cstdint>
#include <nxemu-module-spec/base.h>
#include <string>
#include <vector>

nxinterface ISystemloader;

// A choice a mod offers (an .nxpatch parameter)
struct GameAddOnParam
{
    std::string name;
    std::string value;
    std::vector<std::string> values;
    // It can change while the game runs
    bool live = false;
    // How the mod names it (mod.json "parameters") in the interface language, empty for none
    std::string label;
    std::string unit;
};

struct GameAddOn
{
    enum class Kind
    {
        Update,
        AddOnContent,
        Mod,
    };
    Kind kind = Kind::Mod;
    std::string key;
    std::string name;
    std::string version;
    bool enabled = false;
    // Mods: "patch", "cheat" or "mod"
    std::string category;
    std::vector<GameAddOnParam> params;
    // Mods: a fix for a bug of the game (mod.json "category": "fix")
    bool fix = false;
    // Mods: what it does (mod.json "tags", comma-separated) and a translation's languages (AddOnKindLabel)
    std::string tags;
    std::string languages;
    // Mods: the game versions it is made for, from its patch set files (or NXDB), empty when unknown
    std::vector<std::string> versions;
    // Mods: set by the window when the game version that runs is not one of them: "Made for <versions>"
    std::string versionWarning;
};

struct GameDetails
{
    std::string path;
    uint64_t programId = 0;
    std::string version;
    std::vector<GameAddOn> addOns;
};

namespace GameDetailsReader
{
// Where the game saves: the folder of the given user (16 bytes) when it has one, else
// the one of any user that saved, else the given user's, which may not exist yet.
std::string SaveDirectory(uint64_t programId, const uint8_t * userId);
std::string CacheDirectory(uint64_t programId);
std::string ModDirectory(uint64_t programId);
GameDetails Read(ISystemloader & loader, const std::string & path);
std::vector<std::string> DisabledAfterToggle(const GameDetails & details, size_t index);
// The parameters of GamePatchInfo params
std::vector<GameAddOnParam> ParseParams(const std::string & text);
// Names the parameters from GamePatchInfo param_labels (mod.json "parameters"), in the language with the given code
void ApplyParamLabels(std::vector<GameAddOnParam> & params, const std::string & json, const std::string & language);
} // namespace GameDetailsReader
