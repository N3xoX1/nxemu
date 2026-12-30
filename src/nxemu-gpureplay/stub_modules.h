// SPDX-License-Identifier: GPL-2.0-or-later
// Do-nothing implementations of the module interfaces the video module may call.
// The replayer overrides the few it needs. Generated from nxemu-module-spec.

#pragma once

#include <cstdlib>
#include <nxemu-module-spec/base.h>
#include <nxemu-module-spec/cpu.h>
#include <nxemu-module-spec/operating_system.h>
#include <nxemu-module-spec/system_loader.h>
#include <nxemu-module-spec/video.h>

struct StubOperatingSystem : public IOperatingSystem
{
    bool SaveState(const char *, char *, uint32_t) override { return false; }
    bool LoadState(const char *, char *, uint32_t) override { return false; }
    bool Initialize() override { return {}; }
    void StartEmulationThread(EmulationPrepareCallback prepare, void * userData) override {}
    void ShutDown() override {}
    bool IsShuttingDown() const override { return {}; }
    bool IsPoweredOn() const override { return {}; }
    void ShutdownMainProcess() override {}
    bool SetupCurrentProcess(uint64_t codeSize, const IProgramMetadata & metaData, uint64_t aslr_space_start, uint64_t & baseAddress, uint64_t & processID, bool is_hbl) override { return {}; }
    IKernelProcess * CurrentProcess() override { return {}; }
    void StartApplicationProcess(int32_t priority, int64_t stackSize, uint32_t version, StorageId baseGameStorageId, StorageId updateStorageId, uint8_t * nacpData, uint32_t nacpDataLen) override {}
    bool LoadModule(const IModuleInfo & module, uint64_t baseAddress) override { return {}; }
    IDeviceMemory & DeviceMemory() override { std::abort(); }
    void GatherGPUDirtyMemory(ICacheInvalidator * invalidator) override {}
    uint64_t GetGPUTicks() override { return {}; }
    uint64_t GetProgramId() override { return {}; }
    bool GetExitLocked() const override { return {}; }
    void GameFrameEnd() override {}
    void RegisterHostThread() override {}
    IEmulatedController & GetEmulatedController(NpadIdType index) override { std::abort(); }
    NpadStyleSet GetSupportedStyleTag() const override { return {}; }
    PerfStatsResults GetAndResetPerfStats() override { return {}; }
    void MeasureGameFrames(bool measure) override {}
    uint32_t GameFrameTimes(float * times, uint32_t maxCount) override { return {}; }
    void SetEmulationPaused(bool paused) override {}
    bool IsEmulationPaused() const override { return {}; }
    void SetFrontendApplets(ICabinetApplet * cabinet, IControllerApplet * controller, IErrorApplet * error, IMiiEditApplet * mii_edit, IParentalControlsApplet * parental_controls, IPhotoViewerApplet * photo_viewer, IProfileSelectApplet * profile_select, ISoftwareKeyboardApplet * software_keyboard, IWebBrowserApplet * web_browser) override {}
    uint32_t GetProfileCount() const override { return {}; }
    bool GetProfile(uint32_t index, HostProfileInfo * profile) const override { return {}; }
    bool CreateProfile(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], const char * username_utf8, HostProfileInfo * out_profile) override { return {}; }
    bool RenameProfile(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], const char * username_utf8) override { return {}; }
    bool RemoveProfile(const uint8_t uuid[HOST_PROFILE_UUID_SIZE]) override { return {}; }
    bool SetProfileImage(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], const uint8_t * image_data, uint32_t image_size) override { return {}; }
    bool GetProfileImagePath(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], char * out_path, uint32_t out_path_size) const override { return {}; }
    void SetApplicationLaunchParameters(int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type) override {}
    void RegisterExecuteProgramCallback(ExecuteProgramCallback callback, void * userData) override {}
    void RegisterExitCallback(ExitCallback callback, void * userData) override {}
    void ExportUserChannel(UserChannelEntryCallback callback, void * userData) override {}
    void PushUserChannelEntry(const uint8_t * data, uint32_t size) override {}
    void SetFrameStepAddress(uint64_t address) override {}
    void GatherGPUDirtyMemoryForReadback(ICacheInvalidator * invalidator) override {}
    uint64_t DuplicateResidentMemory() override { return {}; }
    bool LoadCheats(uint64_t process_id, const uint8_t build_id[32], uint64_t main_address, uint64_t main_size, const CheatFileText * files, uint32_t count, bool reload) override { return {}; }
    void VisitCheats(CheatEntryVisitor visitor, void * context) override {}
    bool SetCheatEnabled(uint32_t id, bool enabled) override { return {}; }
    bool StartInputMovie(InputMovieMode mode, const char * path_utf8, char * error, uint32_t error_size) override { return {}; }
    void StopInputMovie() override {}
    void GetInputMovieStatus(InputMovieStatus & status) const override { status = {}; }
};

struct StubSystemLoader : public ISystemloader
{
    bool Initialize() override { return {}; }
    uint32_t GetSupportedGameExtensions(const char ** extensions, uint32_t maxCount) const override { return {}; }
    bool LoadRom(const char * fileName, uint64_t program_id, int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type) override { return {}; }
    bool PrepareRom(const char * fileName, uint64_t program_id, int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type) override { return {}; }
    bool StartPreparedRom() override { return {}; }
    void CancelPrepareRom() override {}
    IRomInfo * RomInfo(const char * fileName, uint64_t programId, uint64_t programIndex) override { return {}; }
    IRomInfo * FileRomInfo(IVirtualFile * file, uint64_t programId, uint64_t programIndex) override { return {}; }
    IRomInfo * LoadedRomInfo() override { return {}; }
    bool ScanGameList(const char * const * gameDirs, const bool * scanSubfolders, uint32_t gameDirCount, IGameListScanCallback & callback) override { return {}; }
    bool ScanGameFiles(const GameFileEntry * files, uint32_t fileCount, IGameListScanCallback & callback) override { return {}; }
    IContentProvider & ContentProvider() override { std::abort(); }
    IFilesystem & Filesystem() override { std::abort(); }
    IFileSystemController & FileSystemController() override { std::abort(); }
    IVirtualFile * SynthesizeSystemArchive(const uint64_t title_id) override { return {}; }
    IVirtualFile * CreateMemoryFile(const uint8_t * data, uint64_t size, const char * name) override { return {}; }
    uint32_t GetContentProviderEntriesCount(bool useTitleType, LoaderTitleType titleType, bool useContentRecordType, LoaderContentRecordType contentRecordType, bool useTitleId, unsigned long long titleId) override { return {}; }
    uint32_t GetContentProviderEntries(bool useTitleType, LoaderTitleType titleType, bool useContentRecordType, LoaderContentRecordType contentRecordType, bool useTitleId, unsigned long long titleId, ContentProviderEntry * entries, uint32_t entryCount) override { return {}; }
    IFileSysNCA * GetContentProviderEntry(uint64_t title_id, LoaderContentRecordType type) override { return {}; }
    IFileSysNACP * ReadControlData() override { return {}; }
    IFileSysNACP * GetPMControlMetadata(uint64_t programID) override { return {}; }
    IManualContentProvider & ManualContentProvider() override { std::abort(); }
    uint32_t GetInstalledFirmwareDisplayVersion(char * buffer, uint32_t buffer_size) const override { return {}; }
    uint32_t GetGameCardFirmwareUpdate(const char * utf8_path, char * versionBuffer, uint32_t versionBufferSize) const override { return {}; }
    FirmwareInstallStatus InstallFirmwarePackage(const char * utf8_path, IFirmwareInstallObserver * observer, char * versionBuffer, uint32_t versionBufferSize) override { return {}; }
    void SetDisabledAddons(uint64_t program_id, const char * const * names, uint32_t count) override {}
    bool IsAddonDisabled(uint64_t program_id, const char * name) const override { return {}; }
    LoaderResultStatus GetPMControlData(uint64_t program_id, uint8_t * buffer, uint32_t buffer_size, uint32_t & actual_size) override { return {}; }
    void GetBackingReadTraffic(StorageReadTraffic* out) const override {}
    bool GetActiveProgramContent(uint64_t program_id, ActiveProgramContent & out) override { return {}; }
    bool ReloadCheats() override { return {}; }
    bool SetCheatEnabled(uint32_t id, bool enabled) override { return {}; }
    uint32_t GetSaveBackups(uint64_t programId, const uint8_t * userId, SaveBackupInfo * backups, uint32_t maxCount) override { return {}; }
    bool RestoreSaveBackup(const SaveBackupInfo & backup) override { return {}; }
    bool ExportSaveData(const char * saveDirectory, const char * zipPath) override { return {}; }
    uint64_t AddedCodeHash() const override { return {}; }
    void OnHookedCall(uint32_t index, uint64_t * arguments) override {}
};

struct StubMemory : public IMemory
{
    bool IsValidVirtualAddressRange(uint64_t base, uint64_t size) const override { return {}; }
    uint8_t * GetPointerSilent(uint64_t vaddr) override { return {}; }
    bool InvalidateNCE(uint64_t vaddr, uint64_t size) override { return {}; }
    bool NceAccessAllowed(uint64_t vaddr, bool write) override { return {}; }
    bool NceTrackWrites(uint64_t vaddr) override { return {}; }
    bool NcePrepareCanonicalWrite(uint64_t vaddr) override { return {}; }
    uint8_t Read8(uint64_t addr) override { return {}; }
    uint16_t Read16(uint64_t addr) override { return {}; }
    uint32_t Read32(uint64_t addr) override { return {}; }
    uint64_t Read64(uint64_t addr) override { return {}; }
    bool ReadBlock(uint64_t src_addr, void * dest_buffer, uint64_t size) override { return {}; }
    bool WriteBlock(uint64_t dest_addr, const void * src_buffer, uint64_t size) override { return {}; }
    bool ReadBlockUnsafe(uint64_t src_addr, void * dest_buffer, uint64_t size) override { return {}; }
    bool WriteBlockUnsafe(uint64_t dest_addr, const void * src_buffer, uint64_t size) override { return {}; }
    uint8_t * GetSpan(uint64_t vaddr, uint64_t size) override { return {}; }
    void Write8(uint64_t addr, uint8_t value) override {}
    void Write16(uint64_t addr, uint16_t value) override {}
    void Write32(uint64_t addr, uint32_t value) override {}
    void Write64(uint64_t addr, uint64_t value) override {}
    bool WriteExclusive8(uint64_t addr, uint8_t value, uint8_t expected) override { return {}; }
    bool WriteExclusive16(uint64_t addr, uint16_t value, uint16_t expected) override { return {}; }
    bool WriteExclusive32(uint64_t addr, uint32_t value, uint32_t expected) override { return {}; }
    bool WriteExclusive64(uint64_t addr, uint64_t value, uint64_t expected) override { return {}; }
    bool WriteExclusive128(uint64_t addr, uint64_t valueHi, uint64_t valueLow, uint64_t expectedHi, uint64_t expectedLow) override { return {}; }
    void UpdateGuestPageWatch(uint64_t vaddr, uint64_t size, GuestPageWatch watch, int32_t delta) override {}
    bool ProtectsReadCachedRegions() override { return {}; }
    const uint64_t* GpuHeldPages(bool, uint64_t& page_count) const override {
        page_count = 0;
        return nullptr; // No CPU reads guest memory here
    }
    bool ProtectsQueryResults() override { return {}; }
    bool NceTrackReads(uint64_t vaddr) override { return {}; }
    void RasterizerSetNativeReadAccess(uint64_t vaddr, uint64_t size, bool readable) override {}
    bool WriteGpuReadback(uint64_t vaddr, uint8_t * dst, const uint8_t * src, uint64_t size, void (*copy)(uint8_t *, const uint8_t *, uint64_t, void *), void * user) override { return {}; }
    bool TryRunInPlaceGpuReadback(uint64_t vaddr, uint8_t * dst, uint64_t size, void (*fn)(uint8_t *, uint64_t, void *), void * user) override { return {}; }
};

struct StubSystemModulesBase : public ISystemModules
{
    void SystemReady(IFunctionHooks & functionHooks) override {}
    void StartEmulation() override {}
    void StopEmulation(bool wait) override {}
    bool IsValid() const override { return {}; }
    ISystemloader & Systemloader() override { std::abort(); }
    IOperatingSystem & OperatingSystem() override { std::abort(); }
    IVideo & Video() override { std::abort(); }
    ICpu & Cpu() override { std::abort(); }
    IInput & Input() override { std::abort(); }
    IAudio & Audio() override { std::abort(); }
};
