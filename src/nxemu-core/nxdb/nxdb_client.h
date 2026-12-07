#pragma once
#include "nxdb_database.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// The NXDB client shared by every frontend. Every call blocks: run it off the UI thread.
//
// Update: manifest.json (If-None-Match) and its Ed25519 signature, then the core file when its SHA-256 changed. A
// manifest without a valid signature, of another ABI or of an older revision is refused; the local copy stays.
// Shader packs: the pack of each installed game version, only when missing or changed; a file NXDB did not write
// is never replaced. Mods: installed in the load folder on request, checked against their SHA-256; a folder NXDB
// did not install, or that was changed since, is never replaced.
namespace Nxdb
{
// done, total (0 when unknown); returning false cancels.
using Progress = std::function<bool(uint64_t done, uint64_t total)>;

enum class UpdateResult
{
    UpToDate,
    Updated,
    Offline, // no answer or an HTTP error: try again later
    Refused, // an answer that failed the checks (signature, ABI, revision, hash)
};

enum class InstallState
{
    None,            // not installed
    Installed,       // installed by NXDB, this version
    UpdateAvailable, // installed by NXDB, an older version
    Foreign,         // a mod folder of that name that NXDB did not install
};

class Client
{
public:
    Client(std::filesystem::path dataDir, std::filesystem::path loadDir, std::string baseUrl, const Sha256 & publicKey);

    // The copy kept from the last update, checked again (signature and hash). False when there is none.
    bool LoadLocal(std::string & error);
    UpdateResult Update(std::string & error);

    std::shared_ptr<const Database> Current() const;
    uint32_t Revision() const;
    int64_t LastCheck() const; // unix time of the last answer from the server, 0 when never

    // Downloads a pack for each (title, installed version): the one covering that version, or else the one of the
    // nearest version. Up to budget bytes; returns how many packs were written.
    static const ShaderPack * PickShaderPack(const Game & game, const std::string & version);
    int SyncShaderPacks(const std::vector<std::pair<uint64_t, std::string>> & games, uint64_t budget, std::string & error);
    // NXDB lists a pack for this game version that is not on disk yet (or ours is out of date).
    bool ShaderPackMissing(uint64_t title, const std::string & version) const;

    InstallState StateOf(uint64_t title, const std::string & name, const Sha256 & sha256) const;
    // What an external mod's install is known by: its archive's hash, or with loose files a hash of all their hashes,
    // so a change to any of them offers an update
    static Sha256 ExternalId(const External & mod);
    bool InstallMod(uint64_t title, const Mod & mod, const Progress & progress, std::string & error);
    bool InstallExternal(uint64_t title, const External & mod, const Progress & progress, std::string & error);
    bool Uninstall(uint64_t title, const std::string & name, std::string & error);

    static std::string ShaderPackFileName(uint64_t title, const ShaderPack & pack);

private:
    bool ShaderPackNeeded(const ShaderPack & pack, const std::filesystem::path & target, const std::string & name) const;

    struct Fetched
    {
        bool ok = false;
        std::string etag;
    };

    std::filesystem::path Dir() const { return m_dataDir / "nxdb"; }
    std::filesystem::path ModDir(uint64_t title, const std::string & name) const;
    bool Download(const std::string & url, const Sha256 & sha256, uint64_t size, const std::filesystem::path & to, const Progress & progress, std::string & error);
    bool Install(uint64_t title, const std::string & name, const Sha256 & sha256, const std::string & source, const std::filesystem::path & archive,
                 const std::vector<std::pair<std::string, std::filesystem::path>> & looseFiles,
                 const std::string & root, bool onlyModFolders, const std::string & modJson, std::string & error);
    bool LocallyModified(const std::filesystem::path & folder, const std::string & key) const;
    void RestoreInterruptedUpdates();
    void LoadRegistry();
    void SaveRegistry() const;
    std::string PayloadUrl(const Sha256 & sha256) const;

    const std::filesystem::path m_dataDir, m_loadDir;
    const std::string m_baseUrl;
    const Sha256 m_publicKey;

    mutable std::mutex m_mutex; // m_database, m_registry, m_payloads, m_state
    std::shared_ptr<const Database> m_database;
    std::string m_payloads;     // manifest "payloads": path template under the base URL
    std::string m_etag;
    int64_t m_lastCheck = 0;
    struct Installed
    {
        std::string sha256, source;
        std::vector<std::pair<std::string, uint64_t>> files; // relative path, size: what "changed since" compares
    };
    std::map<std::string, Installed> m_installed; // "<TITLE>/<name>"
    std::map<std::string, std::string> m_shaderFiles; // file name in nxshader/ -> SHA-256 NXDB wrote
    std::mutex m_work; // one download or install at a time
};

// The key NXDB's manifest is signed with, and where NXEmu reads NXDB from (NXEMU_NXDB_URL overrides it).
const Sha256 & PublicKey();
std::string DefaultUrl();
}
