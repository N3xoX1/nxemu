// SPDX-License-Identifier: GPL-3.0-or-later
// Archives of single engines, and the ZIP directory several of them share. Layouts of PACx (Hedgehog
// Engine 2) and VZIP (Star Fox on Switch 2) from BananaNative (GPL-3.0).
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace VideoCommon::ShaderProfile
{
using ReadBytes = std::function<std::string(uint64_t offset, uint64_t size)>;
// What a reader gives of the files it opens. It calls these from several threads.
struct SearchOutput
{
    std::function<void(std::string_view bytes, const std::string & origin)> bytes; // to search
    std::function<void(uint64_t)> read; // before that many bytes are read; throws to stop the search
    std::function<void(uint64_t)> decoded;
    std::function<void(const std::string &)> error;
};

struct ZipEntry
{
    uint64_t header, stored, size; // header: where the member starts
    uint16_t method;
    bool encrypted;
};
// The directory at the end of a ZIP or ZIP64 file; empty when there is none. Throws when it is damaged.
std::vector<ZipEntry> ZipDirectory(uint64_t size, const ReadBytes & read);
// Where a member's bytes start. Throws unless they are all in the file.
uint64_t ZipDataOffset(const ZipEntry & entry, uint64_t size, const ReadBytes & read);

bool IsPacx(std::string_view data);
// Gives the parts of a PACx archive that holds shaders, decoded. Throws when it is damaged.
void PacxParts(std::string_view data, const std::function<void(std::string_view)> & part);

inline constexpr std::string_view VzipMagic{"VZIP", 4};
void ScanVzip(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out);

// Archives whose files have names: those named after shaders are given, decoded. A damaged file is
// an error in `out`; a damaged table throws, before any file is given.
inline constexpr std::string_view PkzMagic{"pkzl", 4}; // PlatinumGames (Bayonetta 3 and Origins)
void ScanPkz(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out);
inline constexpr std::string_view IgaMagic{"IGA\x1a", 4}; // Vicarious Visions' Alchemy (Crash Bandicoot)
void ScanIga(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out);
inline constexpr std::string_view TrpfsMagic{"ONEPACK\0", 8}; // Game Freak's Trinity (Pokemon Scarlet)
void ScanTrpfs(uint64_t size, const ReadBytes & read, std::string_view names, const std::string & origin, const SearchOutput & out);
inline constexpr std::string_view IdclMagic{"IDCL", 4}; // id Tech 7 (DOOM Eternal)
void ScanIdcl(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out);
inline constexpr std::string_view CpkMagic{"CPK ", 4}; // CRI Middleware (Bayonetta 1 and 2)
// Returns whether a file of the archive is named after shaders.
bool ScanCpk(uint64_t size, const ReadBytes & read, const std::string & origin, const SearchOutput & out);

// PlatinumGames' DAT files, which name the programs they hold. Empty when the bytes are not one.
struct DatMember
{
    uint64_t offset, size;
    std::string name; // in lower case; the same for the programs of one shader
};
std::vector<DatMember> DatMembers(std::string_view data);
} // namespace VideoCommon::ShaderProfile
