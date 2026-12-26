// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "nxemu-module-spec/system_loader.h"
#include <cstdint>
#include "yuzu_video_core/shader_profile_hash.h"
#include "yuzu_video_core/shader_profile_context.h"
#include "yuzu_video_core/shader_profile_provenance.h"
#include <filesystem>
#include <memory>
#include <algorithm>

namespace VideoCommon::ShaderProfile
{
template <class T>
struct ReleaseInterface
{
    void operator()(T * p) const
    {
        if (p) p->Release();
    }
};
template <class T>
using InterfacePtr = std::unique_ptr<T, ReleaseInterface<T>>;

struct LoadedContentDescription {
    std::string context; // of this run, with its ExeFS patches and cheats
    std::string game_context; // of the game's own files; what provenance and profiles describe
    JsonValue provenance;
};
// Startup only. The loader supplies the selected version, including an older
// installed update. Enabled RomFS (LayeredFS) mods remain deliberately unidentified.
inline LoadedContentDescription DescribeLoadedContent(ISystemloader & loader, uint64_t title)
{
    try
    {
        ActiveProgramContent content;
        const bool identified = loader.GetActiveProgramContent(title, content);
        InterfacePtr<IFileSysNCA> base(content.base_program), update(content.update_program);
        if (!identified) return {};
        std::string base_part, update_part;
        const auto append = [&](IFileSysNCA * nca, std::string& part) {
            if (!nca) return false;
            InterfacePtr<IVirtualFile> file(nca->GetBaseFile());
            if (!file || file->GetSize() < 0xc00) return false;
            std::string header(0xc00, '\0');
            if (file->ReadBytes(reinterpret_cast<uint8_t *>(header.data()), header.size(), 0) != header.size()) return false;
            part = ContentPart(file->GetSize(), header);
            return true;
        };
        if (!append(base.get(), base_part)) return {};
        if (content.update_enabled && !append(update.get(), update_part)) return {};
        const JsonValue provenance = ContentProvenance(title, base_part, update_part,
            std::string(content.base_version, std::find(content.base_version, content.base_version + sizeof(content.base_version), '\0')),
            std::string(content.update_version, std::find(content.update_version, content.update_version + sizeof(content.update_version), '\0')),
            content.update_available, content.update_enabled);
        const std::string game_context = ContentContext(title, base_part, update_part);
        return {ModdedContext(game_context, content.code_mods), game_context, provenance};
    }
    catch (...)
    {
        return {};
    }
}
inline std::string LoadedContentIdentity(ISystemloader & loader, uint64_t title, const std::filesystem::path &) {
    return DescribeLoadedContent(loader, title).context;
}
// Local native code depends on the effective descriptor layout and driver. Guest recipes
// remain portable, including when a driver update changes descriptor indexing support.
inline std::string VulkanLayoutKey(bool bindless, uint32_t driver_id, uint32_t driver_version,
                                   std::string_view uuid, bool color_inputs = false)
{
    return ResourceSha256(std::string(bindless ? "global-1:" : "draw-1:") +
                          std::to_string(driver_id) + ":" + std::to_string(driver_version) +
                          ":" + std::string(uuid) + (color_inputs ? ":color-inputs-1" : ""));
}

inline std::string ImportIdentity(std::string_view profile_hash, std::string_view content,
                                  uint64_t title, uint32_t features, uint32_t cache_abi)
{
    if (content.empty()) return {};
    return ResourceSha256("nxshader-import-2:" + std::string(profile_hash) + ":" + std::string(content) + ":" +
                          std::to_string(title) + ":" + std::to_string(features) + ":" + std::to_string(cache_abi));
}
} // namespace VideoCommon::ShaderProfile
