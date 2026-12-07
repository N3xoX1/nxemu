#pragma once
#include <mutex>
#include <nxemu-module-spec/operating_system.h>
#include "core/core.h"
#include "emu_thread.h"

class OSManager :
    public IOperatingSystem
{
public:
    OSManager(ISystemModules & modules);
    ~OSManager();

    void EmulationStarting();
    void EmulationStopping(bool wait);
    void NotifyApplicationBackgroundedBeforeShutdown();

    // IOperatingSystem
    bool Initialize() override;
    void InitializeInput() override;
    void StartEmulationThread(EmulationPrepareCallback prepare, void * userData) override;
    void ShutDown() override;
    bool IsShuttingDown() const override;
    bool IsPoweredOn() const override;
    void ShutdownMainProcess() override;
    bool SetupCurrentProcess(uint64_t codeSize, const IProgramMetadata & metaData, uint64_t aslr_space_start, uint64_t & baseAddress, uint64_t & processID, bool is_hbl) override;
    IKernelProcess * CurrentProcess() override;
    void StartApplicationProcess(int32_t priority, int64_t stackSize, uint32_t version, StorageId baseGameStorageId, StorageId updateStorageId, uint8_t * nacpData, uint32_t nacpDataLen) override;
    bool LoadModule(const IModuleInfo & module, uint64_t baseAddress) override;
    IDeviceMemory & DeviceMemory() override;
    void KeyboardKeyPress(int modifier, int keyIndex, int keyCode) override;
    void KeyboardKeyRelease(int modifier, int keyIndex, int keyCode) override;
    void GatherGPUDirtyMemory(ICacheInvalidator * invalidator) override;
    void GatherGPUDirtyMemoryForReadback(ICacheInvalidator * invalidator) override;
    uint64_t GetGPUTicks() override;
    uint64_t GetProgramId() override;
    bool GetExitLocked() const override;
    void GameFrameEnd() override;
    void AudioGetSyncIDs(uint32_t* ids, uint32_t maxCount, uint32_t* actualCount) override;
    void AudioGetDeviceListForSink(uint32_t sinkId, bool capture, DeviceEnumCallback callback, void* userData) override;
    AudioOutputStatus AudioGetOutputStatus() const override;
    void RegisterHostThread() override;
    IParamPackageList * GetInputDevices() const override;
    IEmulatedController & GetEmulatedController(NpadIdType index) override;
    void AndroidRegisterController(void * j_input_device) override;
    void SetButtonState(const char * guid, int32_t port, int32_t button_id, bool pressed) override;
    void SetAxisPosition(const char * guid, int32_t port, int32_t axis_id, float value) override;
    ButtonNames GetButtonName(const IParamPackage & param) const override;
    bool IsController(const IParamPackage& params) const override;
    NpadStyleSet GetSupportedStyleTag() const override;
    IButtonMappingList * GetButtonMappingForDevice(const IParamPackage& param) const override;
    IButtonMappingList * GetAnalogMappingForDevice(const IParamPackage& param) const override;
    IButtonMappingList * GetMotionMappingForDevice(const IParamPackage& param) const override;
    void BeginMapping(PollingInputType type) override;
    void StopMapping() override;
    IParamPackage * GetNextInput() const override;
    void PumpInputEvents() const override;
    PerfStatsResults GetAndResetPerfStats() override;
    uint64_t DuplicateResidentMemory() override;
    bool LoadCheats(uint64_t process_id, const uint8_t build_id[32],
                    uint64_t main_address, uint64_t main_size,
                    const CheatFileText * files, uint32_t count, bool reload) override;
    void VisitCheats(CheatEntryVisitor visitor, void * context) override;
    bool SetCheatEnabled(uint32_t id, bool enabled) override;
    void MeasureGameFrames(bool measure) override;
    uint32_t GameFrameTimes(float * times, uint32_t maxCount) override;
    void SetEmulationPaused(bool paused) override;
    bool IsEmulationPaused() const override;
    void SetFrontendApplets(ICabinetApplet * cabinet, IControllerApplet * controller, IErrorApplet * error, IMiiEditApplet * mii_edit, IParentalControlsApplet * parental_controls, IPhotoViewerApplet * photo_viewer, IProfileSelectApplet * profile_select, ISoftwareKeyboardApplet * software_keyboard, IWebBrowserApplet * web_browser) override;
    void SetPlayerButtonState(uint32_t player_index, uint32_t button_ordinal, bool pressed) override;
    void SetPlayerAnalogState(uint32_t player_index, uint32_t stick_index, float x, float y) override;
    uint32_t GetProfileCount() const override;
    bool GetProfile(uint32_t index, HostProfileInfo * out_profile) const override;
    bool CreateProfile(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], const char * username_utf8, HostProfileInfo * out_profile) override;
    bool RenameProfile(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], const char * username_utf8) override;
    bool RemoveProfile(const uint8_t uuid[HOST_PROFILE_UUID_SIZE]) override;
    bool SetProfileImage(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], const uint8_t * image_data, uint32_t image_size) override;
    bool GetProfileImagePath(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], char * out_path, uint32_t out_path_size) const override;
    void SetApplicationLaunchParameters(int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type) override;
    void RegisterExecuteProgramCallback(ExecuteProgramCallback callback, void * userData) override;
    void RegisterExitCallback(ExitCallback callback, void * userData) override;
    void ExportUserChannel(UserChannelEntryCallback callback, void * userData) override;
    void PushUserChannelEntry(const uint8_t * data, uint32_t size) override;
    void SetFrameStepAddress(uint64_t address) override;
    void SetPatchPresentRate(uint32_t hz) override;
    void SetPatchPageValue(uint32_t offset, uint32_t value) override;

private:
    OSManager() = delete;
    OSManager(const OSManager &) = delete;
    OSManager & operator=(const OSManager &) = delete;

    static void DockedModeChanged(const char * setting, void * userData);
    bool CreateApplicationProcess(uint64_t codeSize, const IProgramMetadata & metaData, uint64_t aslr_space_start, uint64_t & baseAddress, uint64_t & processID, bool is_hbl);

    Core::System m_coreSystem;
    ISystemModules & m_modules;
    Kernel::KProcess * m_applicationProcess;
    std::unique_ptr<EmuThread> m_emuThread;
    int32_t m_programIndex;
    int32_t m_previousProgramIndex;
    ApplicationLaunchType m_launchType;
    std::mutex m_backgroundMutex;
    bool m_backgroundNotified{};
};
