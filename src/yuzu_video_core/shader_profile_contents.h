// SPDX-License-Identifier: GPL-2.0-or-later
// The files of a game's contents, read where they are: containers, NCA sections, update patches and
// RomFS. Defined with Discover, which came first (shader_profile_discovery.cpp).
#pragma once
#include "yuzu_video_core/shader_profile_identity.h"
#include "common/json.h"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace VideoCommon::ShaderProfile
{
class ZstdDictionary;
}
namespace VideoCommon::ShaderProfile::Contents
{
void Check(bool valid, const char * message);
void Bounds(uint64_t offset, uint64_t size, uint64_t total);
uint64_t Get(std::string_view bytes, size_t offset, size_t size);
uint64_t Num(const JsonValue & value);
JsonValue Jnum(uint64_t value);
JsonValue Array();

struct Storage
{
    uint64_t size{};
    virtual ~Storage() = default;
    virtual std::string Read(uint64_t offset, uint64_t length) = 0; // from any thread
    // Where the bytes are in the NCAs, as a locator says it; empty when none can.
    virtual JsonValue Spans(uint64_t offset, uint64_t length) = 0;
};
using Store = std::shared_ptr<Storage>;
struct File
{
    std::string name;
    uint64_t offset, size;
};
struct Section
{
    std::string name, header;
    Store storage;
    uint64_t title;
    uint32_t content_index, index;
    unsigned type;
};
// The NCAs of a game file, by name.
std::vector<std::pair<std::string, Store>> OpenContents(const std::filesystem::path & root, const std::string & name, uint64_t title, uint32_t nx_update_version);
// A content file the loader has open. While `playing`, its reads leave the loader to the game.
Store OpenLoaded(InterfacePtr<IVirtualFile> file, std::string name, const std::atomic<bool> * playing);
std::vector<File> Pfs(Store source);
std::vector<Section> Sections(const std::string & name, Store nca);
// `decompress`: programs are only wanted for their bytes, not for where a file holds them.
Store DataLayer(const Section & section, bool decompress = false);
Store Patched(const Section & base, const Section & patch, bool decompress = false);
std::vector<File> Romfs(Store storage);

JsonValue StoredLocator(Store storage, uint64_t offset, uint64_t size, const std::string & raw, bool logical, const char * encoding);
JsonValue ExecutableLocator(Store layer, uint64_t offset, const std::string & raw, const std::string & decoded, const std::string & decoded_hash);
// Zstd dictionaries of a RomFS, by ID: the members of its dictionary packs (TotK's
// Pack/ZsDic.pack.zs), with locators to them.
struct Dictionary
{
    JsonValue locator;
    std::shared_ptr<const ZstdDictionary> value;
};
using Dictionaries = std::map<unsigned, Dictionary>;
Dictionaries LoadDictionaries(Store storage, const std::vector<File> & files, bool logical);
} // namespace VideoCommon::ShaderProfile::Contents
