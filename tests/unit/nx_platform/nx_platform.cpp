// SPDX-License-Identifier: GPL-2.0-or-later
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/loader/nx.h"
#include "loader_settings.h"
#include "nx_test_archive.h"
#include "system_loader.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
#include <yuzu_common/fs/path_util.h>

extern IModuleSettings * g_settings;

namespace
{
constexpr uint8_t Switch1Platform = 1;
constexpr uint8_t Switch2Platform = 2;
constexpr uint64_t Switch1Application = 0x0100000000010000;
constexpr uint64_t Switch2Application = 0x0400000000020000;
constexpr uint8_t Switch1Build = 0x11;
constexpr uint8_t Switch2Build = 0x22;
constexpr uint32_t AciOffset = 0x80;
constexpr uint32_t AcidOffset = 0x100;
constexpr uint32_t Rsa3072AcidMagic = 0x300;

void Check(bool value, const char * message)
{
    if (!value)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

class LoaderSection final : public IModuleSettings
{
public:
    std::string json;
    const char * GetString(const char *) const override
    {
        return "";
    }
    bool GetBool(const char *) const override
    {
        return false;
    }
    int32_t GetInt(const char *) const override
    {
        return 1;
    }
    float GetFloat(const char *) const override
    {
        return 0.0f;
    }
    void SetString(const char *, const char *) override
    {
    }
    void SetBool(const char *, bool) override
    {
    }
    void SetInt(const char *, int32_t) override
    {
    }
    void SetFloat(const char *, float) override
    {
    }
    void SetDefaultBool(const char *, bool) override
    {
    }
    void SetDefaultInt(const char *, int) override
    {
    }
    void SetDefaultFloat(const char *, float) override
    {
    }
    void SetDefaultString(const char *, const char *) override
    {
    }
    const char * GetSectionSettings(const char *) const override
    {
        return json.c_str();
    }
    void SetSectionSettings(const char *, const char *) override
    {
    }
    void RegisterCallback(const char *, SettingChangeCallback, void *) override
    {
    }
    void UnregisterCallback(const char *, SettingChangeCallback, void *) override
    {
    }
    void SetDebugSetting(const char *, bool) override
    {
    }
    bool DebugSettingsEnabled() const override
    {
        return false;
    }
    const char * GetGameSectionSettings(const char *) const override
    {
        return "{}";
    }
    void SetGameSectionSettings(const char *, const char *) override
    {
    }
    const char * GetGameSectionDefaults(const char *) const override
    {
        return "";
    }
};

class ReadOnlyBytes final : public FileSys::VectorVfsFile
{
public:
    explicit ReadOnlyBytes(std::vector<uint8_t> bytes) :
        VectorVfsFile(std::move(bytes))
    {
    }
    bool IsWritable() const override
    {
        return false;
    }
};

void Put32(std::vector<uint8_t> & bytes, size_t offset, uint32_t value)
{
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

std::vector<uint8_t> Npdm(uint64_t program_id)
{
    constexpr uint32_t AcidHeaderSize = 0x240 + Rsa3072AcidMagic - 0x200;
    constexpr uint32_t FileAccessControlSize = 0x2C;
    constexpr uint32_t AcidSize = AcidHeaderSize + FileAccessControlSize;
    constexpr size_t Acid = AcidOffset + Rsa3072AcidMagic - 0x200;
    std::vector<uint8_t> bytes(AcidOffset + AcidSize);
    std::memcpy(bytes.data(), "META", 4);
    Put32(bytes, 0x70, AciOffset);
    Put32(bytes, 0x74, 0x80);
    Put32(bytes, 0x78, AcidOffset);
    Put32(bytes, 0x7C, AcidSize);
    std::memcpy(bytes.data() + AciOffset, "ACI0", 4);
    std::memcpy(bytes.data() + AciOffset + 0x10, &program_id, sizeof(program_id));
    Put32(bytes, AciOffset + 0x20, 0x40);
    Put32(bytes, AciOffset + 0x24, 0x1C);
    Put32(bytes, AciOffset + 0x28, 0x60);
    Put32(bytes, AciOffset + 0x30, 0x60);
    std::memcpy(bytes.data() + AcidOffset + Rsa3072AcidMagic, "ACID", 4);
    Put32(bytes, Acid + 0x218, 0xFFFFFFFF);
    Put32(bytes, Acid + 0x21C, 0xFFFFFFFF);
    Put32(bytes, Acid + 0x220, AcidHeaderSize);
    Put32(bytes, Acid + 0x224, FileAccessControlSize);
    Put32(bytes, Acid + 0x228, AcidHeaderSize);
    Put32(bytes, Acid + 0x230, AcidHeaderSize);
    return bytes;
}

std::string ControlName(uint8_t build)
{
    return "Build " + std::to_string(build);
}

std::vector<uint8_t> Nacp(uint8_t build)
{
    constexpr size_t NacpSize = 0x4000;
    constexpr size_t LanguageCount = 16;
    constexpr size_t LanguageEntrySize = 0x300;
    const std::string name = ControlName(build);
    std::vector<uint8_t> bytes(NacpSize);
    for (size_t language = 0; language < LanguageCount; ++language)
    {
        std::copy(name.begin(), name.end(), bytes.begin() + language * LanguageEntrySize);
    }
    return bytes;
}

NxTest::Application Game(uint8_t platform, uint64_t id, uint8_t build, const char * title)
{
    NxTest::Application application;
    application.id = id;
    application.platform = platform;
    application.program_id = id;
    application.title = title;
    application.build_id.fill(build);
    std::vector<uint8_t> main(0x100);
    std::memcpy(main.data(), "NSO0", 4);
    std::fill(main.begin() + 64, main.begin() + 96, build);
    application.files.push_back({"exefs/main", main, {}});
    application.files.push_back({"exefs/main.npdm", Npdm(id), {}});
    application.files.push_back({"romfs/data.bin", std::vector<uint8_t>(100000, build), {}});
    application.nacp = Nacp(build);
    return application;
}

FileSys::VirtualFile Archive(const std::vector<NxTest::Application> & applications)
{
    std::ostringstream stream(std::ios::binary);
    Check(NxTest::Write(applications, stream), "test archive written");
    const std::string bytes = stream.str();
    return std::make_shared<ReadOnlyBytes>(std::vector<uint8_t>(bytes.begin(), bytes.end()));
}

void LoadSettings(LoaderSection & settings, const char * json)
{
    settings.json = json;
    SetupLoaderSetting();
}

uint8_t StartedBuild(const FileSys::VirtualFile & archive, uint64_t program_id, uint64_t expected_program)
{
    Loader::AppLoader_NX loader(archive, program_id);
    if (loader.GetStatus() != LoaderResultStatus::Success)
    {
        return 0;
    }
    uint64_t started = 0;
    Check(loader.ReadProgramId(started) == LoaderResultStatus::Success && started == expected_program, "the program asked for starts");
    std::array<uint8_t, 96> header{};
    const FileSys::VirtualFile main = loader.ExeFS() ? loader.ExeFS()->GetFile("main") : nullptr;
    Check(main != nullptr && main->Read(header.data(), header.size(), 0) == header.size(), "its main is read from the archive");
    FileSys::VirtualFile romfs;
    Check(loader.ReadRomFS(romfs) == LoaderResultStatus::Success && romfs != nullptr, "its RomFS is read from the archive");
    FileSys::NACP control;
    Check(loader.ReadControlData(control) == LoaderResultStatus::Success && control.GetApplicationName() == ControlName(header[64]), "its control data is read from the archive");
    return header[64];
}

bool InCatalog(const FileSys::VirtualFile & archive, uint64_t program_id, const char * title)
{
    const std::optional<Loader::AppLoader_NX::CatalogMetadata> metadata = Loader::AppLoader_NX::ReadCatalogMetadata(archive);
    if (!metadata)
    {
        return false;
    }
    Check(metadata->program == program_id && metadata->title == title, "the catalog reports the program that starts");
    return true;
}

class NoModules final : public ISystemModules
{
public:
    void SystemReady(IFunctionHooks &) override
    {
        std::abort();
    }
    void StartEmulation() override
    {
        std::abort();
    }
    void StopEmulation(bool) override
    {
    }
    bool IsValid() const override
    {
        return false;
    }
    ISystemloader & Systemloader() override
    {
        std::abort();
    }
    IOperatingSystem & OperatingSystem() override
    {
        std::abort();
    }
    IVideo & Video() override
    {
        std::abort();
    }
    ICpu & Cpu() override
    {
        std::abort();
    }
    IInput & Input() override
    {
        std::abort();
    }
    IAudio & Audio() override
    {
        std::abort();
    }
};

class ListedProgram final : public IGameListScanCallback
{
public:
    uint64_t program = 0;
    bool ScanStopRequested() override
    {
        return false;
    }
    void GameFound(const char *, IRomInfo * romInfo, bool) override
    {
        uint64_t found = 0;
        if (romInfo->ReadProgramId(found) == LoaderResultStatus::Success)
        {
            program = found;
        }
        romInfo->Release();
    }
    void ScanProgress(uint32_t, uint32_t) override
    {
    }
};

// Each call is a new start of the loader, which reads the game list cache the previous one saved.
uint64_t GameListProgram(const std::filesystem::path & games)
{
    NoModules modules;
    Systemloader systemloader(modules);
    Check(systemloader.Initialize(), "the loader starts");
    const std::string directory = games.string();
    const char * directories[] = {directory.c_str()};
    const bool scanSubfolders[] = {false};
    ListedProgram listed;
    Check(systemloader.ScanGameList(directories, scanSubfolders, 1, listed), "the game folder is scanned");
    return listed.program;
}

void WriteArchive(const std::filesystem::path & path, const std::vector<NxTest::Application> & applications)
{
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    Check(NxTest::Write(applications, stream), "test archive file written");
}
} // namespace

int main()
{
    LoaderSection settings;
    g_settings = &settings;
    const FileSys::VirtualFile switch1 = Archive({Game(Switch1Platform, Switch1Application, Switch1Build, "Switch 1 game")});
    const FileSys::VirtualFile switch2 = Archive({Game(Switch2Platform, Switch2Application, Switch2Build, "Switch 2 game")});
    const FileSys::VirtualFile same_id = Archive({Game(Switch1Platform, Switch2Application, Switch1Build, "Switch 1 build"), Game(Switch2Platform, Switch2Application, Switch2Build, "Switch 2 build")});
    const FileSys::VirtualFile both = Archive({Game(Switch1Platform, Switch1Application, Switch1Build, "Switch 1 game"), Game(Switch2Platform, Switch2Application, Switch2Build, "Switch 2 game")});

    LoadSettings(settings, "{}");
    Check(!loaderSettings.nxPlatform2Applications, "platform 2 is off by default");
    Check(StartedBuild(switch1, 0, Switch1Application) == Switch1Build, "off: a platform 1 archive starts");
    Check(InCatalog(switch1, Switch1Application, "Switch 1 game"), "off: the catalog reports a platform 1 archive");
    Check(StartedBuild(switch2, 0, Switch2Application) == 0, "off: a platform 2 archive does not start");
    Check(StartedBuild(switch2, Switch2Application, Switch2Application) == 0, "off: its program does not start when asked for");
    Check(!InCatalog(switch2, Switch2Application, "Switch 2 game"), "off: the catalog reports nothing for a platform 2 archive");
    Check(StartedBuild(same_id, Switch2Application, Switch2Application) == Switch1Build, "off: the platform 1 application of a shared ID starts");
    Check(StartedBuild(both, Switch2Application, Switch2Application) == 0, "off: the platform 2 application next to a platform 1 one does not start");

    LoadSettings(settings, "{\"NxPlatform2Applications\": true}");
    Check(loaderSettings.nxPlatform2Applications, "the setting is read from the loader section");
    Check(StartedBuild(switch1, 0, Switch1Application) == Switch1Build, "on: a platform 1 archive starts");
    Check(InCatalog(switch1, Switch1Application, "Switch 1 game"), "on: the catalog reports a platform 1 archive");
    Check(StartedBuild(switch2, 0, Switch2Application) == Switch2Build, "on: a platform 2 archive starts");
    Check(StartedBuild(switch2, Switch2Application, Switch2Application) == Switch2Build, "on: its program starts when asked for");
    Check(InCatalog(switch2, Switch2Application, "Switch 2 game"), "on: the catalog reports a platform 2 archive");
    Check(StartedBuild(same_id, 0, Switch2Application) == Switch1Build, "on: the platform 1 application of a shared ID still starts");
    Check(InCatalog(same_id, Switch2Application, "Switch 1 build"), "on: the catalog still reports the platform 1 application of a shared ID");
    Check(StartedBuild(both, 0, Switch1Application) == Switch1Build, "on: an archive with both platforms still starts its platform 1 application");
    Check(StartedBuild(both, Switch2Application, Switch2Application) == 0, "on: an archive with both platforms does not start its platform 2 application");

    const std::filesystem::path user = std::filesystem::temp_directory_path() / "nxemu_test_nx_platform";
    const std::filesystem::path games = user / "games";
    std::filesystem::remove_all(user);
    std::filesystem::create_directories(games);
    Common::FS::SetAppDirectory(user.string());
    WriteArchive(games / "switch2.nx", {Game(Switch2Platform, Switch2Application, Switch2Build, "Switch 2 game")});
    LoadSettings(settings, "{}");
    Check(GameListProgram(games) == 0, "game list, off: a platform 2 archive has no program");
    LoadSettings(settings, "{\"NxPlatform2Applications\": true}");
    Check(GameListProgram(games) == Switch2Application, "game list, turned on after a scan with it off: the platform 2 program is read");
    LoadSettings(settings, "{}");
    Check(GameListProgram(games) == 0, "game list, turned off after a scan with it on: the platform 2 program is gone");
    std::filesystem::remove_all(user);

    std::puts("PASS: platform 2 applications of a .nx start and are in the catalog and game list only with the setting on; platform 1 ones, and archives that hold one, are unchanged");
    return 0;
}
