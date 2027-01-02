#include "os_manager.h"
#include "common/std_string.h"
#include "module_common/log.h"
#include "profile_image_writer.h"
#include "core/core_timing.h"
#include "core/cpu_manager.h"
#include "core/device_memory.h"
#include "core/hle/kernel/hle_zstd.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/window_system.h"
#include "core/hle/service/am/frontend/applets.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_file.h"
#include "core/frame_step.h"
#include "core/memory/cheat_text_parser.h"
#include "core/perf_stats.h"
#include "common/state_block.h"
#include "core/save_state/state_manager.h"
#include "os_settings.h"
#include "os_settings_identifiers.h"
#include "yuzu_common/fs/fs_util.h"
#include "yuzu_common/fs/path_util.h"
#include "common/hex_util.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/movie/movie_input.h"
#ifdef ANDROID
#include <jni.h>
#endif
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-cpu/cpu_settings_identifiers.h>
#include <filesystem>
#include <chrono>
#include <cstdio>
#include <random>
#include <thread>

namespace
{
    constexpr char ACC_SAVE_AVATORS_BASE_PATH[] = "system/save/8000000000000010/su/avators";

    bool FillHostProfileInfo(const Service::Account::ProfileManager & manager, std::size_t index, HostProfileInfo * out_profile)
    {
        if (out_profile == nullptr)
        {
            return false;
        }

        const auto uuid = manager.GetUser(index);
        if (!uuid)
        {
            return false;
        }

        Service::Account::ProfileBase profile{};
        if (!manager.GetProfileBase(*uuid, profile))
        {
            return false;
        }

        std::memcpy(out_profile->uuid, profile.user_uuid.uuid.data(), HOST_PROFILE_UUID_SIZE);
        const std::string username = stdstr().FromNulTerminated(profile.username);
        std::memset(out_profile->username, 0, sizeof(out_profile->username));
        std::strncpy(out_profile->username, username.c_str(), HOST_PROFILE_USERNAME_SIZE);
        return true;
    }

    std::filesystem::path ProfileImageFilesystemPath(const Common::UUID & uuid)
    {
        return Common::FS::GetYuzuPath(Common::FS::YuzuPath::NANDDir) / ACC_SAVE_AVATORS_BASE_PATH / (uuid.FormattedString() + ".jpg");
    }
}

extern IModuleSettings * g_settings;

OSManager::OSManager(ISystemModules & modules) :
    m_modules(modules),
    m_coreSystem(modules),
    m_applicationProcess(nullptr),
    m_programIndex(0),
    m_previousProgramIndex(-1),
    m_launchType(ApplicationLaunchType::FrontendInitiated)
{
}

OSManager::~OSManager()
{
    g_settings->UnregisterCallback(NXOsSetting::GameDockedMode, DockedModeChanged, this);
    if (m_applicationProcess != nullptr)
    {
        m_applicationProcess->Close();
        m_applicationProcess = nullptr;
    }
}

void OSManager::DockedModeChanged(const char *, void * userData)
{
    auto & system = static_cast<OSManager *>(userData)->m_coreSystem;
    if (system.IsPoweredOn() && !system.IsShuttingDown())
    {
        system.GetAppletManager().OperationModeChanged();
    }
}

void OSManager::SystemReady(IFunctionHooks & functionHooks)
{
    if (g_settings->GetBool(NXOsSetting::GameNativeZstd))
    {
        Kernel::HleZstd::HookFunctions(functionHooks, m_coreSystem);
    }
}

void OSManager::EmulationStarting()
{
    {
        std::scoped_lock lock(m_backgroundMutex);
        m_backgroundNotified = false;
    }
    g_settings->SetBool(NXOsSetting::UseSpeedLimit, true);
    g_settings->SetBool(NXOsSetting::UncappedPresent, false);

    if (m_emuThread && m_emuThread->AwaitingRelease())
    {
        m_emuThread->Release();
        return;
    }
    m_emuThread = std::make_unique<EmuThread>(m_coreSystem, m_applicationProcess);
    m_emuThread->Start();
}

void OSManager::StartEmulationThread(EmulationPrepareCallback prepare, void * userData)
{
    m_emuThread = std::make_unique<EmuThread>(m_coreSystem, m_applicationProcess);
    m_emuThread->StartPrepared(prepare, userData);
}

void OSManager::EmulationStopping(bool wait)
{
    NotifyApplicationBackgroundedBeforeShutdown();
    g_settings->SetBool(NXOsSetting::UseSpeedLimit, true);
    g_settings->SetBool(NXOsSetting::UncappedPresent, false);
    g_settings->SetBool(NXCoreSetting::Is64BitProgram, false);
    g_settings->SetBool(NXCoreSetting::Has36BitAddressSpace, false);
    g_settings->SetBool(NXCoreSetting::Has39BitAddressSpace, false);

    if (m_emuThread)
    {
        m_coreSystem.SetShuttingDown(true);
        if (m_coreSystem.IsPoweredOn())
        {
            m_coreSystem.SetExitRequested(true);
            m_coreSystem.GetAppletManager().RequestExit();
        }
        m_emuThread->Stop();
        if (wait)
        {
            m_emuThread.reset();
        }
    }
}

void OSManager::NotifyApplicationBackgroundedBeforeShutdown()
{
    std::scoped_lock lock(m_backgroundMutex);
    if (m_backgroundNotified || !m_emuThread || !m_emuThread->HasStarted() ||
        !m_coreSystem.IsPoweredOn() ||
        m_coreSystem.IsShuttingDown())
    {
        return;
    }
    const auto state = static_cast<EmulationState>(g_settings->GetInt(NXCoreSetting::EmulationState));
    // The module manager has already set Stopping before calling EmulationStopping().
    if (state != EmulationState::Running && state != EmulationState::Paused &&
        state != EmulationState::Stopping)
    {
        return;
    }
    auto & windowSystem = m_coreSystem.GetAppletManager().GetWindowSystem();
    if (!windowSystem.OnApplicationBackgrounded())
    {
        return;
    }
    m_backgroundNotified = true;

    // A paused title must be able to consume the notification and commit its save index.
    if (!m_emuThread->IsRunning())
    {
        m_emuThread->SetRunning(true);
    }
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(350);
    while (windowSystem.IsApplicationFocusStateChangedPending() && steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(milliseconds(5));
    }
    const bool consumed = !windowSystem.IsApplicationFocusStateChangedPending();

    // The game writes its save asynchronously after it consumes the event, and Commit() does not
    // journal, so stopping mid-write truncates the file. Give the write time to start, then wait
    // until file system changes have been quiet for a while, bounded so a stop cannot hang.
    const auto minimumWait = consumed ? milliseconds(150) : milliseconds(0);
    const auto quietPeriod = milliseconds(100);
    const auto maximumWait = seconds(2);
    const auto settleStart = steady_clock::now();
    uint64_t lastWriteCount = Service::FileSystem::GetFileSystemWriteCount();
    auto lastWrite = settleStart;
    for (;;)
    {
        const auto now = steady_clock::now();
        const uint64_t writeCount = Service::FileSystem::GetFileSystemWriteCount();
        if (writeCount != lastWriteCount)
        {
            lastWriteCount = writeCount;
            lastWrite = now;
        }
        if (now - settleStart >= maximumWait ||
            (now - settleStart >= minimumWait && now - lastWrite >= quietPeriod))
        {
            break;
        }
        std::this_thread::sleep_for(milliseconds(5));
    }
}

bool OSManager::Initialize(void)
{
    // The operating system reads the controllers through the input interface, it has to be the version it was built against
    const uint16_t inputVersion = m_modules.Input().Version();
    if (inputVersion != MODULE_INPUT_SPECS_VERSION)
    {
        LOG_ERROR(Core, "Input module version 0x{:04X} is not supported, expected 0x{:04X}", inputVersion, MODULE_INPUT_SPECS_VERSION);
        return false;
    }
    g_settings->RegisterCallback(NXOsSetting::GameDockedMode, DockedModeChanged, this);
    m_coreSystem.Initialize();
    m_coreSystem.HIDCore().ApplyPlayerSettings();
    return true;
}

void OSManager::ShutDown()
{
    NotifyApplicationBackgroundedBeforeShutdown();
    m_coreSystem.SetShuttingDown(true);
    if (m_coreSystem.IsPoweredOn())
    {
        m_coreSystem.SetExitRequested(true);
        m_coreSystem.GetAppletManager().RequestExit();
    }
    m_emuThread->SetRunning(true);
}

bool OSManager::IsShuttingDown() const
{
    return m_coreSystem.IsShuttingDown();
}

bool OSManager::IsPoweredOn() const
{
    return m_coreSystem.IsPoweredOn();
}

void OSManager::ShutdownMainProcess()
{
    m_coreSystem.ShutdownMainProcess();
}

bool OSManager::SetupCurrentProcess(uint64_t codeSize, const IProgramMetadata & metaData, uint64_t aslr_space_start, uint64_t & baseAddress, uint64_t & processID, bool is_hbl)
{
    if (m_applicationProcess == nullptr)
    {
        // Not for an applet: the application keeps running under it and reading its patch pages
        m_coreSystem.FrameStep().Reset();
        return CreateApplicationProcess(codeSize, metaData, aslr_space_start, baseAddress, processID, is_hbl);
    }
    Kernel::KProcess * const current = m_coreSystem.CurrentProcess();
    if (current == nullptr)
    {
        UNIMPLEMENTED();
        return false;
    }
    if (current->LoadFromMetadata(metaData, codeSize, aslr_space_start, is_hbl).IsError())
    {
        return false;
    }
    processID = current->GetProcessId();
    baseAddress = current->GetEntryPoint().GetValue();
    return true;
}

IKernelProcess * OSManager::CurrentProcess()
{
    Kernel::KProcess * current = m_coreSystem.CurrentProcess();
    if (current != nullptr)
    {
        return current;
    }
    return m_applicationProcess;
}

bool OSManager::CreateApplicationProcess(uint64_t codeSize, const IProgramMetadata & metaData, uint64_t aslr_space_start, uint64_t & baseAddress, uint64_t & processID, bool is_hbl)
{
    if (m_applicationProcess != nullptr)
    {
        return false;
    }
    m_coreSystem.InitializeKernel(metaData.Is64BitProgram(), metaData.GetTitleID());
    Kernel::KernelCore & kernel = m_coreSystem.Kernel();
    m_applicationProcess = Kernel::KProcess::Create(kernel);
    if (m_applicationProcess == nullptr)
    {
        return false;
    }
    Kernel::KProcess::Register(kernel, m_applicationProcess);
    kernel.AppendNewProcess(m_applicationProcess);
    kernel.MakeApplicationProcess(m_applicationProcess);

    if (m_applicationProcess->LoadFromMetadata(metaData, codeSize, aslr_space_start, is_hbl).IsError())
    {
        return false;
    }

    auto params = Service::AM::FrontendAppletParameters{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
        .launch_type = m_launchType == ApplicationLaunchType::ApplicationInitiated
                           ? Service::AM::LaunchType::ApplicationInitiated
                           : Service::AM::LaunchType::FrontendInitiated,
        .program_index = m_programIndex,
        .previous_program_index = m_previousProgramIndex,
    };
    params.program_id = metaData.GetTitleID();
    m_coreSystem.GetAppletManager().CreateAndInsertByFrontendAppletParameters(
        m_applicationProcess->GetProcessId(), params, m_applicationProcess);

    m_programIndex = 0;
    m_previousProgramIndex = -1;
    m_launchType = ApplicationLaunchType::FrontendInitiated;

    processID = m_applicationProcess->GetProcessId();
    baseAddress = m_applicationProcess->GetEntryPoint().GetValue();
    return true;
}

void OSManager::StartApplicationProcess(int32_t priority, int64_t stackSize, uint32_t version, StorageId baseGameStorageId, StorageId updateStorageId, uint8_t * nacpData, uint32_t nacpDataLen)
{
    m_coreSystem.AddGlueRegistrationForProcess(*m_applicationProcess, version, baseGameStorageId, updateStorageId, nacpData, nacpDataLen);
    m_coreSystem.HIDCore().MovieInput().Session().StartGame({
        .program_id = m_applicationProcess->GetProgramId(),
        .version = version,
    });
    m_applicationProcess->Run(priority, stackSize);
    m_coreSystem.StartCheats();
    m_coreSystem.GetAppletManager().NotifyAppletStarted(m_applicationProcess->GetProcessId());
}

bool OSManager::LoadCheats(uint64_t process_id, const uint8_t build_id[32],
                           uint64_t main_address, uint64_t main_size,
                           const CheatFileText * files, uint32_t count, bool reload)
{
    std::vector<Core::Memory::CheatEntry> cheats;
    size_t opcode_count = 0;
    for (size_t i = 0; i < count; ++i)
    {
        const CheatFileText & file = files[i];
        std::vector<Core::Memory::CheatEntry> entries = Core::Memory::ParseCheatText({file.text, file.size});
        if (entries.empty())
        {
            LOG_WARNING(CheatEngine, "Ignoring malformed cheat file {}", file.name);
            if (reload)
            {
                return false;
            }
            continue;
        }
        size_t file_opcodes = 0;
        for (const Core::Memory::CheatEntry & entry : entries)
        {
            file_opcodes += entry.definition.opcodes.size();
        }
        if (entries.size() > Core::Memory::MaxCheatEntries - cheats.size() ||
            file_opcodes > Core::Memory::MaxCheatProgramOpcodes - opcode_count)
        {
            LOG_WARNING(CheatEngine, "Ignoring cheat file {}: combined program is too large", file.name);
            if (reload)
            {
                return false;
            }
            continue;
        }
        opcode_count += file_opcodes;
        std::vector<std::string_view> disabled;
        for (std::string_view names = file.disabled != nullptr ? file.disabled : ""; !names.empty();)
        {
            const size_t end = std::min(names.find('\n'), names.size());
            if (end != 0)
            {
                disabled.push_back(names.substr(0, end));
            }
            names.remove_prefix(std::min(end + 1, names.size()));
        }
        for (Core::Memory::CheatEntry & entry : entries)
        {
            if (entry.definition.opcodes.empty())
            {
                continue;
            }
            // Master codes set up the other cheats and always run, as in Atmosphere.
            entry.enabled = entry.is_master ||
                std::find(disabled.begin(), disabled.end(), entry.definition.readable_name) == disabled.end();
            entry.source = file.source != nullptr ? file.source : "";
            entry.cheat_id = static_cast<uint32_t>(cheats.size());
            cheats.push_back(std::move(entry));
        }
    }
    Core::System::CurrentBuildProcessID id{};
    std::copy_n(build_id, id.size(), id.begin());
    if (!cheats.empty() || reload)
    {
        LOG_INFO(CheatEngine, "Submitting {} cheat entries for main NSO build {}",
                 cheats.size(), Common::HexToString(std::span{id}.first<8>()));
    }
    return m_coreSystem.RegisterCheatList(process_id, std::move(cheats), id, main_address, main_size);
}

void OSManager::VisitCheats(CheatEntryVisitor visitor, void * context)
{
    m_coreSystem.VisitCheats(visitor, context);
}

bool OSManager::SetCheatEnabled(uint32_t id, bool enabled)
{
    return m_coreSystem.SetCheatEnabled(id, enabled);
}

template <typename Work>
bool OSManager::WorkOnState(char * error, uint32_t error_size, Work && work)
{
    std::scoped_lock lock{m_stateMutex};
    const bool done = Common::ReportStateError(error, error_size, [&] {
        if (!m_emuThread || !m_emuThread->HasStarted() || !m_coreSystem.IsPoweredOn())
        {
            throw Common::StateError("No game is running.");
        }
        SaveState::Manager manager(m_coreSystem);
        work(manager);
    });
    if (!done)
    {
        LOG_ERROR(Core, "Save state: {}", error);
    }
    return done;
}

bool OSManager::SaveState(const char * path_utf8, char * error, uint32_t error_size)
{
    return WorkOnState(error, error_size, [&](SaveState::Manager & manager) { manager.Save(Common::FS::ToU8String(path_utf8)); });
}

bool OSManager::LoadState(const char * path_utf8, char * error, uint32_t error_size)
{
    const bool loaded = WorkOnState(error, error_size, [&](SaveState::Manager & manager) { manager.Load(Common::FS::ToU8String(path_utf8)); });
    if (loaded && IsEmulationPaused())
    {
        SetEmulationPaused(false);
    }
    return loaded;
}

bool OSManager::LoadModule(const IModuleInfo & module, uint64_t baseAddress)
{
    Kernel::KProcess * const process = m_coreSystem.CurrentProcess() != nullptr ? m_coreSystem.CurrentProcess() : m_applicationProcess;
    if (process == nullptr)
    {
        return false;
    }
    process->LoadModule(module, baseAddress);
    return true;
}

IDeviceMemory & OSManager::DeviceMemory(void)
{
    return m_coreSystem.DeviceMemory();
}

void OSManager::GatherGPUDirtyMemory(ICacheInvalidator * invalidator)
{
    m_coreSystem.GatherGPUDirtyMemory(invalidator);
}

void OSManager::GatherGPUDirtyMemoryForReadback(ICacheInvalidator * invalidator)
{
    m_coreSystem.GatherGPUDirtyMemory(invalidator, false);
}

uint64_t OSManager::GetGPUTicks()
{
    return m_coreSystem.CoreTiming().GetGPUTicks();
}

uint64_t OSManager::GetProgramId()
{
    return m_coreSystem.ApplicationProcess()->GetProgramId();
}

bool OSManager::StartInputMovie(InputMovieMode mode, const char * path_utf8, char * error, uint32_t error_size)
{
    using namespace Core::HID::Movie;
    MovieSession & session = m_coreSystem.HIDCore().MovieInput().Session();
    try
    {
        const std::filesystem::path path{Common::FS::ToU8String(path_utf8)};
        // What the console would show without a movie
        int64_t time = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        if (osSettings.custom_rtc_enabled)
        {
            time += osSettings.custom_rtc_offset;
        }
        switch (mode)
        {
        case InputMovieMode::Record:
            session.Record(path, m_emuThread && m_emuThread->HasStarted() ? MovieStart::SaveState : MovieStart::Boot, osSettings.rng_seed_enabled ? osSettings.rng_seed : std::random_device{}(), time,
                           osSettings.input_movie_fixed_clock);
            break;
        case InputMovieMode::Play:
            session.Play(path, time);
            break;
        case InputMovieMode::None:
            session.Stop();
            break;
        }
        if (session.UsesFixedClock() && g_settings->GetBool(NXCpuSetting::NceEnabled))
        {
            session.Stop();
            throw MovieError("The fixed clock does not work with native code execution (NCE). Choose another CPU backend");
        }
        return true;
    }
    catch (const std::exception & exception)
    {
        std::snprintf(error, error_size, "%s", exception.what());
        return false;
    }
}

void OSManager::StopInputMovie()
{
    m_coreSystem.HIDCore().MovieInput().Session().Stop();
}

void OSManager::GetInputMovieStatus(InputMovieStatus & status) const
{
    using namespace Core::HID::Movie;
    const MovieSession::Status current = m_coreSystem.HIDCore().MovieInput().Session().GetStatus();
    status.mode = current.mode == MovieSession::Mode::Recording ? InputMovieMode::Record
                  : current.mode == MovieSession::Mode::Playing ? InputMovieMode::Play
                                                                : InputMovieMode::None;
    status.finished = current.finished;
    status.can_end = current.can_end;
    status.waits_for_state = current.waits_for_state;
    status.frame = current.frame;
    status.frame_count = current.frame_count;
    std::snprintf(status.error, sizeof(status.error), "%s", current.error.c_str());
}

bool OSManager::GetExitLocked() const
{
    return m_coreSystem.GetExitLocked();
}

void OSManager::GameFrameEnd()
{
    m_coreSystem.GetPerfStats().EndGameFrame();
}

void OSManager::RegisterHostThread()
{
    m_coreSystem.RegisterHostThread();
}

IEmulatedController & OSManager::GetEmulatedController(NpadIdType index)
{
    return *m_coreSystem.HIDCore().GetEmulatedController(index);
}

NpadStyleSet OSManager::GetSupportedStyleTag() const
{
    return m_coreSystem.HIDCore().GetSupportedStyleTag().raw;
}

PerfStatsResults OSManager::GetAndResetPerfStats()
{
    return m_coreSystem.GetAndResetPerfStats();
}

uint64_t OSManager::DuplicateResidentMemory()
{
    return m_coreSystem.DeviceMemory().DuplicateResidentBytes();
}

void OSManager::MeasureGameFrames(bool measure)
{
    m_coreSystem.GetPerfStats().MeasureGameFrames(measure);
}

uint32_t OSManager::GameFrameTimes(float * times, uint32_t maxCount)
{
    return m_coreSystem.GetPerfStats().GameFrameTimes(times, maxCount);
}

void OSManager::SetEmulationPaused(bool paused)
{
    if (!m_emuThread)
    {
        return;
    }
    m_emuThread->SetRunning(!paused);
    if (m_coreSystem.IsPoweredOn())
    {
        m_coreSystem.GetPerfStats().RestartGameFrames();
    }
}

bool OSManager::IsEmulationPaused() const
{
    if (!m_emuThread)
    {
        return false;
    }
    return !m_emuThread->IsRunning();
}

void OSManager::SetFrontendApplets(ICabinetApplet * cabinet, IControllerApplet * controller, IErrorApplet * error, IMiiEditApplet * mii_edit, IParentalControlsApplet * parental_controls, IPhotoViewerApplet * photo_viewer, IProfileSelectApplet * profile_select, ISoftwareKeyboardApplet * software_keyboard, IWebBrowserApplet * web_browser)
{
    Service::AM::Frontend::FrontendAppletSet applets{};
    applets.cabinet = cabinet;
    applets.controller = controller;
    applets.error = error;
    applets.mii_edit = mii_edit;
    applets.parental_controls = parental_controls;
    applets.photo_viewer = photo_viewer;
    applets.profile_select = profile_select;
    applets.software_keyboard = software_keyboard;
    applets.web_browser = web_browser;
    m_coreSystem.SetFrontendAppletSet(std::move(applets));
}

uint32_t OSManager::GetProfileCount() const
{
    Service::Account::ProfileManager manager;
    return (uint32_t)manager.GetUserCount();
}

bool OSManager::GetProfile(uint32_t index, HostProfileInfo * out_profile) const
{
    Service::Account::ProfileManager manager;
    return FillHostProfileInfo(manager, index, out_profile);
}

bool OSManager::CreateProfile(const uint8_t uuid_bytes[HOST_PROFILE_UUID_SIZE], const char * username_utf8, HostProfileInfo * out_profile)
{
    if (uuid_bytes == nullptr || username_utf8 == nullptr || username_utf8[0] == '\0')
    {
        return false;
    }

    Service::Account::ProfileManager manager;
    if (manager.GetUserCount() >= Service::Account::MAX_USERS)
    {
        return false;
    }

    std::array<uint8_t, HOST_PROFILE_UUID_SIZE> uuid_array{};
    std::memcpy(uuid_array.data(), uuid_bytes, HOST_PROFILE_UUID_SIZE);
    const Common::UUID uuid{uuid_array};
    if (uuid.IsInvalid() || manager.UserExists(uuid))
    {
        return false;
    }

    if (manager.CreateNewUser(uuid, std::string(username_utf8)).IsError())
    {
        return false;
    }

    manager.WriteUserSaveFile();
    if (out_profile == nullptr)
    {
        return true;
    }

    const auto index = manager.GetUserIndex(uuid);
    return index && FillHostProfileInfo(manager, *index, out_profile);
}

bool OSManager::RenameProfile(const uint8_t uuid_bytes[HOST_PROFILE_UUID_SIZE], const char * username_utf8)
{
    if (uuid_bytes == nullptr || username_utf8 == nullptr || username_utf8[0] == '\0')
    {
        return false;
    }

    std::array<uint8_t, HOST_PROFILE_UUID_SIZE> uuid_array{};
    std::memcpy(uuid_array.data(), uuid_bytes, HOST_PROFILE_UUID_SIZE);
    const Common::UUID uuid{uuid_array};

    Service::Account::ProfileManager manager;
    Service::Account::ProfileBase profile{};
    if (!manager.GetProfileBase(uuid, profile))
    {
        return false;
    }

    const std::string username(username_utf8);
    profile.username.fill(0);
    std::copy_n(username.begin(), std::min(username.size(), profile.username.size()), profile.username.begin());

    if (!manager.SetProfileBase(uuid, profile))
    {
        return false;
    }

    manager.WriteUserSaveFile();
    return true;
}

bool OSManager::RemoveProfile(const uint8_t uuid_bytes[HOST_PROFILE_UUID_SIZE])
{
    if (uuid_bytes == nullptr)
    {
        return false;
    }

    std::array<uint8_t, HOST_PROFILE_UUID_SIZE> uuid_array{};
    std::memcpy(uuid_array.data(), uuid_bytes, HOST_PROFILE_UUID_SIZE);
    const Common::UUID uuid{uuid_array};

    Service::Account::ProfileManager manager;
    if (manager.GetUserCount() < 2 || !manager.RemoveUser(uuid))
    {
        return false;
    }

    manager.WriteUserSaveFile();
    return true;
}

bool OSManager::SetProfileImage(const uint8_t uuid_bytes[HOST_PROFILE_UUID_SIZE], const uint8_t * image_data, uint32_t image_size)
{
    if (uuid_bytes == nullptr || image_data == nullptr || image_size == 0)
    {
        return false;
    }

    std::array<uint8_t, HOST_PROFILE_UUID_SIZE> uuid_array{};
    std::memcpy(uuid_array.data(), uuid_bytes, HOST_PROFILE_UUID_SIZE);
    const Common::UUID uuid{uuid_array};

    Service::Account::ProfileManager manager;
    if (!manager.UserExists(uuid))
    {
        return false;
    }

    return WriteProfileJpegFromMemory(image_data, image_size, ProfileImageFilesystemPath(uuid));
}

bool OSManager::GetProfileImagePath(const uint8_t uuid_bytes[HOST_PROFILE_UUID_SIZE], char * out_path, uint32_t out_path_size) const
{
    if (uuid_bytes == nullptr || out_path == nullptr || out_path_size == 0)
    {
        return false;
    }

    std::array<uint8_t, HOST_PROFILE_UUID_SIZE> uuid_array{};
    std::memcpy(uuid_array.data(), uuid_bytes, HOST_PROFILE_UUID_SIZE);
    const Common::UUID uuid{uuid_array};

    Service::Account::ProfileManager manager;
    if (!manager.UserExists(uuid))
    {
        return false;
    }

    const std::filesystem::path imagePath = ProfileImageFilesystemPath(uuid);
    std::error_code ec;
    if (!std::filesystem::exists(imagePath, ec) || ec)
    {
        out_path[0] = '\0';
        return true;
    }

    const std::string path = Common::FS::PathToUTF8String(imagePath);
    if (path.size() + 1 > out_path_size)
    {
        return false;
    }

    std::memcpy(out_path, path.c_str(), path.size() + 1);
    return true;
}

void OSManager::SetApplicationLaunchParameters(int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type)
{
    m_programIndex = program_index;
    m_previousProgramIndex = previous_program_index;
    m_launchType = launch_type;
}

void OSManager::RegisterExecuteProgramCallback(ExecuteProgramCallback callback, void * userData)
{
    m_coreSystem.RegisterExecuteProgramCallback(callback, userData);
}

void OSManager::RegisterExitCallback(ExitCallback callback, void * userData)
{
    m_coreSystem.RegisterExitCallback(callback, userData);
}

void OSManager::ExportUserChannel(UserChannelEntryCallback callback, void * userData)
{
    if (callback == nullptr)
    {
        return;
    }
    for (const auto & entry : m_coreSystem.GetUserChannel())
    {
        callback(entry.data(), (uint32_t)entry.size(), userData);
    }
}

void OSManager::PushUserChannelEntry(const uint8_t * data, uint32_t size)
{
    if (data == nullptr || size == 0)
    {
        m_coreSystem.GetUserChannel().emplace_back();
        return;
    }
    m_coreSystem.GetUserChannel().emplace_back(data, data + size);
}

void OSManager::SetFrameStepAddress(uint64_t address)
{
    m_coreSystem.FrameStep().AddAddress(m_coreSystem.ApplicationMemory(), address);
}
