// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <common/sha256.h>

#include "core/file_sys/patch_sets.h"
#include "core/file_sys/vfs/vfs.h"

namespace FileSys {

// mod.json "shader_capture": whether the game's shaders are still recorded while the mod is enabled. Shaders recorded
// under a mod that changes them would be shared as the game's own, so such a mod moves the run to a context of its
// own (shader_profile_context.h ModdedContext), where nothing is recorded.
enum class ShaderCapture {
    Default, // the mod's files decide: replaced code modules (exefs main, subsdk...), patch set files that say
             // @changes_shaders and RomFS files stop the recording; cheats and other code patches (a frame rate, a
             // timing fix) keep it
    Keep,    // "keep": nothing in the mod changes a shader (a translation, cheats): recording stays on
    Off,     // "off": the mod changes the game's graphics: recording stops while it is enabled
};

// Whether a code mod file changes the game's shaders when its mod leaves it to the file (ShaderCapture::Default)
inline bool FileChangesShaders(const VirtualFile & file)
{
    const std::string & name = file->GetName();
    if (name == "main" || name == "rtld" || name == "sdk" || name.starts_with("subsdk"))
    {
        return true; // a whole module replaced: anything may differ
    }
    return file->GetExtension() == "nxpatch" && PatchSets::FileChangesShaders(file);
}

// Hash of the files that change the game's shaders in the given exefs and cheats folders of the enabled mods, in the
// order given, or empty without any: an empty hash keeps the run in the game's own shader context. captures: each
// folder's mod.json "shader_capture" (none: ShaderCapture::Default). It follows what the files hold, so an updated
// mod hashes differently under the same name, and what else decides which patch sets apply: their switches, and
// native_code, as PatchSets leaves out sets the host cannot run.
// values: the parameter values chosen for each folder's mod, which turn sets on or off (none: the defaults).
inline std::string HashCodeMods(const std::vector<VirtualDir> & code_dirs, bool native_code = false,
                                const std::vector<PatchSets::ParamValues> & values = {},
                                const std::vector<ShaderCapture> & captures = {})
{
    std::string description;
    bool has_patch_sets = false;
    for (size_t index = 0; index < code_dirs.size(); index++)
    {
        const VirtualDir & dir = code_dirs[index];
        const ShaderCapture capture = index < captures.size() ? captures[index] : ShaderCapture::Default;
        if (capture == ShaderCapture::Keep)
        {
            continue;
        }
        std::vector<VirtualFile> files = dir->GetFiles();
        std::sort(files.begin(), files.end(), [](const VirtualFile & l, const VirtualFile & r) { return l->GetName() < r->GetName(); });
        for (const VirtualFile & file : files)
        {
            if (capture == ShaderCapture::Default && !FileChangesShaders(file))
            {
                continue; // the game's shaders stay as they are: recording stays on
            }
            const std::vector<uint8_t> bytes = file->ReadAllBytes();
            description += dir->GetName() + "/" + file->GetName() + ":" + sha256(std::string(bytes.begin(), bytes.end())) + "\n";
            if (file->GetExtension() == "nxpatch")
            {
                has_patch_sets = true;
                description += PatchSets::FileSetSwitches(file, index < values.size() ? values[index] : PatchSets::ParamValues{});
            }
        }
    }
    if (has_patch_sets && native_code)
    {
        description += "native code\n";
    }
    return description.empty() ? std::string{} : sha256(description);
}

} // namespace FileSys
