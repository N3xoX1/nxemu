#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

// The NXDB core file (nxdb.bin, ABI 2), written by tools/nxdb_build.py in the nxdb repository: a header, an index
// sorted by title id, a string table, then one record per game. Read whole: it is small (a few hundred KB at most).
namespace Nxdb
{
using Sha256 = std::array<uint8_t, 32>;

enum class Kind : uint8_t
{
    Patch = 0,
    Cheat = 1,
    Mod = 2,
    Translation = 3,
};

struct Build
{
    std::array<uint8_t, 32> id = {}; // the executable's build id, zero-padded
    std::string version;             // the game version when the file names it
};

struct Param
{
    std::string name;
    std::string defaultValue;
    bool live = false;
    std::vector<std::string> values;
};

// A mod stored in NXDB: payloads/<sha256>.zip holds its folder (mod.json, exefs/, romfs/, cheats/).
struct Mod
{
    std::string name;
    Kind kind = Kind::Mod;
    bool enabledByDefault = true;
    // mod.json "category": "fix", a patch for a bug of the game: NXEmu installs it for the library's games by itself
    // and keeps it out of the add-ons list unless asked
    bool fix = false;
    Sha256 payload = {};
    uint32_t payloadSize = 0;
    std::string description;
    std::string license; // "permission": the author agreed to NXDB
    std::string author;
    std::vector<Build> builds;
    std::vector<Param> params;
    std::vector<std::string> tags;      // what it does: fps, resolution, aa, graphics, camera, ui, gameplay, performance
    std::vector<std::string> languages; // a translation's languages
};

struct RemoteFile
{
    std::string url;
    Sha256 sha256 = {};
    uint32_t size = 0;
};

// A shader pack: the game versions it covers, and the identity (as the shader cache computes it) of the version it
// was made from. A pack of another version of the game still helps: the cache uses what matches.
struct ShaderPack
{
    std::vector<std::string> versions;
    Sha256 context = {};
    RemoteFile nxshader;
    RemoteFile recipes;
};

// A file of an external mod its author hosts on its own, outside an archive
struct ExternalFile
{
    std::string path; // where it goes in the mod folder, under exefs/, romfs/ or cheats/
    std::string url;
    Sha256 sha256 = {};
    uint64_t size = 0;
};

// A mod its author hosts: NXDB keeps the links and the hashes, never the files. Its files come in an archive (url),
// as loose files (files), or both: a loose file replaces the archive's file of the same path.
struct External
{
    std::string name;
    Kind kind = Kind::Mod;
    std::string url; // empty without an archive
    Sha256 sha256 = {};
    uint64_t size = 0;
    std::string root; // the folder in the archive holding exefs/, romfs/, cheats/
    std::string homepage;
    std::string description;
    std::string author;
    std::string license;
    std::vector<std::string> languages;
    std::vector<std::string> versions;
    std::vector<Build> builds;
    std::vector<ExternalFile> files;
    std::vector<std::string> tags; // what it does (Mod::tags)
};

struct Game
{
    uint64_t title = 0;
    std::string name;
    std::vector<Mod> mods;
    std::vector<ShaderPack> shaders;
    std::vector<External> external;
};

class Database
{
public:
    static constexpr uint16_t Abi = 2;

    // Parses the decompressed core file; false (with the reason) when it is not a valid file of this ABI.
    bool Load(std::span<const uint8_t> data, std::string & error);

    uint32_t Revision() const { return m_revision; }
    const Game * Find(uint64_t title) const;
    const std::map<uint64_t, Game> & Games() const { return m_games; }

private:
    uint32_t m_revision = 0;
    std::map<uint64_t, Game> m_games;
};

std::string ToHex(std::span<const uint8_t> bytes);
bool FromHex(const std::string & text, std::span<uint8_t> out);
}
