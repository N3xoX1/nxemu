#include "game_details.h"
#include "rom_properties.h"
#include <algorithm>
#include <common/std_string.h>
#include <filesystem>
#include <nxemu-module-spec/system_loader.h>
#include <yuzu_common/fs/filesystem_interfaces.h>
#include <yuzu_common/fs/fs_util.h>
#include <yuzu_common/fs/path_util.h>
#include <yuzu_common/uuid.h>

namespace
{
std::string TitleDirectoryName(uint64_t programId, bool upperCase)
{
    return stdstr_f(upperCase ? "%016llX" : "%016llx", static_cast<unsigned long long>(programId));
}

std::string ExistingDirectory(const std::filesystem::path & directory)
{
    std::error_code error;
    return std::filesystem::is_directory(directory, error) ? Common::FS::PathToUTF8String(directory) : std::string();
}

GameAddOn::Kind KindOf(GamePatchType type)
{
    switch (type)
    {
    case GamePatchType::Update: return GameAddOn::Kind::Update;
    case GamePatchType::AddOnContent: return GameAddOn::Kind::AddOnContent;
    default: return GameAddOn::Kind::Mod;
    }
}
} // namespace

std::string GameDetailsReader::SaveDirectory(uint64_t programId, const uint8_t * userId)
{
    if (programId == 0)
    {
        return {};
    }
    const std::filesystem::path saves = Common::FS::GetYuzuPath(Common::FS::YuzuPath::NANDDir) / "user/save";
    const std::filesystem::path users = saves / "0000000000000000";
    const std::string title = TitleDirectoryName(programId, true);
    if (userId != nullptr)
    {
        Common::UUID uuid;
        std::copy_n(userId, uuid.uuid.size(), uuid.uuid.begin());
        if (const std::string account = ExistingDirectory(saves / "account" / uuid.RawString() / title / "0"); !account.empty())
        {
            return account;
        }

        // The legacy path prints the two UUID halves in reverse byte order.
        uint64_t low = 0;
        uint64_t high = 0;
        for (int i = 7; i >= 0; i--)
        {
            low = (low << 8) | userId[i];
            high = (high << 8) | userId[8 + i];
        }
        const std::string legacyUser = stdstr_f("%016llX%016llX", static_cast<unsigned long long>(high), static_cast<unsigned long long>(low));
        const std::filesystem::path account = users / legacyUser / title;
        if (const std::string existing = ExistingDirectory(account); !existing.empty())
        {
            return existing;
        }
        if (const std::string device = ExistingDirectory(saves / "device" / title / "0"); !device.empty())
        {
            return device;
        }
        if (const std::string device = ExistingDirectory(users / "00000000000000000000000000000000" / title); !device.empty())
        {
            return device;
        }
        return Common::FS::PathToUTF8String(account);
    }

    std::error_code error;
    for (std::filesystem::directory_iterator user(users, error), end; !error && user != end; user.increment(error))
    {
        if (const std::string directory = ExistingDirectory(user->path() / title); !directory.empty())
        {
            return directory;
        }
    }
    return {};
}

std::string GameDetailsReader::CacheDirectory(uint64_t programId)
{
    return programId == 0 ? std::string() : Common::FS::PathToUTF8String(Common::FS::GetYuzuPath(Common::FS::YuzuPath::ShaderDir) / TitleDirectoryName(programId, false));
}

std::string GameDetailsReader::ModDirectory(uint64_t programId)
{
    return programId == 0 ? std::string() : Common::FS::PathToUTF8String(Common::FS::GetYuzuPath(Common::FS::YuzuPath::LoadDir) / TitleDirectoryName(programId, true));
}

GameDetails GameDetailsReader::Read(ISystemloader & loader, const std::string & path)
{
    GameDetails details;
    details.path = path;
    IRomInfoPtr info(loader.RomInfo(path.c_str(), 0, 0));
    uint64_t programId = 0;
    if (!info || info->GetFileType() == LoaderFileType::Unknown || info->GetFileType() == LoaderFileType::Error ||
        info->ReadProgramId(programId) != LoaderResultStatus::Success || programId == 0)
    {
        return details;
    }
    details.programId = programId;
    details.version = RomProperties::Version(*info);

    loader.ManualContentProvider().ClearAllEntries();
    info->PrepareManualContent();
    std::vector<GamePatchInfo> patches(info->GetGamePatches(nullptr, 0));
    patches.resize(info->GetGamePatches(patches.data(), static_cast<uint32_t>(patches.size())));
    // The details view only needs the copied patch metadata. NX entries hold
    // the archive session and its shared lock until the provider releases them.
    loader.ManualContentProvider().ClearAllEntries();
    for (const GamePatchInfo & patch : patches)
    {
        details.addOns.push_back({KindOf(patch.type), patch.key[0] != '\0' ? patch.key : patch.name, patch.name, patch.version, patch.enabled});
    }

    return details;
}

std::vector<std::string> GameDetailsReader::DisabledAfterToggle(const GameDetails & details, size_t index)
{
    std::vector<std::string> disabled;
    if (index >= details.addOns.size())
    {
        return disabled;
    }
    const GameAddOn & toggled = details.addOns[index];
    const bool enabling = !toggled.enabled;
    for (size_t i = 0; i < details.addOns.size(); i++)
    {
        const GameAddOn & addOn = details.addOns[i];
        bool enabled = i == index ? enabling : addOn.enabled;
        if (i != index && enabling && toggled.kind == GameAddOn::Kind::Update && addOn.kind == GameAddOn::Kind::Update)
        {
            enabled = false;
        }
        if (!enabled)
        {
            disabled.push_back(addOn.key);
        }
    }
    return disabled;
}
