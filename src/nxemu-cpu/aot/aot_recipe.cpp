// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "aot_recipe.h"
#include "aot_byte_io.h"

#ifdef NXEMU_AOT_HAS_ZSTD
#include <zstd.h>
#endif

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <array>
#include <iterator>
#include <sstream>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace NxCpu::Aot {
namespace {

constexpr std::array<char, 8> kRecipeMagic = {'N', 'X', 'A', 'O', 'T', 'R', 'C', '1'};
constexpr std::array<char, 8> kPackMagic = {'N', 'X', 'A', 'O', 'T', 'P', 'K', '1'};
constexpr uint32_t kBodyZstd = 1;
constexpr uint32_t kMaxRecipeEntries = 1u << 22;
constexpr uint32_t kMaxCheckedPerEntry = 1u << 16;
constexpr uint32_t kMaxBodyBytes = 256u << 20;
constexpr uint32_t kMaxPackModules = 4096;
constexpr int kRecipeZstdLevel = 9;

#pragma pack(push, 1)
struct RecipeHeader {
    char magic[8];
    uint32_t format_version;
    uint16_t codegen_id;
    uint16_t codegen_version;
    uint8_t build_id[32];
    uint64_t nso_hash;
    uint32_t entry_count;
    uint32_t flags;
    uint32_t raw_size;
    uint32_t stored_size;
    uint64_t body_checksum;
    uint64_t header_checksum;
};

struct PackHeader {
    char magic[8];
    uint32_t format_version;
    uint32_t module_count;
    uint64_t title_id;
    char version[32];
    uint64_t body_checksum;
    uint64_t header_checksum;
};
#pragma pack(pop)
static_assert(sizeof(RecipeHeader) == 88);
static_assert(sizeof(PackHeader) == 72);

template <typename Header>
uint64_t HeaderChecksum(const Header& hdr) {
    return HashBytes64(&hdr, sizeof(hdr) - sizeof(hdr.header_checksum));
}

void SortUnique(std::vector<uint32_t>& ids) {
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
}

constexpr char kManifestMagic[] = "NXAOTM1";
constexpr uint32_t kMaxManifestModules = 4096;
constexpr uintmax_t kMaxPackBytes = 512ull << 20;

std::string SafeVersion(const std::string& version) {
    std::string out;
    for (const char c : version) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '-';
        out.push_back(ok ? c : '_');
    }
    return out.empty() ? std::string("unknown") : out;
}

bool ParseHex(const std::string& text, uint8_t* out, size_t bytes) {
    if (text.size() != bytes * 2) return false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return false;
        out[i / 2] = static_cast<uint8_t>((i & 1) ? (out[i / 2] | v) : (v << 4));
    }
    return true;
}

bool ParseModuleName(const std::string& name, AotModuleKey& key) {
    // <64 hex build id>_<16 hex nso hash>
    if (name.size() != 64 + 1 + 16 || name[64] != '_') return false;
    std::array<uint8_t, 8> hash{};
    if (!ParseHex(name.substr(0, 64), key.build_id.data(), key.build_id.size()) ||
        !ParseHex(name.substr(65), hash.data(), hash.size())) {
        return false;
    }
    key.nso_hash = 0;
    for (const uint8_t b : hash) key.nso_hash = (key.nso_hash << 8) | b;
    return true;
}

std::string ModuleName(const AotModuleKey& key) {
    const std::string file = RecipeFileName(key);
    return file.substr(0, file.size() - std::char_traits<char>::length(".nxaotr"));
}

bool ReadSmallFile(const std::filesystem::path& path, std::vector<uint8_t>& out, uintmax_t limit) {
    std::error_code ec;
    const uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec || size > limit) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.resize(static_cast<size_t>(size));
    return size == 0 || static_cast<bool>(in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size)));
}

bool WriteFileAtomic(const std::filesystem::path& path, const void* data, size_t size) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
#ifdef _WIN32
    const unsigned long pid = GetCurrentProcessId();
#else
    const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    std::filesystem::path tmp = path;
    tmp += ".tmp." + std::to_string(pid);
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        ofs.close();
        if (!ofs) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    if (!Io::AtomicReplaceFile(tmp, path)) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}


}  // namespace

bool MergeRecipe(AotRecipe& into, const AotRecipe& from) {
    if (into.key != from.key) return false;
    const bool same_codegen = into.codegen_id == from.codegen_id && into.codegen_version == from.codegen_version;
    std::vector<AotRecipeEntry> merged;
    merged.reserve(into.entries.size() + from.entries.size());
    bool changed = false;
    std::vector<AotRecipeEntry>::const_iterator a = into.entries.begin(), b = from.entries.begin();
    while (a != into.entries.end() || b != from.entries.end()) {
        if (b == from.entries.end() || (a != into.entries.end() && a->module_offset < b->module_offset)) {
            merged.push_back(*a++);
        } else if (a == into.entries.end() || b->module_offset < a->module_offset) {
            AotRecipeEntry e{b->module_offset, {}};
            if (same_codegen) e.checked_sites = b->checked_sites;
            merged.push_back(std::move(e));
            ++b;
            changed = true;
        } else {
            AotRecipeEntry e = *a++;
            if (same_codegen && !b->checked_sites.empty()) {
                const size_t before = e.checked_sites.size();
                e.checked_sites.insert(e.checked_sites.end(), b->checked_sites.begin(), b->checked_sites.end());
                SortUnique(e.checked_sites);
                changed |= e.checked_sites.size() != before;
            }
            merged.push_back(std::move(e));
            ++b;
        }
    }
    into.entries = std::move(merged);
    std::vector<AotRecipeTarget> targets;
    std::set_union(into.targets.begin(), into.targets.end(), from.targets.begin(), from.targets.end(), std::back_inserter(targets),
                   [](const AotRecipeTarget& x, const AotRecipeTarget& y) { return x.site_offset < y.site_offset; });
    changed |= targets.size() != into.targets.size();
    into.targets = std::move(targets);
    if (!from.hot_offsets.empty()) {
        const size_t before = into.hot_offsets.size();
        into.hot_offsets.insert(into.hot_offsets.end(), from.hot_offsets.begin(), from.hot_offsets.end());
        std::sort(into.hot_offsets.begin(), into.hot_offsets.end());
        into.hot_offsets.erase(std::unique(into.hot_offsets.begin(), into.hot_offsets.end()), into.hot_offsets.end());
        changed |= into.hot_offsets.size() != before;
    }
    return changed;
}

bool EncodeRecipe(const AotRecipe& recipe, std::vector<uint8_t>& out) {
    if (recipe.entries.size() > kMaxRecipeEntries || recipe.targets.size() > kMaxRecipeEntries) return false;
    std::vector<uint8_t> body;
    Io::Writer w(body);
    uint64_t prev = 0;
    for (const AotRecipeEntry& e : recipe.entries) {
        if ((e.module_offset & 3) || e.module_offset < prev || (&e != recipe.entries.data() && e.module_offset == prev) ||
            e.checked_sites.size() > kMaxCheckedPerEntry) {
            return false;
        }
        w.WriteVar((e.module_offset - prev) >> 2);
        prev = e.module_offset;
        w.WriteVar(e.checked_sites.size());
        uint32_t prev_id = 0;
        for (const uint32_t id : e.checked_sites) {
            if (id < prev_id) return false;
            w.WriteVar(id - prev_id);
            prev_id = id;
        }
    }
    const bool has_bimorphic = std::any_of(recipe.targets.begin(), recipe.targets.end(),
                                           [](const AotRecipeTarget& t) { return t.secondary_offset != 0; });
    const bool needs_v3 = has_bimorphic || !recipe.hot_offsets.empty();
    const uint32_t fmt_ver = needs_v3 ? 3u : (!recipe.targets.empty() ? 2u : 1u);
    if (fmt_ver >= 2u) {
        w.WriteVar(recipe.targets.size());
        prev = 0;
        for (const AotRecipeTarget& t : recipe.targets) {
            if ((t.site_offset & 3) || t.site_offset < prev || (&t != recipe.targets.data() && t.site_offset == prev)) return false;
            w.WriteVar((t.site_offset - prev) >> 2);
            w.WriteSigned(t.target_offset);
            if (fmt_ver >= 3u) w.WriteSigned(t.secondary_offset);
            prev = t.site_offset;
        }
    }
    if (fmt_ver >= 3u) {
        if (recipe.hot_offsets.size() > kMaxRecipeEntries) return false;
        w.WriteVar(recipe.hot_offsets.size());
        prev = 0;
        for (size_t i = 0; i < recipe.hot_offsets.size(); ++i) {
            const uint64_t off = recipe.hot_offsets[i];
            if ((off & 3) || off < prev || (i && off == prev)) return false;
            w.WriteVar((off - prev) >> 2);
            prev = off;
        }
    }
    if (body.size() > kMaxBodyBytes) return false;

    RecipeHeader hdr{};
    std::memcpy(hdr.magic, kRecipeMagic.data(), sizeof(hdr.magic));
    hdr.format_version = fmt_ver;
    hdr.codegen_id = static_cast<uint16_t>(recipe.codegen_id);
    hdr.codegen_version = recipe.codegen_version;
    std::memcpy(hdr.build_id, recipe.key.build_id.data(), sizeof(hdr.build_id));
    hdr.nso_hash = recipe.key.nso_hash;
    hdr.entry_count = static_cast<uint32_t>(recipe.entries.size());
    hdr.raw_size = static_cast<uint32_t>(body.size());

    const std::vector<uint8_t>* stored = &body;
#ifdef NXEMU_AOT_HAS_ZSTD
    std::vector<uint8_t> compressed(ZSTD_compressBound(body.size()));
    const size_t csz = ZSTD_compress(compressed.data(), compressed.size(), body.data(), body.size(), kRecipeZstdLevel);
    if (!ZSTD_isError(csz) && csz < body.size()) {
        compressed.resize(csz);
        stored = &compressed;
        hdr.flags |= kBodyZstd;
    }
#endif
    hdr.stored_size = static_cast<uint32_t>(stored->size());
    hdr.body_checksum = HashBytes64(stored->data(), stored->size());
    hdr.header_checksum = HeaderChecksum(hdr);
    out.clear();
    Io::Writer o(out);
    o.WritePod(hdr);
    o.WriteBytes(stored->data(), stored->size());
    return true;
}

bool DecodeRecipe(const uint8_t* data, size_t size, AotRecipe& out) {
    Io::Reader r(data, data ? size : 0);
    RecipeHeader hdr{};
    if (!r.ReadPod(hdr) || std::memcmp(hdr.magic, kRecipeMagic.data(), sizeof(hdr.magic)) != 0 ||
        hdr.format_version < 1 || hdr.format_version > kRecipeFormatVersion || hdr.header_checksum != HeaderChecksum(hdr) ||
        hdr.entry_count > kMaxRecipeEntries || hdr.raw_size > kMaxBodyBytes || hdr.stored_size != r.Remaining() ||
        (hdr.flags & ~kBodyZstd) != 0 || (!(hdr.flags & kBodyZstd) && hdr.stored_size != hdr.raw_size)) {
        return false;
    }
    const uint8_t* stored = r.ReadPayload(hdr.stored_size);
    if (!stored || HashBytes64(stored, hdr.stored_size) != hdr.body_checksum) return false;
    std::vector<uint8_t> raw;
    const uint8_t* body = stored;
    if (hdr.flags & kBodyZstd) {
#ifdef NXEMU_AOT_HAS_ZSTD
        raw.resize(hdr.raw_size);
        const size_t dsz = ZSTD_decompress(raw.data(), raw.size(), stored, hdr.stored_size);
        if (ZSTD_isError(dsz) || dsz != hdr.raw_size) return false;
        body = raw.data();
#else
        return false;
#endif
    }

    AotRecipe recipe;
    std::memcpy(recipe.key.build_id.data(), hdr.build_id, sizeof(hdr.build_id));
    recipe.key.nso_hash = hdr.nso_hash;
    recipe.codegen_id = static_cast<CodegenId>(hdr.codegen_id);
    recipe.codegen_version = hdr.codegen_version;
    Io::Reader b(body, hdr.raw_size);
    // Every function takes at least two bytes
    if (uint64_t{hdr.entry_count} * 2 > b.Remaining()) return false;
    recipe.entries.resize(hdr.entry_count);
    uint64_t prev = 0;
    for (size_t i = 0; i < recipe.entries.size(); ++i) {
        AotRecipeEntry& e = recipe.entries[i];
        uint64_t step = 0, count = 0;
        if (!b.ReadVar(step) || step > (std::numeric_limits<uint64_t>::max() >> 2) || (i && !step) ||
            !b.ReadVar(count) || count > kMaxCheckedPerEntry || count > b.Remaining()) {
            return false;
        }
        e.module_offset = prev + (step << 2);
        if (e.module_offset < prev) return false;
        prev = e.module_offset;
        e.checked_sites.resize(static_cast<size_t>(count));
        uint64_t id = 0;
        for (uint32_t& site : e.checked_sites) {
            uint64_t d = 0;
            if (!b.ReadVar(d)) return false;
            id += d;
            if (id > std::numeric_limits<uint32_t>::max()) return false;
            site = static_cast<uint32_t>(id);
        }
    }
    if (hdr.format_version >= 2) {
        uint64_t count = 0;
        if (!b.ReadVar(count) || count > kMaxRecipeEntries || count * 2 > b.Remaining()) return false;
        recipe.targets.resize(static_cast<size_t>(count));
        prev = 0;
        for (AotRecipeTarget& t : recipe.targets) {
            uint64_t step = 0;
            if (!b.ReadVar(step) || step > (std::numeric_limits<uint64_t>::max() >> 2) || (&t != recipe.targets.data() && !step) ||
                !b.ReadSigned(t.target_offset)) {
                return false;
            }
            t.secondary_offset = 0;
            if (hdr.format_version >= 3 && !b.ReadSigned(t.secondary_offset)) {
                return false;
            }
            t.site_offset = prev + (step << 2);
            if (t.site_offset < prev) return false;
            prev = t.site_offset;
        }
    }
    if (hdr.format_version >= 3) {
        uint64_t hcount = 0;
        if (!b.ReadVar(hcount) || hcount > kMaxRecipeEntries || hcount > b.Remaining()) return false;
        recipe.hot_offsets.resize(static_cast<size_t>(hcount));
        prev = 0;
        for (size_t i = 0; i < recipe.hot_offsets.size(); ++i) {
            uint64_t step = 0;
            if (!b.ReadVar(step) || step > (std::numeric_limits<uint64_t>::max() >> 2) || (i && !step)) return false;
            const uint64_t off = prev + (step << 2);
            if (off < prev) return false;
            recipe.hot_offsets[i] = off;
            prev = off;
        }
    }
    if (b.Remaining() != 0) return false;
    out = std::move(recipe);
    return true;
}

bool ReadRecipeFile(const std::filesystem::path& path, AotRecipe& out) {
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec || size < sizeof(RecipeHeader) || size > sizeof(RecipeHeader) + kMaxBodyBytes) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) return false;
    return DecodeRecipe(bytes.data(), bytes.size(), out);
}

bool WriteRecipeFile(const std::filesystem::path& path, const AotRecipe& recipe) {
    std::vector<uint8_t> bytes;
    return EncodeRecipe(recipe, bytes) && WriteFileAtomic(path, bytes.data(), bytes.size());
}

std::string RecipeFileName(const AotModuleKey& key) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string name;
    name.reserve(64 + 18 + 7);
    for (const uint8_t byte : key.build_id) {
        name.push_back(kHex[byte >> 4]);
        name.push_back(kHex[byte & 0xF]);
    }
    char suffix[32];
    std::snprintf(suffix, sizeof(suffix), "_%016llx.nxaotr", static_cast<unsigned long long>(key.nso_hash));
    return name + suffix;
}

bool EncodeRecipePack(const AotRecipePack& pack, std::vector<uint8_t>& out) {
    if (pack.modules.size() > kMaxPackModules || pack.version.size() >= sizeof(PackHeader::version)) return false;
    std::vector<uint8_t> body;
    Io::Writer w(body);
    std::vector<uint8_t> module;
    for (const AotRecipe& recipe : pack.modules) {
        if (!EncodeRecipe(recipe, module)) return false;
        w.WritePod(static_cast<uint32_t>(module.size()));
        w.WriteBytes(module.data(), module.size());
    }
    PackHeader hdr{};
    std::memcpy(hdr.magic, kPackMagic.data(), sizeof(hdr.magic));
    hdr.format_version = kRecipeFormatVersion;
    hdr.module_count = static_cast<uint32_t>(pack.modules.size());
    hdr.title_id = pack.title_id;
    std::memcpy(hdr.version, pack.version.data(), pack.version.size());
    hdr.body_checksum = HashBytes64(body.data(), body.size());
    hdr.header_checksum = HeaderChecksum(hdr);
    out.clear();
    Io::Writer o(out);
    o.WritePod(hdr);
    o.WriteBytes(body.data(), body.size());
    return true;
}

bool DecodeRecipePack(const uint8_t* data, size_t size, AotRecipePack& out) {
    Io::Reader r(data, data ? size : 0);
    PackHeader hdr{};
    if (!r.ReadPod(hdr) || std::memcmp(hdr.magic, kPackMagic.data(), sizeof(hdr.magic)) != 0 ||
        hdr.format_version != kRecipeFormatVersion || hdr.header_checksum != HeaderChecksum(hdr) ||
        hdr.module_count > kMaxPackModules || hdr.version[sizeof(hdr.version) - 1] != '\0' ||
        HashBytes64(data + sizeof(hdr), r.Remaining()) != hdr.body_checksum) {
        return false;
    }
    AotRecipePack pack;
    pack.title_id = hdr.title_id;
    pack.version = hdr.version;
    pack.modules.resize(hdr.module_count);
    for (AotRecipe& recipe : pack.modules) {
        uint32_t module_size = 0;
        const uint8_t* module = nullptr;
        if (!r.ReadPod(module_size) || !(module = r.ReadPayload(module_size)) ||
            !DecodeRecipe(module, module_size, recipe)) {
            return false;
        }
    }
    if (r.Remaining() != 0) return false;
    out = std::move(pack);
    return true;
}

std::filesystem::path TitleManifestPath(const std::filesystem::path& cache_dir, uint64_t title_id, const std::string& version) {
    char name[32];
    std::snprintf(name, sizeof(name), "%016llX_", static_cast<unsigned long long>(title_id));
    return cache_dir / "titles" / (name + SafeVersion(version) + ".nxaotm");
}

bool ReadTitleManifest(const std::filesystem::path& path, AotTitleManifest& out) {
    std::vector<uint8_t> bytes;
    if (!ReadSmallFile(path, bytes, 1u << 20)) return false;
    std::istringstream in(std::string(bytes.begin(), bytes.end()));
    std::string line;
    if (!std::getline(in, line) || line != kManifestMagic) return false;
    AotTitleManifest manifest;
    bool has_title = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t space = line.find(' ');
        if (space == std::string::npos) continue;
        const std::string field = line.substr(0, space), value = line.substr(space + 1);
        if (field == "title") {
            std::array<uint8_t, 8> id{};
            if (!ParseHex(value, id.data(), id.size())) return false;
            for (const uint8_t b : id) manifest.title_id = (manifest.title_id << 8) | b;
            has_title = true;
        } else if (field == "version") {
            manifest.version = value.substr(0, 31);
        } else if (field == "module") {
            AotModuleKey key;
            if (!ParseModuleName(value, key) || manifest.modules.size() >= kMaxManifestModules) return false;
            if (std::find(manifest.modules.begin(), manifest.modules.end(), key) == manifest.modules.end()) {
                manifest.modules.push_back(key);
            }
        }
    }
    if (!has_title) return false;
    out = std::move(manifest);
    return true;
}

bool UpdateTitleManifest(const std::filesystem::path& cache_dir, const AotTitleManifest& manifest) {
    const std::filesystem::path path = TitleManifestPath(cache_dir, manifest.title_id, manifest.version);
    AotTitleManifest merged;
    if (!ReadTitleManifest(path, merged) || merged.title_id != manifest.title_id) {
        merged = AotTitleManifest{manifest.title_id, manifest.version, {}};
    }
    bool changed = false;
    for (const AotModuleKey& key : manifest.modules) {
        if (std::find(merged.modules.begin(), merged.modules.end(), key) == merged.modules.end()) {
            merged.modules.push_back(key);
            changed = true;
        }
    }
    if (!changed && std::filesystem::exists(path)) return true;
    if (merged.modules.size() > kMaxManifestModules) return false;
    char title[32];
    std::snprintf(title, sizeof(title), "%016llX", static_cast<unsigned long long>(merged.title_id));
    std::string text = std::string(kManifestMagic) + "\ntitle " + title + "\nversion " + merged.version.substr(0, 31) + "\n";
    for (const AotModuleKey& key : merged.modules) text += "module " + ModuleName(key) + "\n";
    return WriteFileAtomic(path, text.data(), text.size());
}

std::vector<AotTitleManifest> ListTitleManifests(const std::filesystem::path& cache_dir) {
    std::vector<AotTitleManifest> out;
    std::error_code ec;
    std::filesystem::directory_iterator it(cache_dir / "titles", ec);
    for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        AotTitleManifest manifest;
        if (it->path().extension() == ".nxaotm" && ReadTitleManifest(it->path(), manifest)) out.push_back(std::move(manifest));
    }
    std::sort(out.begin(), out.end(), [](const AotTitleManifest& a, const AotTitleManifest& b) {
        return a.title_id != b.title_id ? a.title_id < b.title_id : a.version < b.version;
    });
    return out;
}

size_t ExportRecipePack(const std::filesystem::path& cache_dir, uint64_t title_id, const std::string& version,
                        const std::filesystem::path& pack_path) {
    AotTitleManifest manifest;
    if (!ReadTitleManifest(TitleManifestPath(cache_dir, title_id, version), manifest)) return 0;
    AotRecipePack pack;
    pack.title_id = title_id;
    pack.version = manifest.version;
    size_t functions = 0;
    for (const AotModuleKey& key : manifest.modules) {
        AotRecipe recipe;
        if (!ReadRecipeFile(cache_dir / RecipeFileName(key), recipe) || recipe.key != key || recipe.entries.empty()) continue;
        functions += recipe.entries.size();
        pack.modules.push_back(std::move(recipe));
    }
    std::vector<uint8_t> bytes;
    if (functions == 0 || !EncodeRecipePack(pack, bytes) || !WriteFileAtomic(pack_path, bytes.data(), bytes.size())) return 0;
    return functions;
}

int64_t ImportRecipePack(const std::filesystem::path& cache_dir, const std::filesystem::path& pack_path, AotRecipePack* info,
                         uint64_t expected_title_id) {
    std::vector<uint8_t> bytes;
    AotRecipePack pack;
    if (!ReadSmallFile(pack_path, bytes, kMaxPackBytes) || !DecodeRecipePack(bytes.data(), bytes.size(), pack)) {
        return kImportInvalid;
    }
    if (info) *info = AotRecipePack{pack.title_id, pack.version, {}};
    if (expected_title_id != 0 && pack.title_id != expected_title_id) return kImportOtherTitle;
    int64_t added = 0;
    AotTitleManifest manifest{pack.title_id, pack.version, {}};
    for (const AotRecipe& recipe : pack.modules) {
        const std::filesystem::path path = cache_dir / RecipeFileName(recipe.key);
        AotRecipe merged;
        size_t before = 0;
        if (ReadRecipeFile(path, merged) && merged.key == recipe.key) {
            before = merged.entries.size();
            // The local checks are newer than the pack's when the code generators differ
            if (!MergeRecipe(merged, recipe)) {
                manifest.modules.push_back(recipe.key);
                continue;
            }
        } else {
            merged = recipe;
        }
        if (!WriteRecipeFile(path, merged)) return kImportInvalid;
        added += static_cast<int64_t>(merged.entries.size() - before);
        manifest.modules.push_back(recipe.key);
    }
    if (!manifest.modules.empty()) (void)UpdateTitleManifest(cache_dir, manifest);
    return added;
}

}  // namespace NxCpu::Aot
