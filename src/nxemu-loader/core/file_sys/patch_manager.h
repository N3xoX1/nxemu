// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <cstdint>
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/patch_sets.h"
#include "core/file_sys/vfs/vfs_types.h"

namespace Core {
class System;
}

class FileSystemController;

namespace FileSys {

class ContentProvider;
class NCA;
class NACP;

enum class PatchType { Update, DLC, Mod };

struct Patch {
    bool enabled;
    std::string name;
    std::string version;
    PatchType type;
    uint64_t program_id;
    uint64_t title_id;
    uint32_t numeric_version = 0;
    bool replaces_romfs = false; // a mod that layers files over the game's RomFS
    // Mods: mod.json "shader_capture": "keep", nothing in the mod changes a shader, not even its RomFS files (a
    // translation): the game's content stays identified and its shaders recorded (core/file_sys/code_mods.h)
    bool keeps_shaders = false;
    // Mods: mod.json "tags", what the mod does, comma-separated ("fps,aa"); for a translation, mod.json "languages"
    std::string tags;
    std::string languages;
    // Mods: what the mod holds, for the add-ons list: "patch" (code), "cheat" or "mod" (files)
    std::string category;
    // Mods: mod.json "category": "fix", a patch for a bug of the game, which the add-ons list keeps folded away
    bool fix = false;
    // Mods: the game versions its patch set files name (@version), comma-separated, empty when they name none
    std::string versions;
    // Mods: the parameters of its patch sets (core/file_sys/patch_sets.h), each "<name>=<value>|<value>,<value>...|<live 0 or 1>;"
    std::string params;
    // Mods with parameters: mod.json "parameters", how the add-ons list names them (JSON: per parameter a "label",
    // a string or an object of strings by language code, and a "unit")
    std::string param_labels;
};

// A centralized class to manage patches to games.
class PatchManager {
public:
    using BuildID = std::array<uint8_t, 0x20>;
    using Metadata = std::pair<std::unique_ptr<NACP>, VirtualFile>;

    explicit PatchManager(uint64_t title_id_, const FileSystemController& fs_controller_, const ContentProvider& content_provider_);
    ~PatchManager();

    [[nodiscard]] uint64_t GetTitleID() const;

    // Currently tracked ExeFS patches:
    // - Game Updates (unless apply_update is false: an NX archive picks its own update)
    // - LayeredExeFS
    [[nodiscard]] VirtualDir PatchExeFS(VirtualDir exefs, bool apply_update = true,
                                        VirtualFile packed_update_raw = nullptr, uint32_t packed_update_version = 0) const;

    // Currently tracked NSO patches:
    // - IPS
    // - IPSwitch
    [[nodiscard]] std::vector<uint8_t> PatchNSO(const std::vector<uint8_t>& nso,
                                           const std::string& name) const;

    // Checks to see if PatchNSO() will have any effect given the NSO's build ID.
    // Used to prevent expensive copies in NSO loader.
    [[nodiscard]] bool HasNSOPatch(const BuildID& build_id, std::string_view name) const;

    // The patch set files (exefs/*.nxpatch, core/file_sys/patch_sets.h) of the enabled mods, in mod order.
    // Each names the build id it is for; PatchSets keeps those of the module it patches.
    [[nodiscard]] std::vector<PatchSets::File> CollectPatchSetFiles() const;
    [[nodiscard]] std::vector<VirtualFile> CollectCheatFiles(const BuildID & build_id) const;

    // Hash of the ExeFS patches and cheats of the enabled mods, empty without any (core/file_sys/code_mods.h).
    [[nodiscard]] std::string HashEnabledCodeMods() const;

    // Currently tracked RomFS patches:
    // - Game Updates
    // - LayeredFS
    [[nodiscard]] VirtualFile PatchRomFS(const NCA* base_nca, VirtualFile base_romfs,
                                         LoaderContentRecordType type = LoaderContentRecordType::Program,
                                         VirtualFile packed_update_raw = nullptr,
                                         bool apply_layeredfs = true,
                                         bool apply_update = true, uint32_t packed_update_version = 0) const;

    // Returns a vector of patches
    [[nodiscard]] std::vector<Patch> GetPatches(VirtualFile update_raw = nullptr) const;

    // If the game update exists, returns the uint32_t version field in its Meta-type NCA. If that fails,
    // it will fallback to the Meta-type NCA of the base game. If that fails, the result will be
    // std::nullopt
    [[nodiscard]] std::optional<uint32_t> GetGameVersion() const;

    // Given title_id of the program, attempts to get the control data of the update and parse
    // it, falling back to the base control data.
    [[nodiscard]] Metadata GetControlMetadata() const;

    // Version of GetControlMetadata that takes an arbitrary NCA
    [[nodiscard]] Metadata ParseControlNCA(const NCA& nca) const;

private:
    struct UpdateSelection {
        VirtualFile file;
        uint32_t version{};
        bool selected{};
    };
    UpdateSelection SelectUpdate(LoaderContentRecordType type, bool apply_update,
                                 VirtualFile packed_update, uint32_t packed_version,
                                 const std::vector<std::string>& disabled) const;

    [[nodiscard]] std::vector<VirtualFile> CollectPatches(const std::vector<VirtualDir>& patch_dirs,
                                                          const std::string& build_id) const;

    uint64_t title_id;
    const FileSystemController& fs_controller;
    const ContentProvider& content_provider;
};

[[nodiscard]] PatchManager::Metadata ParseControlRomFS(VirtualFile romfs);

// The names of the title's add-ons that are off: those the user turned off, and the bundled mods that are off by
// default (mod.json "enabled_by_default": false) the user has not turned on
[[nodiscard]] std::vector<std::string> GetDisabledAddOns(uint64_t title_id, const FileSystemController& fs_controller);
// Whether one add-on is off, as GetDisabledAddOns gives it
[[nodiscard]] bool IsAddOnDisabled(uint64_t title_id, const FileSystemController& fs_controller, const std::string& name);
// Stores the add-ons that are off, as GetDisabledAddOns gives them
void SetDisabledAddOns(uint64_t title_id, const FileSystemController& fs_controller, std::vector<std::string> names);
// The values chosen for a mod's parameters
[[nodiscard]] PatchSets::ParamValues GetAddOnParams(uint64_t title_id, const std::string& mod);
// Stores the value chosen for a mod's parameter
void SetAddOnParam(uint64_t title_id, const std::string& mod, const std::string& param, const std::string& value);
/// Native NACP language names, ordered by the configured system language.
[[nodiscard]] std::array<const char*, 16> GetApplicationLanguagePriorityNames();

} // namespace FileSys
