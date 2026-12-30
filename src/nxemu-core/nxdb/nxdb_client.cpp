#include "nxdb_client.h"
#include "nxdb_http.h"
#include "nxdb_zip.h"
#include <3rd_party/monocypher/monocypher-ed25519.h>
#include <algorithm>
#include <cctype>
#include <common/json.h>
#include <common/sha256.h>
#include <common/zstd_compression.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>

namespace Nxdb
{
namespace
{
constexpr uint64_t kMaxManifest = 64 * 1024;
constexpr uint64_t kMaxCore = 64ull * 1024 * 1024;
constexpr uint64_t kMaxCoreRaw = 256ull * 1024 * 1024;
constexpr uint64_t kMaxExternal = 2ull << 30;

// Ed25519 public key of fab918/nxdb (tools/nxdb_sign.py keygen).
constexpr Sha256 kPublicKey = {0xda, 0xa8, 0xcc, 0x58, 0x09, 0x50, 0x8c, 0xcc, 0xf4, 0x4f, 0x97, 0x2d, 0x9f, 0x24, 0x42, 0x32, 0xe5, 0x68, 0x14, 0x9e, 0x91, 0x2c, 0x19, 0x17, 0xc6, 0x37, 0xf1, 0x7d, 0x8a, 0x14, 0x93, 0x03};
constexpr const char * kDefaultUrl = "https://fab918.github.io/nxdb/db/";

std::filesystem::path Utf8Path(const std::string & text)
{
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

std::string TitleText(uint64_t title)
{
    char text[17];
    std::snprintf(text, sizeof(text), "%016llX", static_cast<unsigned long long>(title));
    return text;
}

bool ReadFile(const std::filesystem::path & path, uint64_t limit, std::string & out)
{
    std::error_code ec;
    const uint64_t size = std::filesystem::file_size(path, ec);
    if (ec || size > limit)
    {
        return false;
    }
    std::ifstream file(path, std::ios::binary);
    out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return file.good() || file.eof();
}

// Writes next to the target, then renames over it: a reader sees the old file or the new one, never half of one.
bool WriteAtomic(const std::filesystem::path & path, const std::string & data)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::filesystem::path temp = path;
    temp += ".tmp";
    {
        std::ofstream file(temp, std::ios::binary | std::ios::trunc);
        file.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!file.good())
        {
            return false;
        }
    }
    std::filesystem::rename(temp, path, ec);
    return !ec;
}

Sha256 Hash(const std::string & data)
{
    SHA256 sha;
    sha.init();
    sha.update(reinterpret_cast<const unsigned char *>(data.data()), data.size());
    Sha256 digest;
    sha.final(digest.data());
    return digest;
}

bool ParseJson(const std::string & text, JsonValue & root)
{
    return JsonReader().Parse(text.data(), text.data() + text.size(), root) && root.isObject();
}

// Fetches a small file whole.
HttpResponse Fetch(const std::string & url, const std::string & etag, uint64_t limit, std::string & body)
{
    body.clear();
    return HttpGet(url, etag, [&](const uint8_t * data, size_t size) {
        if (body.size() + size > limit)
        {
            return false;
        }
        body.append(reinterpret_cast<const char *>(data), size);
        return true;
    });
}

bool SafeName(const std::string & name)
{
    return !name.empty() && name.size() < 128 && name.find('/') == std::string::npos && SafeEntryName(name);
}

bool IsModFolder(const std::string & top)
{
    std::string lower = top;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower == "exefs" || lower == "romfs" || lower == "cheats";
}

std::vector<std::pair<std::string, uint64_t>> ListFiles(const std::filesystem::path & folder)
{
    std::vector<std::pair<std::string, uint64_t>> files;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(folder, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
    {
        if (it->is_regular_file(ec))
        {
            const auto relative = std::filesystem::relative(it->path(), folder, ec).generic_u8string();
            files.emplace_back(std::string(relative.begin(), relative.end()), it->file_size(ec));
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}
}

const Sha256 & PublicKey()
{
    return kPublicKey;
}

std::string DefaultUrl()
{
    const char * url = std::getenv("NXEMU_NXDB_URL");
    std::string result = url != nullptr && *url != 0 ? url : kDefaultUrl;
    if (result.back() != '/')
    {
        result.push_back('/');
    }
    return result;
}

Client::Client(std::filesystem::path dataDir, std::filesystem::path loadDir, std::string baseUrl, const Sha256 & publicKey) :
    m_dataDir(std::move(dataDir)),
    m_loadDir(std::move(loadDir)),
    m_baseUrl(baseUrl.empty() || baseUrl.back() == '/' ? baseUrl : baseUrl + "/"),
    m_publicKey(publicKey)
{
    LoadRegistry();
    RestoreInterruptedUpdates();
}

std::string Client::ShaderPackFileName(uint64_t title, const ShaderPack & pack)
{
    // The shader cache finds a pack in user/nxshader by the title id in its name, then by its context.
    std::string name = TitleText(title);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return name + "-" + ToHex(pack.context).substr(0, 12) + ".nxshader";
}

std::filesystem::path Client::ModDir(uint64_t title, const std::string & name) const
{
    return m_loadDir / TitleText(title) / Utf8Path(name);
}

std::shared_ptr<const Database> Client::Current() const
{
    std::lock_guard lock(m_mutex);
    return m_database;
}

uint32_t Client::Revision() const
{
    std::lock_guard lock(m_mutex);
    return m_database ? m_database->Revision() : 0;
}

int64_t Client::LastCheck() const
{
    std::lock_guard lock(m_mutex);
    return m_lastCheck;
}

std::string Client::PayloadUrl(const Sha256 & sha256) const
{
    std::lock_guard lock(m_mutex);
    std::string path = m_payloads.empty() ? "payloads/{sha256}.zip" : m_payloads;
    const size_t at = path.find("{sha256}");
    if (at != std::string::npos)
    {
        path.replace(at, 8, ToHex(sha256));
    }
    return m_baseUrl + path;
}

namespace
{
struct Manifest
{
    uint32_t revision = 0;
    Sha256 core = {};
    uint64_t coreSize = 0;
    std::string coreFile, payloads;
};

bool CheckManifest(const std::string & text, const std::string & signatureHex, const Sha256 & key, Manifest & manifest, std::string & error)
{
    std::array<uint8_t, 64> signature;
    const std::string trimmed = signatureHex.substr(0, std::min<size_t>(signatureHex.find_first_of(" \r\n"), signatureHex.size()));
    if (key == Sha256{})
    {
        error = "no NXDB signing key in this build";
        return false;
    }
    if (!FromHex(trimmed, signature) ||
        crypto_ed25519_check(signature.data(), key.data(), reinterpret_cast<const uint8_t *>(text.data()), text.size()) != 0)
    {
        error = "NXDB manifest signature invalid";
        return false;
    }
    JsonValue root;
    if (!ParseJson(text, root) || root["nxdb"].asUInt64() != Database::Abi || !root["core"].isObject())
    {
        error = "NXDB manifest of another format: update NXEmu";
        return false;
    }
    manifest.revision = static_cast<uint32_t>(root["revision"].asUInt64());
    manifest.coreFile = root["core"]["file"].asString();
    manifest.coreSize = root["core"]["size"].asUInt64();
    manifest.payloads = root["payloads"].asString();
    if (!FromHex(root["core"]["sha256"].asString(), manifest.core) || manifest.coreSize == 0 || manifest.coreSize > kMaxCore ||
        manifest.coreFile.empty() || manifest.coreFile.find_first_of("/\\:") != std::string::npos ||
        manifest.payloads.find("..") != std::string::npos)
    {
        error = "NXDB manifest invalid";
        return false;
    }
    return true;
}

bool ParseCore(const std::string & packed, const Manifest & manifest, std::shared_ptr<const Database> & out, std::string & error)
{
    if (packed.size() != manifest.coreSize || Hash(packed) != manifest.core)
    {
        error = "NXDB core file does not match its manifest";
        return false;
    }
    const std::vector<uint8_t> raw = Common::Compression::DecompressDataZSTD(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(packed.data()), packed.size()));
    auto database = std::make_shared<Database>();
    if (raw.empty() || raw.size() > kMaxCoreRaw || !database->Load(raw, error))
    {
        if (error.empty())
        {
            error = "NXDB core file cannot be decompressed";
        }
        return false;
    }
    if (database->Revision() != manifest.revision)
    {
        error = "NXDB core file is of another revision than its manifest";
        return false;
    }
    out = std::move(database);
    return true;
}
}

bool Client::LoadLocal(std::string & error)
{
    std::string manifestText, signature, packed, stateText;
    if (!ReadFile(Dir() / "manifest.json", kMaxManifest, manifestText) || !ReadFile(Dir() / "manifest.json.sig", 1024, signature))
    {
        error = "no local NXDB copy";
        return false;
    }
    Manifest manifest;
    std::shared_ptr<const Database> database;
    if (!CheckManifest(manifestText, signature, m_publicKey, manifest, error) || !ReadFile(Dir() / manifest.coreFile, kMaxCore, packed) ||
        !ParseCore(packed, manifest, database, error))
    {
        if (error.empty())
        {
            error = "local NXDB copy incomplete";
        }
        return false;
    }
    JsonValue state;
    std::lock_guard lock(m_mutex);
    if (ReadFile(Dir() / "state.json", kMaxManifest, stateText) && ParseJson(stateText, state))
    {
        m_etag = state["etag"].asString();
        m_lastCheck = state["checked"].asInt64();
    }
    m_database = std::move(database);
    m_payloads = manifest.payloads;
    return true;
}

UpdateResult Client::Update(std::string & error)
{
    std::lock_guard work(m_work);
    std::string etag;
    uint32_t localRevision = 0;
    {
        std::lock_guard lock(m_mutex);
        etag = m_database ? m_etag : std::string(); // without a valid local copy, ask for everything
        localRevision = m_database ? m_database->Revision() : 0;
    }
    std::string manifestText, signature, packed;
    HttpResponse response = Fetch(m_baseUrl + "manifest.json", etag, kMaxManifest, manifestText);
    if (response.status == 304)
    {
        std::lock_guard lock(m_mutex);
        m_lastCheck = std::time(nullptr);
        JsonValue state;
        state["etag"] = m_etag;
        state["checked"] = m_lastCheck;
        WriteAtomic(Dir() / "state.json", JsonStyledWriter().write(state));
        return UpdateResult::UpToDate;
    }
    if (response.status != 200)
    {
        error = response.status == 0 ? response.error : "NXDB server answered " + std::to_string(response.status);
        return UpdateResult::Offline;
    }
    const std::string newEtag = response.etag;
    response = Fetch(m_baseUrl + "manifest.json.sig", "", 1024, signature);
    if (response.status != 200)
    {
        error = response.status == 0 ? response.error : "NXDB signature missing (" + std::to_string(response.status) + ")";
        return response.status == 404 ? UpdateResult::Refused : UpdateResult::Offline;
    }
    Manifest manifest;
    if (!CheckManifest(manifestText, signature, m_publicKey, manifest, error))
    {
        return UpdateResult::Refused;
    }
    if (manifest.revision < localRevision)
    {
        error = "NXDB server offers an older revision (" + std::to_string(manifest.revision) + " < " + std::to_string(localRevision) + ")";
        return UpdateResult::Refused;
    }
    std::string localCore;
    std::shared_ptr<const Database> database;
    const bool sameCore = ReadFile(Dir() / manifest.coreFile, kMaxCore, localCore) && localCore.size() == manifest.coreSize && Hash(localCore) == manifest.core;
    if (sameCore)
    {
        packed = std::move(localCore);
    }
    else
    {
        response = Fetch(m_baseUrl + manifest.coreFile, "", manifest.coreSize, packed);
        if (response.status != 200)
        {
            error = response.status == 0 ? response.error : "NXDB core file missing (" + std::to_string(response.status) + ")";
            return UpdateResult::Offline;
        }
    }
    if (!ParseCore(packed, manifest, database, error))
    {
        return UpdateResult::Refused;
    }
    // The core first, then the manifest that names it: a crash in between leaves a copy LoadLocal refuses, and the
    // next update fetches everything again.
    if ((!sameCore && !WriteAtomic(Dir() / manifest.coreFile, packed)) || !WriteAtomic(Dir() / "manifest.json", manifestText) ||
        !WriteAtomic(Dir() / "manifest.json.sig", signature))
    {
        error = "cannot write the NXDB copy";
        return UpdateResult::Offline;
    }
    const bool changed = database->Revision() != localRevision || !sameCore;
    std::lock_guard lock(m_mutex);
    m_database = std::move(database);
    m_payloads = manifest.payloads;
    m_etag = newEtag;
    m_lastCheck = std::time(nullptr);
    JsonValue state;
    state["etag"] = m_etag;
    state["checked"] = m_lastCheck;
    WriteAtomic(Dir() / "state.json", JsonStyledWriter().write(state));
    return changed ? UpdateResult::Updated : UpdateResult::UpToDate;
}

bool Client::Download(const std::string & url, const Sha256 & sha256, uint64_t size, const std::filesystem::path & to, const Progress & progress, std::string & error)
{
    std::error_code ec;
    std::filesystem::create_directories(to.parent_path(), ec);
    std::ofstream file(to, std::ios::binary | std::ios::trunc);
    if (!file)
    {
        error = "cannot write the download";
        return false;
    }
    SHA256 sha;
    sha.init();
    uint64_t received = 0;
    bool tooLarge = false;
    const HttpResponse response = HttpGet(url, "", [&](const uint8_t * data, size_t length) {
        received += length;
        if (received > size)
        {
            tooLarge = true;
            return false;
        }
        sha.update(data, length);
        file.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(length));
        return file.good() && (!progress || progress(received, size));
    });
    file.close();
    Sha256 digest;
    sha.final(digest.data());
    if (response.status != 200 || tooLarge || received != size || digest != sha256)
    {
        std::filesystem::remove(to, ec);
        error = tooLarge || (response.status == 200 && received != size) ? "the file is not the size NXDB lists"
              : response.status == 200                                   ? "the file does not match its SHA-256 (it changed since it was listed)"
              : response.status == 0                                     ? response.error
                                                                          : "download failed (" + std::to_string(response.status) + ")";
        return false;
    }
    return true;
}

namespace
{
// Compares dotted versions number by number ("1.10.0" > "1.9.2"); text that is not a number compares as text.
int CompareVersions(const std::string & a, const std::string & b)
{
    size_t i = 0, j = 0;
    while (i < a.size() || j < b.size())
    {
        const size_t ei = std::min(a.find('.', i), a.size()), ej = std::min(b.find('.', j), b.size());
        const std::string pa = i < a.size() ? a.substr(i, ei - i) : "0", pb = j < b.size() ? b.substr(j, ej - j) : "0";
        const bool na = !pa.empty() && pa.find_first_not_of("0123456789") == std::string::npos;
        const bool nb = !pb.empty() && pb.find_first_not_of("0123456789") == std::string::npos;
        if (na && nb)
        {
            const unsigned long long va = std::stoull(pa), vb = std::stoull(pb);
            if (va != vb)
            {
                return va < vb ? -1 : 1;
            }
        }
        else if (pa != pb)
        {
            return pa < pb ? -1 : 1;
        }
        i = ei + 1;
        j = ej + 1;
    }
    return 0;
}
}

const ShaderPack * Client::PickShaderPack(const Game & game, const std::string & version)
{
    const ShaderPack * best = nullptr;
    std::string bestVersion;
    bool bestBelow = false;
    for (const ShaderPack & pack : game.shaders)
    {
        if (pack.nxshader.url.empty())
        {
            continue;
        }
        for (const std::string & covered : pack.versions)
        {
            if (covered == version)
            {
                return &pack;
            }
            // Otherwise the newest version below the installed one (closest code), else the oldest above it.
            const bool below = CompareVersions(covered, version) < 0;
            const bool better = best == nullptr || (below && !bestBelow) ||
                                (below == bestBelow && (below ? CompareVersions(covered, bestVersion) > 0 : CompareVersions(covered, bestVersion) < 0));
            if (better)
            {
                best = &pack;
                bestVersion = covered;
                bestBelow = below;
            }
        }
    }
    return best;
}

bool Client::ShaderPackNeeded(const ShaderPack & pack, const std::filesystem::path & target, const std::string & name) const
{
    std::error_code ec;
    std::lock_guard lock(m_mutex);
    const auto known = m_shaderFiles.find(name);
    // Present and either the user's own file, or ours and current: nothing to do
    return !(std::filesystem::exists(target, ec) && (known == m_shaderFiles.end() || known->second == ToHex(pack.nxshader.sha256)));
}

bool Client::ShaderPackMissing(uint64_t title, const std::string & version) const
{
    const std::shared_ptr<const Database> database = Current();
    const Game * game = database ? database->Find(title) : nullptr;
    const ShaderPack * pack = game != nullptr ? PickShaderPack(*game, version) : nullptr;
    if (pack == nullptr)
    {
        return false;
    }
    const std::string name = ShaderPackFileName(title, *pack);
    return ShaderPackNeeded(*pack, m_dataDir / "nxshader" / name, name);
}

int Client::SyncShaderPacks(const std::vector<std::pair<uint64_t, std::string>> & games, uint64_t budget, std::string & error)
{
    const std::shared_ptr<const Database> database = Current();
    if (!database)
    {
        return 0;
    }
    const std::filesystem::path folder = m_dataDir / "nxshader";
    int written = 0;
    uint64_t spent = 0;
    for (const auto & [title, version] : games)
    {
        const Game * game = database->Find(title);
        if (game == nullptr)
        {
            continue;
        }
        if (const ShaderPack * picked = PickShaderPack(*game, version); picked != nullptr)
        {
            // One game at a time: a game being launched waits for the pack being downloaded, not for the whole library
            std::lock_guard work(m_work);
            const ShaderPack & pack = *picked;
            const std::string name = ShaderPackFileName(title, pack);
            const std::string sha = ToHex(pack.nxshader.sha256);
            const std::filesystem::path target = folder / name;
            std::error_code ec;
            if (!ShaderPackNeeded(pack, target, name))
            {
                continue;
            }
            if (spent + pack.nxshader.size > budget)
            {
                continue;
            }
            spent += pack.nxshader.size;
            std::filesystem::path temp = target;
            temp += ".download";
            if (!Download(pack.nxshader.url, pack.nxshader.sha256, pack.nxshader.size, temp, {}, error))
            {
                continue;
            }
            std::filesystem::rename(temp, target, ec);
            if (ec)
            {
                std::filesystem::remove(temp, ec);
                continue;
            }
            std::lock_guard lock(m_mutex);
            m_shaderFiles[name] = sha;
            SaveRegistry();
            written++;
        }
    }
    return written;
}

InstallState Client::StateOf(uint64_t title, const std::string & name, const Sha256 & sha256) const
{
    std::error_code ec;
    const bool exists = SafeName(name) && std::filesystem::exists(ModDir(title, name), ec);
    std::lock_guard lock(m_mutex);
    const auto it = m_installed.find(TitleText(title) + "/" + name);
    if (it == m_installed.end())
    {
        return exists ? InstallState::Foreign : InstallState::None;
    }
    if (!exists)
    {
        return InstallState::None;
    }
    return it->second.sha256 == ToHex(sha256) ? InstallState::Installed : InstallState::UpdateAvailable;
}

bool Client::LocallyModified(const std::filesystem::path & folder, const std::string & key) const
{
    std::lock_guard lock(m_mutex);
    const auto it = m_installed.find(key);
    return it == m_installed.end() || ListFiles(folder) != it->second.files;
}

Sha256 Client::ExternalId(const External & mod)
{
    if (mod.files.empty())
    {
        return mod.sha256;
    }
    std::string data(reinterpret_cast<const char *>(mod.sha256.data()), mod.sha256.size());
    for (const ExternalFile & file : mod.files)
    {
        data += file.path;
        data += '\0';
        data.append(reinterpret_cast<const char *>(file.sha256.data()), file.sha256.size());
    }
    return Hash(data);
}

bool Client::Install(uint64_t title, const std::string & name, const Sha256 & sha256, const std::string & source, const std::filesystem::path & archive,
                     const std::vector<std::pair<std::string, std::filesystem::path>> & looseFiles, const std::string & root,
                     bool onlyModFolders, const std::string & modJson, std::string & error)
{
    const std::string key = TitleText(title) + "/" + name;
    const std::filesystem::path target = ModDir(title, name);
    const std::filesystem::path staging = target.parent_path() / Utf8Path(".nxdb-stage-" + name);
    const std::filesystem::path backup = target.parent_path() / Utf8Path(".nxdb-prev-" + name);
    std::error_code ec;
    const bool hadTarget = std::filesystem::exists(target, ec);
    if (hadTarget && LocallyModified(target, key))
    {
        error = "a mod folder named \"" + name + "\" exists and was not installed by NXDB, or was changed: remove it first";
        return false;
    }
    std::unique_ptr<ArchiveReader> reader;
    if (!archive.empty() && (reader = OpenArchive(archive, error)) == nullptr)
    {
        return false;
    }
    std::filesystem::remove_all(staging, ec);
    std::filesystem::create_directories(target.parent_path(), ec);
    const std::string prefix = root.empty() ? std::string() : root + "/";
    size_t extracted = 0;
    for (const ZipEntry & entry : reader == nullptr ? std::vector<ZipEntry>{} : reader->Entries())
    {
        if (entry.directory || entry.name.compare(0, prefix.size(), prefix) != 0)
        {
            continue;
        }
        const std::string relative = entry.name.substr(prefix.size());
        const std::string top = relative.substr(0, relative.find('/'));
        if (relative.empty() || (onlyModFolders && (top == relative || !IsModFolder(top))))
        {
            continue; // an external archive's readme or console metadata: only the mod's folders are installed
        }
        if (!reader->Extract(entry, staging / Utf8Path(relative), error))
        {
            std::filesystem::remove_all(staging, ec);
            return false;
        }
        extracted++;
    }
    for (const auto & [path, file] : looseFiles)
    {
        // Placed after the archive's files: one of the same path is replaced
        const std::string top = path.substr(0, path.find('/'));
        const std::filesystem::path to = staging / Utf8Path(path);
        if (!SafeEntryName(path) || top == path || !IsModFolder(top) || (!std::filesystem::create_directories(to.parent_path(), ec) && ec) ||
            !std::filesystem::copy_file(file, to, std::filesystem::copy_options::overwrite_existing, ec))
        {
            std::filesystem::remove_all(staging, ec);
            error = "cannot place \"" + path + "\" in the mod";
            return false;
        }
        extracted++;
    }
    if (extracted == 0)
    {
        std::filesystem::remove_all(staging, ec);
        error = "the archive holds no mod files under \"" + root + "\"";
        return false;
    }
    if (!modJson.empty() && !WriteAtomic(staging / "mod.json", modJson))
    {
        std::filesystem::remove_all(staging, ec);
        error = "cannot write the mod's mod.json";
        return false;
    }
    // Transactional swap: move the previous copy aside before placing the new one, and roll back if the swap fails.
    std::filesystem::remove_all(backup, ec);
    bool backedUp = false;
    if (hadTarget)
    {
        std::filesystem::rename(target, backup, ec);
        if (ec)
        {
            std::filesystem::remove_all(staging, ec);
            error = "cannot replace the existing mod folder";
            return false;
        }
        backedUp = true;
    }
    std::filesystem::rename(staging, target, ec);
    if (ec)
    {
        if (backedUp)
        {
            std::error_code rollbackEc;
            std::filesystem::rename(backup, target, rollbackEc);
        }
        std::filesystem::remove_all(staging, ec);
        error = "cannot move the mod into place";
        return false;
    }
    if (backedUp)
    {
        std::filesystem::remove_all(backup, ec);
    }
    std::lock_guard lock(m_mutex);
    m_installed[key] = Installed{ToHex(sha256), source, ListFiles(target)};
    SaveRegistry();
    return true;
}

bool Client::InstallMod(uint64_t title, const Mod & mod, const Progress & progress, std::string & error)
{
    std::lock_guard work(m_work);
    if (!SafeName(mod.name))
    {
        error = "invalid mod name";
        return false;
    }
    const std::filesystem::path archive = Dir() / "downloads" / (ToHex(mod.payload) + ".zip");
    if (!Download(PayloadUrl(mod.payload), mod.payload, mod.payloadSize, archive, progress, error))
    {
        return false;
    }
    // The payload holds the mod's folder, named like the mod.
    const bool ok = Install(title, mod.name, mod.payload, "nxdb", archive, {}, mod.name, false, {}, error);
    std::error_code ec;
    std::filesystem::remove(archive, ec);
    return ok;
}

bool Client::InstallExternal(uint64_t title, const External & mod, const Progress & progress, std::string & error)
{
    std::lock_guard work(m_work);
    uint64_t total = mod.url.empty() ? 0 : mod.size;
    bool valid = SafeName(mod.name) && mod.size <= kMaxExternal && (mod.root.empty() || SafeEntryName(mod.root)) &&
                 (!mod.url.empty() || !mod.files.empty());
    for (const ExternalFile & file : mod.files)
    {
        valid = valid && !file.url.empty() && file.size <= kMaxExternal - total;
        if (valid)
        {
            total += file.size;
        }
    }
    if (!valid)
    {
        error = "invalid NXDB entry";
        return false;
    }
    // One progress for all the downloads
    uint64_t offset = 0;
    const Progress overall = [&](uint64_t done, uint64_t) { return !progress || progress(offset + done, total); };
    std::vector<std::filesystem::path> downloads;
    std::error_code ec;
    const auto removeDownloads = [&] {
        for (const std::filesystem::path & file : downloads)
        {
            std::filesystem::remove(file, ec);
        }
    };
    std::filesystem::path archive;
    if (!mod.url.empty())
    {
        archive = Dir() / "downloads" / (ToHex(mod.sha256) + ".archive");
        downloads.push_back(archive);
        if (!Download(mod.url, mod.sha256, mod.size, archive, overall, error))
        {
            error += "; see " + mod.homepage;
            removeDownloads();
            return false;
        }
        offset += mod.size;
    }
    std::vector<std::pair<std::string, std::filesystem::path>> looseFiles;
    for (const ExternalFile & file : mod.files)
    {
        const std::filesystem::path to = Dir() / "downloads" / (ToHex(file.sha256) + ".bin");
        downloads.push_back(to);
        if (!Download(file.url, file.sha256, file.size, to, overall, error))
        {
            error = file.path + ": " + error + "; see " + mod.homepage;
            removeDownloads();
            return false;
        }
        looseFiles.emplace_back(file.path, to);
        offset += file.size;
    }
    // What the loader reads from mod.json: off until the user turns it on, what it does, and for a translation its
    // languages and that it changes text and fonts, never a shader, so its RomFS files keep the game's shaders
    // recorded (nxemu-loader core/file_sys/code_mods.h ShaderCapture)
    JsonValue meta(JsonValueType::Object);
    meta["name"] = mod.name;
    meta["enabled_by_default"] = false;
    const auto list = [](const std::vector<std::string> & items) {
        JsonValue array(JsonValueType::Array);
        for (uint32_t i = 0; i < items.size(); i++)
        {
            array[i] = items[i];
        }
        return array;
    };
    meta["tags"] = list(mod.tags);
    if (mod.kind == Kind::Translation)
    {
        meta["kind"] = "translation";
        meta["shader_capture"] = "keep";
        meta["languages"] = list(mod.languages);
    }
    const std::string modJson = JsonStyledWriter().write(meta);
    const bool ok = Install(title, mod.name, ExternalId(mod), "external", archive, looseFiles, mod.root, true, modJson, error);
    removeDownloads();
    return ok;
}

bool Client::Uninstall(uint64_t title, const std::string & name, std::string & error)
{
    std::lock_guard work(m_work);
    const std::string key = TitleText(title) + "/" + name;
    {
        std::lock_guard lock(m_mutex);
        if (!SafeName(name) || m_installed.find(key) == m_installed.end())
        {
            error = "this mod was not installed by NXDB";
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(ModDir(title, name), ec);
    if (ec)
    {
        error = "cannot remove the mod folder";
        return false;
    }
    std::lock_guard lock(m_mutex);
    m_installed.erase(key);
    SaveRegistry();
    return true;
}

void Client::RestoreInterruptedUpdates()
{
    std::lock_guard lock(m_mutex);
    std::error_code ec;
    for (const auto & [key, _] : m_installed)
    {
        const size_t slash = key.find('/');
        if (slash == std::string::npos)
        {
            continue;
        }
        const std::filesystem::path titleDir = m_loadDir / Utf8Path(key.substr(0, slash));
        const std::string name = key.substr(slash + 1);
        const std::filesystem::path target = titleDir / Utf8Path(name);
        const std::filesystem::path backup = titleDir / Utf8Path(".nxdb-prev-" + name);
        const std::filesystem::path staging = titleDir / Utf8Path(".nxdb-stage-" + name);
        if (!std::filesystem::exists(target, ec) && std::filesystem::exists(backup, ec))
        {
            std::filesystem::rename(backup, target, ec);
        }
        if (std::filesystem::exists(staging, ec))
        {
            std::filesystem::remove_all(staging, ec);
        }
    }
}

void Client::LoadRegistry()
{
    std::string text;
    JsonValue root;
    if (!ReadFile(Dir() / "installed.json", 16 * 1024 * 1024, text) || !ParseJson(text, root))
    {
        return;
    }
    const JsonValue & mods = root["mods"];
    for (const std::string & key : mods.GetMemberNames())
    {
        Installed installed{mods[key]["sha256"].asString(), mods[key]["source"].asString(), {}};
        const JsonValue & files = mods[key]["files"];
        for (const std::string & file : files.GetMemberNames())
        {
            installed.files.emplace_back(file, files[file].asUInt64());
        }
        std::sort(installed.files.begin(), installed.files.end());
        m_installed[key] = std::move(installed);
    }
    const JsonValue & shaders = root["shaders"];
    for (const std::string & name : shaders.GetMemberNames())
    {
        m_shaderFiles[name] = shaders[name].asString();
    }
}

void Client::SaveRegistry() const
{
    JsonValue root;
    JsonValue & mods = root["mods"];
    mods = JsonValue(JsonValueType::Object);
    for (const auto & [key, installed] : m_installed)
    {
        JsonValue & entry = mods[key];
        entry["sha256"] = installed.sha256;
        entry["source"] = installed.source;
        JsonValue & files = entry["files"];
        files = JsonValue(JsonValueType::Object);
        for (const auto & [file, size] : installed.files)
        {
            files[file] = size;
        }
    }
    JsonValue & shaders = root["shaders"];
    shaders = JsonValue(JsonValueType::Object);
    for (const auto & [name, sha] : m_shaderFiles)
    {
        shaders[name] = sha;
    }
    WriteAtomic(Dir() / "installed.json", JsonStyledWriter().write(root));
}
}
