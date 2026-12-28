// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// AOT recipes: which functions of a module to compile, without any code.
//
// A recipe names a module by its key (a hash of its whole code) and lists the
// offsets of its compiled functions, with the accesses that were found to need
// a GPU page check. It holds no guest or host code and does not depend on the
// code generator: a new emulator build compiles the same functions again from
// it instead of waiting for them to become hot.
//
// Module recipe (.nxaotr, one per module, next to the cache):
//   RecipeHeader, then the body, compressed with zstd when that is smaller:
//   per function, by increasing offset: LEB128 (offset - previous offset) / 4,
//   LEB128 count of checked accesses, then each checked access id as a LEB128
//   difference from the previous one. Then, in format 2, where the indirect calls and jumps go: LEB128
//   count, and per instruction, by increasing offset, LEB128 (offset - previous offset) / 4 and the
//   signed LEB128 offset of the function it reaches (1: several functions).
// Title manifest (titles/<title id>_<version>.nxaotm, text): the modules one game
//   version ran, so its recipes can be found again for an export.
// Pack (.nxaotpack, the shared file of one game version):
//   PackHeader, then per module: u32 size and the module recipe as on disk.
#pragma once

#include "aot_cache_format.h"
#include "aot_profiler.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace NxCpu::Aot {

inline constexpr uint32_t kRecipeFormatVersion = 3;  // 1 (entries), 2 (monomorphic targets), 3 (bimorphic targets + hot PGO functions)

struct AotRecipeEntry {
    uint64_t module_offset = 0;
    // Fault::SiteId values. Only meaningful for the code generator version of the recipe.
    std::vector<uint32_t> checked_sites;

    bool operator==(const AotRecipeEntry& o) const {
        return module_offset == o.module_offset && checked_sites == o.checked_sites;
    }
};

// Where an indirect call or jump goes, for any code generator (see CallProfile)
struct AotRecipeTarget {
    uint64_t site_offset = 0;
    int64_t target_offset = kSeveralTargets;  // from the same module, whichever module the function is in
    int64_t secondary_offset = 0;             // optional 2nd target offset for bimorphic sites (0 = none)

    bool operator==(const AotRecipeTarget&) const = default;
};

struct AotRecipe {
    AotModuleKey key;
    CodegenId codegen_id = CodegenId::OwnSsaV1;
    uint16_t codegen_version = 0;
    std::vector<AotRecipeEntry> entries;  // sorted by module_offset, no duplicates
    std::vector<AotRecipeTarget> targets;  // sorted by site_offset, no duplicates
    std::vector<uint64_t> hot_offsets;     // sorted module_offsets promoted for PGO / Tier-3 optimization
};

// Adds the functions and targets of from to into, which wins when both know a target. Checked accesses are
// kept only when both come from the same code generator. True when into changed.
bool MergeRecipe(AotRecipe& into, const AotRecipe& from);

bool EncodeRecipe(const AotRecipe& recipe, std::vector<uint8_t>& out);
bool DecodeRecipe(const uint8_t* data, size_t size, AotRecipe& out);

bool ReadRecipeFile(const std::filesystem::path& path, AotRecipe& out);
bool WriteRecipeFile(const std::filesystem::path& path, const AotRecipe& recipe);

// File name of a module recipe, the same for every code generator and ABI
std::string RecipeFileName(const AotModuleKey& key);

struct AotRecipePack {
    uint64_t title_id = 0;
    std::string version;  // display version, at most 31 bytes
    std::vector<AotRecipe> modules;
};

bool EncodeRecipePack(const AotRecipePack& pack, std::vector<uint8_t>& out);
bool DecodeRecipePack(const uint8_t* data, size_t size, AotRecipePack& out);

struct AotTitleManifest {
    uint64_t title_id = 0;
    std::string version;
    std::vector<AotModuleKey> modules;
};

std::filesystem::path TitleManifestPath(const std::filesystem::path& cache_dir, uint64_t title_id, const std::string& version);
bool ReadTitleManifest(const std::filesystem::path& path, AotTitleManifest& out);
// Adds the modules to the manifest on disk. True when the file holds them all.
bool UpdateTitleManifest(const std::filesystem::path& cache_dir, const AotTitleManifest& manifest);
// The game versions with a manifest in the cache
std::vector<AotTitleManifest> ListTitleManifests(const std::filesystem::path& cache_dir);

// Writes the recipes of one game version to a pack. Returns the number of
// functions exported, 0 when there is nothing to export.
size_t ExportRecipePack(const std::filesystem::path& cache_dir, uint64_t title_id, const std::string& version,
                        const std::filesystem::path& pack_path);
inline constexpr int64_t kImportInvalid = -1;
inline constexpr int64_t kImportOtherTitle = -2;
// Merges a pack into the recipes of the cache. Returns the number of functions
// the cache did not have yet, kImportInvalid when the pack is not valid, or
// kImportOtherTitle, with nothing written, when expected_title_id is set and differs.
int64_t ImportRecipePack(const std::filesystem::path& cache_dir, const std::filesystem::path& pack_path,
                         AotRecipePack* info = nullptr, uint64_t expected_title_id = 0);

}  // namespace NxCpu::Aot
