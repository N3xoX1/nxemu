// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <unordered_set>

#include "yuzu_common/hex_util.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/settings.h"
#include <nxemu-module-spec/base.h>
#include "nxemu-os/os_settings_identifiers.h"
#include <nxemu-core/settings/identifiers.h>
#ifndef _WIN32
#include "yuzu_common/string_util.h"
#endif

#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/filesystem.h"
#include "core/file_sys/ips_layer.h"
#include "core/file_sys/code_mods.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/patch_sets.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs_cached.h"
#include "core/file_sys/vfs/vfs_layered.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/ns/language.h"
#include "core/hle/service/set/settings_server.h"
#include "core/loader/loader.h"
#include "core/loader/nso.h"
#include "loader_settings.h"
#include <common/json.h>
#include <nxemu-cpu/cpu_settings_identifiers.h>

extern IModuleSettings * g_settings;

namespace FileSys
{
namespace
{

constexpr u32 SINGLE_BYTE_MODULUS = 0x100;

constexpr std::array<const char *, 14> EXEFS_FILE_NAMES{
    "main",
    "main.npdm",
    "rtld",
    "sdk",
    "subsdk0",
    "subsdk1",
    "subsdk2",
    "subsdk3",
    "subsdk4",
    "subsdk5",
    "subsdk6",
    "subsdk7",
    "subsdk8",
    "subsdk9",
};

enum class TitleVersionFormat : u8
{
    ThreeElements, ///< vX.Y.Z
    FourElements,  ///< vX.Y.Z.W
};

std::string FormatTitleVersion(u32 version, TitleVersionFormat format = TitleVersionFormat::ThreeElements)
{
    std::array<u8, sizeof(u32)> bytes{};
    bytes[0] = static_cast<u8>(version % SINGLE_BYTE_MODULUS);
    for (std::size_t i = 1; i < bytes.size(); ++i)
    {
        version /= SINGLE_BYTE_MODULUS;
        bytes[i] = static_cast<u8>(version % SINGLE_BYTE_MODULUS);
    }

    if (format == TitleVersionFormat::FourElements)
    {
        return fmt::format("v{}.{}.{}.{}", bytes[3], bytes[2], bytes[1], bytes[0]);
    }
    return fmt::format("v{}.{}.{}", bytes[3], bytes[2], bytes[1]);
}

void AppendCommaIfNotEmpty(std::string & to, std::string_view with)
{
    if (!to.empty())
    {
        to += ", ";
    }
    to += with;
}

bool IsDirValidAndNonEmpty(const VirtualDir & dir)
{
    return dir != nullptr && (!dir->GetFiles().empty() || !dir->GetSubdirectories().empty());
}

bool IsVersionedUpdateDisabled(const std::vector<std::string> & disabled, uint32_t version)
{
    const std::string disabled_key = fmt::format("Update@{}", version);
    return std::find(disabled.cbegin(), disabled.cend(), disabled_key) != disabled.cend() ||
           std::find(disabled.cbegin(), disabled.cend(), "Update") != disabled.cend();
}

std::string GetUpdateDisplayVersion(const ManualContentProvider & manual_provider, uint64_t update_tid, uint32_t version)
{
    VirtualFile control = manual_provider.GetEntryForVersion(update_tid, LoaderContentRecordType::Control, version);
    if (control != nullptr)
    {
        const NCA nca(control);
        if (nca.GetStatus() == LoaderResultStatus::Success)
        {
            const VirtualFile romfs = nca.RomFS();
            if (romfs != nullptr)
            {
                const VirtualDir extracted = ExtractRomFS(romfs);
                if (extracted != nullptr)
                {
                    VirtualFile nacp_file = extracted->GetFile("control.nacp");
                    if (nacp_file == nullptr)
                    {
                        nacp_file = extracted->GetFile("Control.nacp");
                    }
                    if (nacp_file != nullptr)
                    {
                        const NACP nacp(nacp_file);
                        const char * version_string = nacp.GetVersionString();
                        if (version_string != nullptr && version_string[0] != '\0')
                        {
                            return version_string;
                        }
                    }
                }
            }
        }
    }
    return FormatTitleVersion(version);
}

VirtualDir FindSubdirectoryCaseless(const VirtualDir dir, std::string_view name)
{
#ifdef _WIN32
    return dir->GetSubdirectory(name);
#else
    const auto subdirs = dir->GetSubdirectories();
    for (const auto & subdir : subdirs)
    {
        std::string dir_name = Common::ToLower(subdir->GetName());
        if (dir_name == name)
        {
            return subdir;
        }
    }

    return nullptr;
#endif
}

bool EqualsIgnoreCase(std::string_view lhs, std::string_view rhs)
{
    if (lhs.size() != rhs.size())
    {
        return false;
    }
    for (size_t i = 0; i < lhs.size(); ++i)
    {
        if (std::tolower((unsigned char)lhs[i]) !=
            std::tolower((unsigned char)rhs[i]))
        {
            return false;
        }
    }
    return true;
}

void AddUniqueModPatchDir(std::vector<VirtualDir> & patch_dirs, std::unordered_set<std::string> & seen_names, const VirtualDir & dir)
{
    if (dir == nullptr)
    {
        return;
    }
    if (!seen_names.insert(dir->GetName()).second)
    {
        return;
    }
    patch_dirs.push_back(dir);
}

void AddLoadRootChildren(std::vector<VirtualDir> & patch_dirs, std::unordered_set<std::string> & seen_names, const VirtualDir & root)
{
    if (root == nullptr)
    {
        return;
    }

    const std::vector<VirtualDir> subdirs = root->GetSubdirectories();
    for (const VirtualDir & sub : subdirs)
    {
        if (sub == nullptr)
        {
            continue;
        }

        const std::string name = sub->GetName();
        if (EqualsIgnoreCase(name, "romfs") || EqualsIgnoreCase(name, "exefs") ||
            EqualsIgnoreCase(name, "cheats") || EqualsIgnoreCase(name, "romfs_ext") ||
            EqualsIgnoreCase(name, "manual_html"))
        {
            continue;
        }

        AddUniqueModPatchDir(patch_dirs, seen_names, sub);
    }
}

// The user's own mods: the load folder, then the game directories
void AddUserModPatchDirs(uint64_t title_id, const FileSystemController & fs_controller, std::vector<VirtualDir> & patch_dirs, std::unordered_set<std::string> & seen_names)
{
    AddLoadRootChildren(patch_dirs, seen_names, fs_controller.GetModificationLoadRoot(title_id));

    const std::vector<VirtualDir> mod_roots = fs_controller.GetGameDirectoryModificationLoadRoots(title_id);
    for (const VirtualDir & mod_root : mod_roots)
    {
        if (mod_root != nullptr &&
            (IsDirValidAndNonEmpty(FindSubdirectoryCaseless(mod_root, "romfs")) ||
             IsDirValidAndNonEmpty(FindSubdirectoryCaseless(mod_root, "exefs")) ||
             IsDirValidAndNonEmpty(FindSubdirectoryCaseless(mod_root, "cheats")) ||
             IsDirValidAndNonEmpty(FindSubdirectoryCaseless(mod_root, "romfs_ext"))))
        {
            AddUniqueModPatchDir(patch_dirs, seen_names, mod_root);
        }
        AddLoadRootChildren(patch_dirs, seen_names, mod_root);
    }
}

std::vector<VirtualDir> CollectModPatchDirs(uint64_t title_id, const FileSystemController & fs_controller, bool include_sdmc)
{
    std::vector<VirtualDir> patch_dirs;
    std::unordered_set<std::string> seen_names;

    AddUserModPatchDirs(title_id, fs_controller, patch_dirs, seen_names);

    // The mods that ship with NXEmu come last, so the user's own mod of the same name replaces one
    AddLoadRootChildren(patch_dirs, seen_names, fs_controller.GetBundledModificationLoadRoot(title_id));

    if (include_sdmc)
    {
        AddUniqueModPatchDir(patch_dirs, seen_names, fs_controller.GetSDMCModificationLoadRoot(title_id));
    }
    std::sort(patch_dirs.begin(), patch_dirs.end(), [](const VirtualDir & l, const VirtualDir & r) { return l->GetName() < r->GetName(); });
    return patch_dirs;
}

// The mod's mod.json, null without one or when it is not a JSON object
JsonValue ModJson(const VirtualDir & mod)
{
    const VirtualFile file = mod->GetFile("mod.json");
    if (file == nullptr)
    {
        return {};
    }
    const std::vector<u8> json = file->ReadAllBytes();
    JsonValue root;
    JsonReader reader;
    if (!reader.Parse(reinterpret_cast<const char *>(json.data()), reinterpret_cast<const char *>(json.data() + json.size()), root) || !root.isObject())
    {
        LOG_WARNING(Loader, "{}/mod.json could not be read", mod->GetName());
        return {};
    }
    return root;
}

bool IsOffByDefault(const VirtualDir & mod)
{
    const JsonValue root = ModJson(mod);
    const JsonValue enabled = root.isObject() ? root["enabled_by_default"] : JsonValue();
    return enabled.isBool() && !enabled.asBool();
}

// mod.json "shader_capture": "keep" or "off", ShaderCapture::Default without it or for another value
ShaderCapture ModShaderCapture(const VirtualDir & mod)
{
    const JsonValue root = ModJson(mod);
    const JsonValue capture = root.isObject() ? root["shader_capture"] : JsonValue();
    if (!capture.isString())
    {
        return ShaderCapture::Default;
    }
    if (capture.asString() == "keep")
    {
        return ShaderCapture::Keep;
    }
    if (capture.asString() == "off")
    {
        return ShaderCapture::Off;
    }
    LOG_WARNING(Loader, "{}/mod.json: unknown shader_capture {}", mod->GetName(), capture.asString());
    return ShaderCapture::Default;
}

// A string list of mod.json, comma-separated, empty without it
std::string ModList(const VirtualDir & mod, const char * key)
{
    const JsonValue root = ModJson(mod);
    const JsonValue list = root.isObject() ? root[key] : JsonValue();
    std::string text;
    if (list.isArray())
    {
        for (const JsonValue & value : list)
        {
            if (value.isString())
            {
                text += (text.empty() ? "" : ",") + value.asString();
            }
        }
    }
    return text;
}

// mod.json "kind": "translation", a mod whose files translate the game
bool IsTranslation(const VirtualDir & mod)
{
    const JsonValue root = ModJson(mod);
    return root.isObject() && root["kind"].isString() && root["kind"].asString() == "translation";
}

bool IsFix(const VirtualDir & mod)
{
    const JsonValue root = ModJson(mod);
    const JsonValue category = root.isObject() ? root["category"] : JsonValue();
    return category.isString() && category.asString() == "fix";
}

// mod.json "parameters": how the add-ons list names the mod's parameters, as JSON (Patch::param_labels)
std::string ParamLabels(const VirtualDir & mod)
{
    const JsonValue root = ModJson(mod);
    if (!root.isObject() || !root["parameters"].isObject())
    {
        return {};
    }
    return JsonStyledWriter().write(root["parameters"]);
}

// Mods of the title (user/NXDB load folder and bundled) that are off until the user turns them on
// (mod.json "enabled_by_default": false). A user mod of the same name overrides a bundled one.
std::vector<std::string> ModsOffByDefault(uint64_t title_id, const FileSystemController & fs_controller)
{
    std::vector<std::string> names;
    std::vector<VirtualDir> user_dirs;
    std::unordered_set<std::string> user_names;
    AddUserModPatchDirs(title_id, fs_controller, user_dirs, user_names);
    for (const VirtualDir & mod : user_dirs)
    {
        if (mod != nullptr && IsOffByDefault(mod))
        {
            names.push_back(mod->GetName());
        }
    }
    const VirtualDir bundled = fs_controller.GetBundledModificationLoadRoot(title_id);
    if (bundled != nullptr)
    {
        for (const VirtualDir & mod : bundled->GetSubdirectories())
        {
            if (mod != nullptr && user_names.count(mod->GetName()) == 0 && IsOffByDefault(mod))
            {
                names.push_back(mod->GetName());
            }
        }
    }
    return names;
}

const std::vector<std::string> & AddOnNames(const TitleIdStringListMap & addons, uint64_t title_id)
{
    static const std::vector<std::string> none;
    const TitleIdStringListMap::const_iterator itr = addons.find(title_id);
    return itr != addons.end() ? itr->second : none;
}

bool Contains(const std::vector<std::string> & names, const std::string & name)
{
    return std::find(names.begin(), names.end(), name) != names.end();
}

} // Anonymous namespace

std::vector<std::string> GetDisabledAddOns(uint64_t title_id, const FileSystemController & fs_controller)
{
    std::vector<std::string> disabled = AddOnNames(loaderSettings.disabled_addons, title_id);
    const std::vector<std::string> & enabled = AddOnNames(loaderSettings.enabled_addons, title_id);
    for (std::string & name : ModsOffByDefault(title_id, fs_controller))
    {
        if (!Contains(enabled, name) && !Contains(disabled, name))
        {
            disabled.push_back(std::move(name));
        }
    }
    return disabled;
}

bool IsAddOnDisabled(uint64_t title_id, const FileSystemController & fs_controller, const std::string & name)
{
    // Answered from the settings unless a mod folder of that name declares "enabled_by_default": false.
    if (Contains(AddOnNames(loaderSettings.disabled_addons, title_id), name))
    {
        return true;
    }
    if (Contains(AddOnNames(loaderSettings.enabled_addons, title_id), name))
    {
        return false;
    }
    if (const VirtualDir user_root = fs_controller.GetModificationLoadRoot(title_id); user_root != nullptr)
    {
        if (const VirtualDir mod = user_root->GetSubdirectory(name); mod != nullptr)
        {
            return IsOffByDefault(mod);
        }
    }
    if (const VirtualDir bundled = fs_controller.GetBundledModificationLoadRoot(title_id); bundled != nullptr)
    {
        if (const VirtualDir mod = bundled->GetSubdirectory(name); mod != nullptr)
        {
            return IsOffByDefault(mod);
        }
    }
    return false;
}

PatchSets::ParamValues GetAddOnParams(uint64_t title_id, const std::string & mod)
{
    PatchSets::ParamValues values;
    const std::string prefix = mod + "/";
    for (const std::string & entry : AddOnNames(loaderSettings.addon_params, title_id))
    {
        const size_t equals = entry.find('=', prefix.size());
        if (entry.starts_with(prefix) && equals != std::string::npos)
        {
            values.emplace_back(entry.substr(prefix.size(), equals - prefix.size()), entry.substr(equals + 1));
        }
    }
    return values;
}

void SetAddOnParam(uint64_t title_id, const std::string & mod, const std::string & param, const std::string & value)
{
    const std::string key = mod + "/" + param + "=";
    std::vector<std::string> entries = AddOnNames(loaderSettings.addon_params, title_id);
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const std::string & entry) { return entry.starts_with(key); }), entries.end());
    if (!value.empty())
    {
        entries.push_back(key + value);
    }
    SetLoaderAddOnParams(title_id, std::move(entries));
}

void SetDisabledAddOns(uint64_t title_id, const FileSystemController & fs_controller, std::vector<std::string> names)
{
    // Only what differs from the default is kept: a bundled mod that is off by default is stored when turned on
    std::vector<std::string> disabled;
    std::vector<std::string> enabled;
    const std::vector<std::string> off_by_default = ModsOffByDefault(title_id, fs_controller);
    for (std::string & name : names)
    {
        if (!Contains(off_by_default, name))
        {
            disabled.push_back(std::move(name));
        }
    }
    for (const std::string & name : off_by_default)
    {
        if (!Contains(names, name))
        {
            enabled.push_back(name);
        }
    }
    SetLoaderAddOns(title_id, std::move(disabled), std::move(enabled));
}

PatchManager::PatchManager(uint64_t title_id_, const FileSystemController & fs_controller_, const ContentProvider & content_provider_) :
    title_id{title_id_},
    fs_controller{fs_controller_},
    content_provider{content_provider_}
{
}

PatchManager::~PatchManager() = default;

uint64_t PatchManager::GetTitleID() const
{
    return title_id;
}

PatchManager::UpdateSelection PatchManager::SelectUpdate(
    LoaderContentRecordType type, bool apply_update, VirtualFile packed_update, u32 packed_version,
    const std::vector<std::string>& disabled) const
{
    if (!apply_update)
    {
        return {};
    }
    const auto update_tid = GetUpdateTitleID(title_id);
    if (const auto* manual = content_provider.GetManualContentProvider())
    {
        const auto versions = manual->ListUpdateVersions(update_tid);
        if (!versions.empty())
        {
            for (const auto& entry : versions)
            {
                if (!IsVersionedUpdateDisabled(disabled, entry.version))
                {
                    return {manual->GetEntryForVersion(update_tid, type, entry.version), entry.version, true};
                }
            }
            return {};
        }
    }
    if (auto file = content_provider.GetEntryRaw(update_tid, type))
    {
        const auto version = content_provider.GetEntryVersion(update_tid).value_or(0);
        return IsVersionedUpdateDisabled(disabled, version) ? UpdateSelection{} :
            UpdateSelection{std::move(file), version, true};
    }
    if (!packed_update)
    {
        return {};
    }
    return IsVersionedUpdateDisabled(disabled, packed_version) ? UpdateSelection{} :
        UpdateSelection{std::move(packed_update), packed_version, true};
}

VirtualDir PatchManager::PatchExeFS(VirtualDir exefs, bool apply_update,
                                   VirtualFile packed_update_raw, u32 packed_update_version) const
{
    LOG_INFO(Loader, "Patching ExeFS for title_id={:016X}", title_id);

    const auto disabled = GetDisabledAddOns(title_id, fs_controller);
    const auto selected = SelectUpdate(LoaderContentRecordType::Program, apply_update,
                                       std::move(packed_update_raw), packed_update_version, disabled);
    if (selected.selected && selected.file == nullptr)
    {
        LOG_ERROR(Loader, "Selected update {} is missing its program NCA", selected.version);
        return nullptr;
    }
    if (selected.file != nullptr)
    {
        const NCA update(selected.file);
        if ((update.GetStatus() != LoaderResultStatus::Success &&
             update.GetStatus() != LoaderResultStatus::ErrorMissingBKTRBaseRomFS) ||
            update.GetType() != NCAContentType::Program)
        {
            LOG_ERROR(Loader, "Selected update {} has an unreadable program NCA", selected.version);
            return nullptr;
        }

        const auto update_exefs = update.GetExeFS();
        if (update_exefs == nullptr)
        {
            if (update.HasExeFSSection())
            {
                LOG_ERROR(Loader, "Selected update {} has an unreadable ExeFS partition", selected.version);
                return nullptr;
            }
            // RomFS-only updates do not replace the executable. The base
            // ExeFS is still required; never boot an update-only sparse base.
            if (exefs == nullptr || !IsDirectoryExeFS(exefs))
            {
                LOG_ERROR(Loader, "Selected update {} and base have no usable ExeFS", selected.version);
                return nullptr;
            }
            LOG_INFO(Loader, "    ExeFS: Update ({}) does not replace base ExeFS", FormatTitleVersion(selected.version));
        }
        else
        {
            if (!IsDirectoryExeFS(update_exefs))
            {
                LOG_ERROR(Loader, "Selected update {} has an invalid ExeFS", selected.version);
                return nullptr;
            }
            LOG_INFO(Loader, "    ExeFS: Update ({}) applied successfully", FormatTitleVersion(selected.version));
            exefs = update_exefs;
        }
    }
    if (exefs == nullptr)
    {
        return nullptr;
    }

    // LayeredExeFS
    const std::vector<VirtualDir> patch_dirs = CollectModPatchDirs(title_id, fs_controller, true);
    std::vector<VirtualDir> layers;
    layers.reserve(patch_dirs.size() + 1);
    for (const VirtualDir & subdir : patch_dirs)
    {
        if (std::find(disabled.begin(), disabled.end(), subdir->GetName()) != disabled.end())
        {
            continue;
        }

        VirtualDir exefs_dir = FindSubdirectoryCaseless(subdir, "exefs");
        if (exefs_dir != nullptr)
        {
            layers.push_back(std::move(exefs_dir));
        }
    }
    layers.push_back(exefs);

    VirtualDir layered = LayeredVfsDirectory::MakeLayeredDirectory(std::move(layers));
    if (layered != nullptr)
    {
        LOG_INFO(Loader, "    ExeFS: LayeredExeFS patches applied successfully");
        exefs = std::move(layered);
    }

    if (Settings::values.dump_exefs)
    {
        LOG_INFO(Loader, "Dumping ExeFS for title_id={:016X}", title_id);
        const VirtualDir dump_dir = fs_controller.GetModificationDumpRoot(title_id);
        if (dump_dir != nullptr)
        {
            const VirtualDir exefs_dir = GetOrCreateDirectoryRelative(dump_dir, "/exefs");
            VfsRawCopyD(exefs, exefs_dir);
        }
    }

    return exefs;
}

std::vector<VirtualFile> PatchManager::CollectPatches(const std::vector<VirtualDir> & patch_dirs, const std::string & build_id) const
{
    const std::vector<std::string> disabled = GetDisabledAddOns(title_id, fs_controller);
    const auto nso_build_id = fmt::format("{:0<64}", build_id);

    std::vector<VirtualFile> out;
    out.reserve(patch_dirs.size());
    for (const auto & subdir : patch_dirs)
    {
        if (std::find(disabled.cbegin(), disabled.cend(), subdir->GetName()) != disabled.cend())
        {
            continue;
        }

        auto exefs_dir = FindSubdirectoryCaseless(subdir, "exefs");
        if (exefs_dir != nullptr)
        {
            for (const auto & file : exefs_dir->GetFiles())
            {
                if (file->GetExtension() == "ips")
                {
                    auto name = file->GetName();

                    const auto this_build_id = fmt::format("{:0<64}", name.substr(0, name.find('.')));
                    if (nso_build_id == this_build_id)
                    {
                        out.push_back(file);
                    }
                }
                else if (file->GetExtension() == "pchtxt")
                {
                    IPSwitchCompiler compiler{file};
                    if (!compiler.IsValid())
                    {
                        continue;
                    }
                    const auto this_build_id = Common::HexToString(compiler.GetBuildID());
                    if (nso_build_id == this_build_id)
                    {
                        out.push_back(file);
                    }
                }
            }
        }
    }

    return out;
}

std::vector<u8> PatchManager::PatchNSO(const std::vector<u8> & nso, const std::string & name) const
{
    if (nso.size() < sizeof(Loader::NSOHeader))
    {
        return nso;
    }

    Loader::NSOHeader header;
    std::memcpy(&header, nso.data(), sizeof(header));

    if (header.magic != Common::MakeMagic('N', 'S', 'O', '0'))
    {
        return nso;
    }

    const std::string build_id_raw = Common::HexToString(header.build_id);
    const std::string build_id = build_id_raw.substr(0, build_id_raw.find_last_not_of('0') + 1);

    if (Settings::values.dump_nso)
    {
        LOG_INFO(Loader, "Dumping NSO for name={}, build_id={}, title_id={:016X}", name, build_id, title_id);
        const VirtualDir dump_dir = fs_controller.GetModificationDumpRoot(title_id);
        if (dump_dir != nullptr)
        {
            const VirtualDir nso_dir = GetOrCreateDirectoryRelative(dump_dir, "/nso");
            const VirtualFile file = nso_dir->CreateFile(fmt::format("{}-{}.nso", name, build_id));

            file->Resize(nso.size());
            file->WriteBytes(nso);
        }
    }

    LOG_INFO(Loader, "Patching NSO for name={}, build_id={}", name, build_id);

    const std::vector<VirtualDir> patch_dirs = CollectModPatchDirs(title_id, fs_controller, false);
    const std::vector<VirtualFile> patches = CollectPatches(patch_dirs, build_id);

    std::vector<u8> out = nso;
    for (const VirtualFile & patch_file : patches)
    {
        if (patch_file->GetExtension() == "ips")
        {
            LOG_INFO(Loader, "    - Applying IPS patch from mod \"{}\"", patch_file->GetContainingDirectory()->GetParentDirectory()->GetName());
            const VirtualFile patched = PatchIPS(std::make_shared<VectorVfsFile>(out), patch_file);
            if (patched != nullptr)
            {
                out = patched->ReadAllBytes();            
            }
        }
        else if (patch_file->GetExtension() == "pchtxt")
        {
            LOG_INFO(Loader, "    - Applying IPSwitch patch from mod \"{}\"", patch_file->GetContainingDirectory()->GetParentDirectory()->GetName());
            const IPSwitchCompiler compiler{patch_file};
            const VirtualFile patched = compiler.Apply(std::make_shared<VectorVfsFile>(out));
            if (patched != nullptr)
            {            
                out = patched->ReadAllBytes();
            }
        }
    }

    if (out.size() < sizeof(Loader::NSOHeader))
    {
        return nso;
    }

    std::memcpy(out.data(), &header, sizeof(header));
    return out;
}

bool PatchManager::HasNSOPatch(const BuildID & build_id_, std::string_view name) const
{
    const auto build_id_raw = Common::HexToString(build_id_);
    const auto build_id = build_id_raw.substr(0, build_id_raw.find_last_not_of('0') + 1);

    LOG_INFO(Loader, "Querying NSO patch existence for build_id={}, name={}", build_id, name);

    const std::vector<VirtualDir> patch_dirs = CollectModPatchDirs(title_id, fs_controller, false);
    return !CollectPatches(patch_dirs, build_id).empty();
}

std::vector<PatchSets::File> PatchManager::CollectPatchSetFiles() const
{
    const std::vector<std::string> disabled = GetDisabledAddOns(title_id, fs_controller);
    std::vector<PatchSets::File> out;
    for (const VirtualDir & subdir : CollectModPatchDirs(title_id, fs_controller, false))
    {
        if (std::find(disabled.cbegin(), disabled.cend(), subdir->GetName()) != disabled.cend())
        {
            continue;
        }
        const VirtualDir exefs_dir = FindSubdirectoryCaseless(subdir, "exefs");
        if (exefs_dir == nullptr)
        {
            continue;
        }
        std::vector<VirtualFile> files = exefs_dir->GetFiles();
        std::sort(files.begin(), files.end(), [](const VirtualFile & l, const VirtualFile & r) { return l->GetName() < r->GetName(); });
        for (const VirtualFile & file : files)
        {
            if (file->GetExtension() == "nxpatch")
            {
                out.push_back({.file = file, .mod = subdir->GetName(), .values = GetAddOnParams(title_id, subdir->GetName())});
            }
        }
    }
    return out;
}

std::vector<VirtualFile> PatchManager::CollectCheatFiles(const BuildID & build_id) const
{
    if (std::all_of(build_id.begin(), build_id.end(), [](u8 byte) { return byte == 0; }))
    {
        return {};
    }
    const std::string filename = Common::HexToString(std::span{build_id}.first<8>()) + ".txt";
    const std::vector<std::string> disabled = GetDisabledAddOns(title_id, fs_controller);
    std::vector<VirtualFile> files;
    for (const VirtualDir & mod : CollectModPatchDirs(title_id, fs_controller, false))
    {
        if (std::find(disabled.begin(), disabled.end(), mod->GetName()) != disabled.end())
        {
            continue;
        }
        const VirtualDir directory = FindSubdirectoryCaseless(mod, "cheats");
        if (directory == nullptr)
        {
            continue;
        }
        VirtualFile match;
        for (const VirtualFile & file : directory->GetFiles())
        {
            if (EqualsIgnoreCase(file->GetName(), filename) &&
                (match == nullptr || file->GetName() < match->GetName()))
            {
                match = file;
            }
        }
        if (match != nullptr)
        {
            files.push_back(std::move(match));
        }
    }
    return files;
}

std::string PatchManager::HashEnabledCodeMods() const
{
    const std::vector<std::string> disabled = GetDisabledAddOns(title_id, fs_controller);
    std::vector<VirtualDir> code_dirs;
    std::vector<PatchSets::ParamValues> code_values;
    std::vector<ShaderCapture> code_captures;
    const auto add_mod = [&](const VirtualDir & mod) {
        const ShaderCapture capture = ModShaderCapture(mod);
        for (const char * name : {"exefs", "cheats"})
        {
            const VirtualDir dir = FindSubdirectoryCaseless(mod, name);
            if (IsDirValidAndNonEmpty(dir))
            {
                code_dirs.push_back(dir);
                code_values.push_back(GetAddOnParams(title_id, mod->GetName()));
                code_captures.push_back(capture);
            }
        }
    };
    for (const VirtualDir & mod : CollectModPatchDirs(title_id, fs_controller, false))
    {
        if (std::find(disabled.cbegin(), disabled.cend(), mod->GetName()) == disabled.cend())
        {
            add_mod(mod);
        }
    }
    const VirtualDir sdmc_mod_dir = fs_controller.GetSDMCModificationLoadRoot(title_id);
    if (sdmc_mod_dir != nullptr && std::find(disabled.cbegin(), disabled.cend(), "SDMC") == disabled.cend())
    {
        add_mod(sdmc_mod_dir);
    }
    return HashCodeMods(code_dirs, g_settings->GetBool(NXCpuSetting::NceEnabled), code_values, code_captures);
}

static void ApplyLayeredFS(VirtualFile & romfs, uint64_t title_id, LoaderContentRecordType type, const FileSystemController & fs_controller)
{
    if (type != LoaderContentRecordType::Program && type != LoaderContentRecordType::Data &&
        type != LoaderContentRecordType::HtmlDocument)
    {
        return;
    }

    const std::vector<std::string> disabled = GetDisabledAddOns(title_id, fs_controller);
    std::vector<VirtualDir> patch_dirs = CollectModPatchDirs(title_id, fs_controller, false);
    const VirtualDir sdmc_load_dir = fs_controller.GetSDMCModificationLoadRoot(title_id);
    if (sdmc_load_dir != nullptr &&
        std::find(disabled.cbegin(), disabled.cend(), "SDMC") == disabled.cend())
    {
        patch_dirs.push_back(sdmc_load_dir);
    }
    if (patch_dirs.empty())
    {
        return;
    }
    std::sort(patch_dirs.begin(), patch_dirs.end(),
              [](const VirtualDir & l, const VirtualDir & r) { return l->GetName() < r->GetName(); });

    std::vector<VirtualDir> layers;
    std::vector<VirtualDir> layers_ext;
    layers.reserve(patch_dirs.size() + 1);
    layers_ext.reserve(patch_dirs.size() + 1);
    for (const auto & subdir : patch_dirs)
    {
        if (std::find(disabled.cbegin(), disabled.cend(), subdir->GetName()) != disabled.cend())
        {
            continue;
        }

        auto romfs_dir = FindSubdirectoryCaseless(subdir, "romfs");
        if (romfs_dir != nullptr)
        {
            layers.emplace_back(std::make_shared<CachedVfsDirectory>(std::move(romfs_dir)));
        }

        auto ext_dir = FindSubdirectoryCaseless(subdir, "romfs_ext");
        if (ext_dir != nullptr)
        {
            layers_ext.emplace_back(std::make_shared<CachedVfsDirectory>(std::move(ext_dir)));
        }

        if (type == LoaderContentRecordType::HtmlDocument)
        {
            auto manual_dir = FindSubdirectoryCaseless(subdir, "manual_html");
            if (manual_dir != nullptr)
            {
                layers.emplace_back(std::make_shared<CachedVfsDirectory>(std::move(manual_dir)));
            }
        }
    }

    // When there are no layers to apply, return early as there is no need to rebuild the RomFS
    if (layers.empty() && layers_ext.empty())
    {
        return;
    }

    auto extracted = ExtractRomFS(romfs);
    if (extracted == nullptr)
    {
        return;
    }

    layers.emplace_back(std::move(extracted));

    auto layered = LayeredVfsDirectory::MakeLayeredDirectory(std::move(layers));
    if (layered == nullptr)
    {
        return;
    }

    auto layered_ext = LayeredVfsDirectory::MakeLayeredDirectory(std::move(layers_ext));

    auto packed = CreateRomFS(std::move(layered), std::move(layered_ext));
    if (packed == nullptr)
    {
        return;
    }

    LOG_INFO(Loader, "    RomFS: LayeredFS patches applied successfully");
    romfs = std::move(packed);
}

VirtualFile PatchManager::PatchRomFS(const NCA * base_nca, VirtualFile base_romfs, LoaderContentRecordType type, VirtualFile packed_update_raw, bool apply_layeredfs, bool apply_update, u32 packed_update_version) const
{
    const auto log_string = fmt::format("Patching RomFS for title_id={:016X}, type={:02X}", title_id, static_cast<u8>(type));
    if (type == LoaderContentRecordType::Program || type == LoaderContentRecordType::Data)
    {
        LOG_INFO(Loader, "{}", log_string);
    }
    else
    {
        LOG_DEBUG(Loader, "{}", log_string);
    }

    VirtualFile romfs = base_romfs;

    const auto disabled = GetDisabledAddOns(title_id, fs_controller);
    const auto selected = SelectUpdate(type, apply_update, std::move(packed_update_raw),
                                       packed_update_version, disabled);
    if (selected.file != nullptr && base_nca != nullptr)
    {
        const NCA patched(selected.file, base_nca);
        if (patched.GetStatus() == LoaderResultStatus::Success)
        {
            // A code-only update legitimately has no RomFS; retain the base data.
            if (patched.RomFS() != nullptr)
            {
                LOG_INFO(Loader, "    RomFS: Update ({}) applied successfully", FormatTitleVersion(selected.version));
                romfs = patched.RomFS();
            }
        }
        else
        {
            LOG_ERROR(Loader, "Cannot apply selected update {} to base RomFS", selected.version);
            return nullptr;
        }
    }

    if (apply_layeredfs)
    {
        ApplyLayeredFS(romfs, title_id, type, fs_controller);
    }

    return romfs;
}

std::vector<Patch> PatchManager::GetPatches(VirtualFile update_raw) const
{
    if (title_id == 0)
    {
        return {};
    }

    std::vector<Patch> out;

    // Game Updates
    const auto update_tid = GetUpdateTitleID(title_id);
    const std::vector<std::string> disabled = GetDisabledAddOns(title_id, fs_controller);
    const ManualContentProvider * manual_provider = content_provider.GetManualContentProvider();

    std::vector<Patch> update_patches;
    if (manual_provider != nullptr)
    {
        for (const auto & update_entry : manual_provider->ListUpdateVersions(update_tid))
        {
            update_patches.push_back({.enabled = !IsVersionedUpdateDisabled(disabled, update_entry.version),
                                      .name = "Update",
                                      .version = GetUpdateDisplayVersion(*manual_provider, update_tid, update_entry.version),
                                      .type = PatchType::Update,
                                      .program_id = title_id,
                                      .title_id = update_tid,
                                      .numeric_version = update_entry.version});
        }
    }

    if (update_patches.size() > 1)
    {
        bool found_enabled = false;
        for (auto & patch : update_patches)
        {
            if (!patch.enabled)
            {
                continue;
            }
            if (found_enabled)
            {
                patch.enabled = false;
            }
            else
            {
                found_enabled = true;
            }
        }
    }

    if (!update_patches.empty())
    {
        for (auto & patch : update_patches)
        {
            out.push_back(std::move(patch));
        }
    }
    else
    {
        PatchManager update{update_tid, fs_controller, content_provider};
        const auto metadata = update.GetControlMetadata();
        const auto & nacp = metadata.first;

        const bool update_disabled = std::find(disabled.cbegin(), disabled.cend(), "Update") != disabled.cend();
        Patch update_patch = {.enabled = !update_disabled,
                              .name = "Update",
                              .version = "",
                              .type = PatchType::Update,
                              .program_id = title_id,
                              .title_id = title_id};

        if (nacp != nullptr)
        {
            update_patch.version = nacp->GetVersionString();
            out.push_back(update_patch);
        }
        else if (content_provider.HasEntry(update_tid, LoaderContentRecordType::Program))
        {
            const auto meta_ver = content_provider.GetEntryVersion(update_tid);
            if (meta_ver.value_or(0) == 0)
            {
                out.push_back(update_patch);
            }
            else
            {
                update_patch.version = FormatTitleVersion(*meta_ver);
                update_patch.numeric_version = *meta_ver;
                out.push_back(update_patch);
            }
        }
        else if (update_raw != nullptr)
        {
            update_patch.version = "PACKED";
            out.push_back(update_patch);
        }
    }

    // General Mods (LayeredFS and IPS)
    for (const VirtualDir & mod : CollectModPatchDirs(title_id, fs_controller, false))
    {
        std::string types;
        bool replaces_romfs = false;

        std::vector<PatchSets::Param> patch_set_params;
        const auto exefs_dir = FindSubdirectoryCaseless(mod, "exefs");
        std::string mod_versions;
        if (IsDirValidAndNonEmpty(exefs_dir))
        {
            bool ips = false;
            bool ipswitch = false;
            bool patch_sets = false;
            std::string patch_set_versions;
            bool layeredfs = false;

            for (const auto & file : exefs_dir->GetFiles())
            {
                if (file->GetExtension() == "ips")
                {
                    ips = true;
                }
                else if (file->GetExtension() == "nxpatch")
                {
                    patch_sets = true;
                    if (patch_set_params.empty())
                    {
                        // Every file of a mod declares the same parameters, one per game version
                        patch_set_params = PatchSets::FileParams(file);
                    }
                    if (const std::string version = PatchSets::FileVersion(file); !version.empty())
                    {
                        AppendCommaIfNotEmpty(patch_set_versions, version);
                    }
                }
                else if (file->GetExtension() == "pchtxt")
                {
                    ipswitch = true;
                }
                else if (std::find(EXEFS_FILE_NAMES.begin(), EXEFS_FILE_NAMES.end(),
                                   file->GetName()) != EXEFS_FILE_NAMES.end())
                {
                    layeredfs = true;
                }
            }

            if (ips)
            {
                AppendCommaIfNotEmpty(types, "IPS");
            }
            if (ipswitch)
            {
                AppendCommaIfNotEmpty(types, "IPSwitch");
            }
            if (patch_sets)
            {
                mod_versions = patch_set_versions;
                // The game versions its files name, e.g. "Patch sets 1.0.0, 1.4.3"
                AppendCommaIfNotEmpty(types, patch_set_versions.empty() ? "Patch sets" : "Patch sets " + patch_set_versions);
            }
            if (layeredfs)
            {
                AppendCommaIfNotEmpty(types, "LayeredExeFS");
            }
        }
        if (IsDirValidAndNonEmpty(FindSubdirectoryCaseless(mod, "romfs")) ||
            IsDirValidAndNonEmpty(FindSubdirectoryCaseless(mod, "romfs_ext")))
        {
            AppendCommaIfNotEmpty(types, "LayeredFS");
            replaces_romfs = true;
        }
        const bool has_cheats = IsDirValidAndNonEmpty(FindSubdirectoryCaseless(mod, "cheats"));
        if (has_cheats)
        {
            AppendCommaIfNotEmpty(types, "Cheats");
        }

        if (types.empty())
        {
            continue;
        }

        const bool mod_disabled =
            std::find(disabled.begin(), disabled.end(), mod->GetName()) != disabled.end();
        Patch patch{.enabled = !mod_disabled,
                    .name = mod->GetName(),
                    .version = std::move(types),
                    .type = PatchType::Mod,
                    .program_id = title_id,
                    .title_id = title_id,
                    .replaces_romfs = replaces_romfs};
        patch.category = replaces_romfs ? "mod" : IsDirValidAndNonEmpty(exefs_dir) ? "patch" : has_cheats ? "cheat" : "mod";
        patch.fix = IsFix(mod);
        patch.keeps_shaders = ModShaderCapture(mod) == ShaderCapture::Keep;
        patch.tags = ModList(mod, "tags");
        patch.languages = ModList(mod, "languages");
        if (replaces_romfs && IsTranslation(mod))
        {
            patch.category = "translation";
        }
        patch.versions = mod_versions;
        if (IsDirValidAndNonEmpty(exefs_dir))
        {
            const PatchSets::ParamValues values = GetAddOnParams(title_id, mod->GetName());
            for (const PatchSets::Param & param : patch_set_params)
            {
                std::string chosen = param.default_value;
                for (const auto & [name, value] : values)
                {
                    if (name == param.name && std::find(param.values.begin(), param.values.end(), value) != param.values.end())
                    {
                        chosen = value;
                    }
                }
                std::string list;
                for (const std::string & value : param.values)
                {
                    list += (list.empty() ? "" : ",") + value;
                }
                patch.params += param.name + "=" + chosen + "|" + list + "|" + (param.live ? "1" : "0") + ";";
            }
            if (!patch.params.empty())
            {
                patch.param_labels = ParamLabels(mod);
            }
        }
        out.push_back(std::move(patch));
    }

    // SDMC mod directory (RomFS LayeredFS)
    const auto sdmc_mod_dir = fs_controller.GetSDMCModificationLoadRoot(title_id);
    if (sdmc_mod_dir != nullptr)
    {
        std::string types;
        bool replaces_romfs = false;
        if (IsDirValidAndNonEmpty(FindSubdirectoryCaseless(sdmc_mod_dir, "exefs")))
        {
            AppendCommaIfNotEmpty(types, "LayeredExeFS");
        }
        if (IsDirValidAndNonEmpty(FindSubdirectoryCaseless(sdmc_mod_dir, "romfs")) ||
            IsDirValidAndNonEmpty(FindSubdirectoryCaseless(sdmc_mod_dir, "romfs_ext")))
        {
            AppendCommaIfNotEmpty(types, "LayeredFS");
            replaces_romfs = true;
        }

        if (!types.empty())
        {
            const bool mod_disabled =
                std::find(disabled.begin(), disabled.end(), "SDMC") != disabled.end();
            out.push_back({.enabled = !mod_disabled,
                           .name = "SDMC",
                           .version = std::move(types),
                           .type = PatchType::Mod,
                           .program_id = title_id,
                           .title_id = title_id,
                           .replaces_romfs = replaces_romfs});
        }
    }

    // DLC
    const auto dlc_entries = content_provider.ListEntriesFilter(LoaderTitleType::AOC, LoaderContentRecordType::Data);
    std::vector<ContentProviderEntry> dlc_match;
    dlc_match.reserve(dlc_entries.size());
    std::copy_if(dlc_entries.begin(), dlc_entries.end(), std::back_inserter(dlc_match),
                 [this](const ContentProviderEntry & entry) {
                     const auto nca = content_provider.GetEntryNCA(entry);
                     return GetBaseTitleID(entry.titleID) == title_id && nca != nullptr &&
                            nca->GetStatus() == LoaderResultStatus::Success;
                 });
    if (!dlc_match.empty())
    {
        std::sort(dlc_match.begin(), dlc_match.end(),
                  [](const ContentProviderEntry & lhs, const ContentProviderEntry & rhs) {
                      return (lhs.titleID < rhs.titleID) ||
                             (lhs.titleID == rhs.titleID && lhs.type < rhs.type);
                  });

        std::string list;
        for (size_t i = 0; i < dlc_match.size() - 1; ++i)
        {
            list += fmt::format("{}, ", dlc_match[i].titleID & 0x7FF);
        }
        list += fmt::format("{}", dlc_match.back().titleID & 0x7FF);

        const bool dlc_disabled =
            std::find(disabled.begin(), disabled.end(), "DLC") != disabled.end();
        out.push_back({.enabled = !dlc_disabled,
                       .name = "DLC",
                       .version = std::move(list),
                       .type = PatchType::DLC,
                       .program_id = title_id,
                       .title_id = dlc_match.back().titleID});
    }

    return out;
}

std::optional<u32> PatchManager::GetGameVersion() const
{
    const auto update_tid = GetUpdateTitleID(title_id);
    if (content_provider.HasEntry(update_tid, LoaderContentRecordType::Program))
    {
        return content_provider.GetEntryVersion(update_tid);
    }

    return content_provider.GetEntryVersion(title_id);
}

PatchManager::Metadata PatchManager::GetControlMetadata() const
{
    const auto raw = content_provider.GetEntryRaw(title_id, LoaderContentRecordType::Control);
    if (raw == nullptr)
    {
        return {};
    }
    const auto base_control_nca = std::make_unique<NCA>(raw);
    if (base_control_nca == nullptr)
    {
        return {};
    }
    return ParseControlNCA(*base_control_nca);
}

PatchManager::Metadata PatchManager::ParseControlNCA(const NCA & nca) const
{
    const auto base_romfs = nca.RomFS();
    if (base_romfs == nullptr)
    {
        return {};
    }

    const auto patched = PatchRomFS(&nca, base_romfs, LoaderContentRecordType::Control);
    auto metadata = ParseControlRomFS(patched);
    if (!metadata.first && patched != base_romfs)
    {
        LOG_WARNING(Loader, "Invalid updated control metadata for {:016X}; using base metadata", title_id);
        return ParseControlRomFS(base_romfs);
    }
    return metadata;
}

std::array<const char *, 16> GetApplicationLanguagePriorityNames()
{
    // Get language code from settings
    const auto language_code = Service::Set::GetLanguageCodeFromIndex((uint32_t)loaderSettings.languageIndex);

    // Convert to application language and get priority list
    const auto application_language = Service::NS::ConvertToApplicationLanguage(language_code).value_or(Service::NS::ApplicationLanguage::AmericanEnglish);
    const auto language_priority_list = Service::NS::GetApplicationLanguagePriorityList(application_language);

    // Convert to language names
    auto priority_language_names = FileSys::LANGUAGE_NAMES; // Copy
    if (language_priority_list)
    {
        for (size_t i = 0; i < priority_language_names.size(); ++i)
        {
            // Relies on FileSys::LANGUAGE_NAMES being in the same order as
            // Service::NS::ApplicationLanguage
            const auto language_index = static_cast<u8>(language_priority_list->at(i));

            if (language_index < FileSys::LANGUAGE_NAMES.size())
            {
                priority_language_names[i] = FileSys::LANGUAGE_NAMES[language_index];
            }
            else
            {
                // Not a catastrophe, unlikely to happen
                LOG_WARNING(Loader, "Invalid language index {}", language_index);
            }
        }
    }
    return priority_language_names;
}

PatchManager::Metadata ParseControlRomFS(VirtualFile romfs)
{
    if (romfs == nullptr)
    {
        return {};
    }

    const auto extracted = ExtractRomFS(romfs);
    if (extracted == nullptr)
    {
        return {};
    }

    auto nacp_file = extracted->GetFile("control.nacp");
    if (nacp_file == nullptr)
    {
        nacp_file = extracted->GetFile("Control.nacp");
    }

    auto nacp = nacp_file == nullptr ? nullptr : std::make_unique<NACP>(nacp_file);
    if (nacp && !nacp->IsValid())
    {
        LOG_ERROR(Loader, "Invalid control.nacp: truncated file, unterminated string or invalid UTF-8");
        return {};
    }

    const auto priority_language_names = GetApplicationLanguagePriorityNames();

    // Get first matching icon
    VirtualFile icon_file;
    for (const auto & language : priority_language_names)
    {
        icon_file = extracted->GetFile(std::string("icon_").append(language).append(".dat"));
        if (icon_file != nullptr)
        {
            break;
        }
    }
        
    return {std::move(nacp), icon_file};
}
} // namespace FileSys
