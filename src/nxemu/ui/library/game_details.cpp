#include "game_details.h"
#include "interface_language.h"
#include "rom_properties.h"
#include <algorithm>
#include <common/json.h>
#include <common/std_string.h>
#include <cstring>
#include <filesystem>
#include <nxemu-module-spec/system_loader.h>
#include <yuzu_common/fs/filesystem_interfaces.h>
#include <yuzu_common/fs/fs_util.h>
#include <yuzu_common/fs/path_util.h>
#include <common/uuid.h>

namespace
{
std::string TitleDirectoryName(uint64_t programId, bool upperCase)
{
    return stdstr_f(upperCase ? "%016llX" : "%016llx", static_cast<unsigned long long>(programId));
}

// Text of a fixed-size field, which has no terminator when it is full.
template <size_t Size>
std::string FieldText(const char (&field)[Size])
{
    const void * const end = std::memchr(field, 0, Size);
    return std::string(field, end != nullptr ? static_cast<const char *>(end) - field : Size);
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
    const std::string language = InterfaceLanguage::Code();
    for (const GamePatchInfo & patch : patches)
    {
        std::vector<GameAddOnParam> params = GameDetailsReader::ParseParams(patch.params);
        GameDetailsReader::ApplyParamLabels(params, patch.param_labels, language);
        GameAddOn addOn{KindOf(patch.type), patch.key[0] != '\0' ? patch.key : patch.name, patch.name, patch.version, patch.enabled, patch.category,
                        std::move(params), patch.fix};
        addOn.tags = FieldText(patch.tags);
        addOn.languages = FieldText(patch.languages);
        std::string versions = FieldText(patch.versions);
        for (size_t start = 0; !versions.empty();)
        {
            const size_t comma = versions.find(',', start);
            std::string version = versions.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            version.erase(0, version.find_first_not_of(' '));
            if (!version.empty())
            {
                addOn.versions.push_back(version);
            }
            if (comma == std::string::npos)
            {
                break;
            }
            start = comma + 1;
        }
        details.addOns.push_back(std::move(addOn));
    }

    return details;
}

std::vector<GameAddOnParam> GameDetailsReader::ParseParams(const std::string & text)
{
    // "<name>=<value>|<value>,<value>...|<live>;" each
    std::vector<GameAddOnParam> params;
    size_t start = 0;
    for (size_t end; (end = text.find(';', start)) != std::string::npos; start = end + 1)
    {
        const std::string entry = text.substr(start, end - start);
        const size_t equals = entry.find('='), bar = entry.find('|'), last = entry.rfind('|');
        if (equals == std::string::npos || bar == std::string::npos || last == bar || equals > bar)
        {
            continue;
        }
        GameAddOnParam param{entry.substr(0, equals), entry.substr(equals + 1, bar - equals - 1), {}, entry.substr(last + 1) == "1"};
        const std::string list = entry.substr(bar + 1, last - bar - 1);
        size_t from = 0;
        for (size_t comma; (comma = list.find(',', from)) != std::string::npos; from = comma + 1)
        {
            param.values.push_back(list.substr(from, comma - from));
        }
        param.values.push_back(list.substr(from));
        params.push_back(std::move(param));
    }
    return params;
}

namespace
{
// A label: a string, or an object of strings by language code. The language itself ("pt_BR"), its base language
// ("pt"), then English, then any.
std::string LabelText(const JsonValue & label, const std::string & language)
{
    if (label.isString())
    {
        return label.asString();
    }
    if (!label.isObject())
    {
        return {};
    }
    const std::string base = language.substr(0, language.find_first_of("_-"));
    for (const std::string & code : {language, base, std::string("en")})
    {
        if (!code.empty() && label.isMember(code) && label[code].isString())
        {
            return label[code].asString();
        }
    }
    for (const std::string & code : label.GetMemberNames())
    {
        if (label[code].isString())
        {
            return label[code].asString();
        }
    }
    return {};
}
} // namespace

void GameDetailsReader::ApplyParamLabels(std::vector<GameAddOnParam> & params, const std::string & json, const std::string & language)
{
    JsonValue root;
    JsonReader reader;
    if (json.empty() || !reader.Parse(json.data(), json.data() + json.size(), root) || !root.isObject())
    {
        return;
    }
    for (GameAddOnParam & param : params)
    {
        if (!root.isMember(param.name) || !root[param.name].isObject())
        {
            continue;
        }
        const JsonValue & entry = root[param.name];
        param.label = LabelText(entry["label"], language);
        param.unit = entry["unit"].isString() ? entry["unit"].asString() : std::string();
    }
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
