#pragma once
#include <nxemu-module-spec/system_loader.h>
#include <memory>
#include <string>
#include <vector>
#include "core/file_sys/vfs/vfs_types.h"
#include "core/file_sys/patch_sets.h"
#include "core/file_sys/registered_cache.h"

class FileSystemController;
struct GameDirectory;

namespace Loader
{
class FunctionHooks;
}

namespace FileSys
{
class ContentProvider;
}

class Systemloader :
    public ISystemloader
{
public:
    Systemloader(ISystemModules & modules);
    ~Systemloader();

    FileSys::ContentProvider & GetContentProvider();
    FileSys::VirtualFilesystem GetFilesystem();
    ::FileSystemController & GetFileSystemController();
    const Loader::FunctionHooks & GetFunctionHooks() const;
    // The folders in the game directories named for the title id, which hold its mods
    std::vector<std::string> ModFolders(uint64_t titleId);
    std::vector<std::string> GameDirectoryAddOnFiles(uint64_t baseProgramId);
    void RegisterContentProvider(FileSys::ContentProviderUnionSlot slot, FileSys::ContentProvider* provider);

    IRomInfo * CachedGameInfo(const char * path);
    void SetProcessID(uint64_t processID);
    void SetTitleID(uint64_t titleID);
    void SetCheatTarget(uint64_t title_id, uint64_t process_id, const std::array<uint8_t, 32> & build_id,
                        uint64_t main_address, uint64_t main_size);
    
    //ISystemloader
    bool Initialize() override;
    uint32_t GetSupportedGameExtensions(const char ** extensions, uint32_t maxCount) const override;
    bool LoadRom(const char * fileName, uint64_t program_id, int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type) override;
    bool PrepareRom(const char * fileName, uint64_t program_id, int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type) override;
    bool StartPreparedRom() override;
    void CancelPrepareRom() override;
    bool PrepareRomCancelled() const;
    IRomInfo * RomInfo(const char * fileName, uint64_t programId, uint64_t programIndex) override;
    IRomInfo * FileRomInfo(IVirtualFile * file, uint64_t programId, uint64_t programIndex) override;
    IRomInfo * LoadedRomInfo() override;
    bool ScanGameList(const char * const * gameDirs, const bool * scanSubfolders, uint32_t gameDirCount, IGameListScanCallback & callback) override;
    bool ScanGameFiles(const GameFileEntry * files, uint32_t fileCount, IGameListScanCallback & callback) override;

    IFileSystemController & FileSystemController() override;
    IContentProvider & ContentProvider() override;
    IFilesystem & Filesystem() override;
    IVirtualFile * SynthesizeSystemArchive(const uint64_t title_id) override;
    IVirtualFile * CreateMemoryFile(const uint8_t * data, uint64_t size, const char * name) override;
    uint32_t GetContentProviderEntriesCount(bool useTitleType, LoaderTitleType titleType, bool useContentRecordType, LoaderContentRecordType contentRecordType, bool useTitleId, unsigned long long titleId) override;
    uint32_t GetContentProviderEntries(bool useTitleType, LoaderTitleType titleType, bool useContentRecordType, LoaderContentRecordType contentRecordType, bool useTitleId, unsigned long long titleId, ContentProviderEntry * entries, uint32_t entryCount) override;
    IFileSysNCA * GetContentProviderEntry(uint64_t title_id, LoaderContentRecordType type) override;
    IFileSysNACP * ReadControlData() override;
    IFileSysNACP * GetPMControlMetadata(uint64_t programID) override;
    IManualContentProvider & ManualContentProvider() override;
    uint32_t GetInstalledFirmwareDisplayVersion(char * buffer, uint32_t buffer_size) const override;
    uint32_t GetGameCardFirmwareUpdate(const char * utf8_path, char * versionBuffer, uint32_t versionBufferSize) const override;
    FirmwareInstallStatus InstallFirmwarePackage(const char * utf8_path, IFirmwareInstallObserver * observer, char * versionBuffer,
                                                 uint32_t versionBufferSize) override;
    void SetDisabledAddons(uint64_t program_id, const char * const * names, uint32_t count) override;
    bool IsAddonDisabled(uint64_t program_id, const char * name) const override;
    void SetAddonParameter(uint64_t program_id, const char * mod, const char * param, const char * value) override;

    // The bindings of the patch sets a loaded module of the application applied: applied to the operating system
    // now, and again when the user changes a live parameter of the running game
    void ApplyPatchBindings(uint64_t program_id, const std::vector<FileSys::PatchSets::Binding> & bindings);
    LoaderResultStatus GetPMControlData(uint64_t program_id, uint8_t * buffer,
                                       uint32_t buffer_size, uint32_t & actual_size) override;

    void GetBackingReadTraffic(StorageReadTraffic* out) const override;
    bool GetActiveProgramContent(uint64_t program_id, ActiveProgramContent & out) override;
    bool ReloadCheats() override;
    bool SetCheatEnabled(uint32_t id, bool enabled) override;
    void OnHookedCall(uint32_t index, uint64_t * arguments) override;

private:
    bool LoadCheats(bool reload);
    Systemloader() = delete;
    Systemloader(const Systemloader &) = delete;
    Systemloader & operator=(const Systemloader &) = delete;

    struct Impl;
    std::unique_ptr<Impl> impl;
};
