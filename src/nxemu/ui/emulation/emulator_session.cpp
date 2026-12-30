#include "emulator_session.h"
#include <chrono>
#include <common/scope_exit.h>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <module_common/log.h>
#include <nxemu-core/logging/backend.h>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu-module-spec/input.h>
#include <nxemu-module-spec/operating_system.h>
#include <nxemu-module-spec/video.h>
#include <utility>
#include <nxemu/ui/host/sdl_input.h>
#include <nxemu/ui/host/ui_notification.h>
#include <nxemu/ui/i18n/translation.h>
#include <nxemu/ui/library/input_recordings.h>
#include <utility>
#include <yuzu_common/fs/filesystem_interfaces.h>
#include <yuzu_common/fs/fs_util.h>
#include <yuzu_common/fs/path_util.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#endif

EmulatorSession::EmulatorSession(IRenderWindow & renderWindow, UiNotification & notification, SDL_Window * window) :
    m_renderWindow(renderWindow),
    m_notification(notification),
    m_window(window)
{
}

EmulatorSession::~EmulatorSession()
{
    ShutDown();
}

void EmulatorSession::ShutDown()
{
    FinishStateWork();
    // As in ReleaseModules: the window lets go of the video module and the library stops its threads before the modules are freed.
    if (m_listener != nullptr)
    {
        m_listener->OnModulesReleasing();
    }
    m_notification.Close();
    if (m_modules.IsValid())
    {
        SettingsStore::GetInstance().SetBool(NXCoreSetting::ShuttingDown, true);
    }
    m_modules.ShutDown();
}

bool EmulatorSession::Initialise()
{
    m_notification.BindWindow(m_window);
    m_modules.Setup(m_renderWindow);
    if (!m_modules.IsValid())
    {
        return false;
    }
    RegisterSystemCallbacks();
    return true;
}

void EmulatorSession::FlushSettings()
{
    if (m_modules.IsValid())
    {
        m_modules.FlushSettings();
    }
}

bool EmulatorSession::LoadGame(const std::string & path, int32_t programIndex, InputMovie movie)
{
    if (IsRunning())
    {
        ReportError(Tr("Stop the current game before opening another one."));
        return false;
    }
    m_inputMovie = InputMovieMode::None;
    return LoadProgram(path, programIndex, -1, ApplicationLaunchType::FrontendInitiated, {}, std::move(movie));
}

bool EmulatorSession::ImportShaders(const std::string & path, const std::string & file)
{
    if (IsRunning())
    {
        ReportError(Tr("Stop the current game before importing shaders."));
        return false;
    }
    if (!LoadGame(path))
    {
        return false;
    }
    // Read by the video module when emulation starts, after the launch above prepared the game.
    m_importingShaders = true;
    SettingsStore::GetInstance().SetString(NXCoreSetting::ShaderImportFile, file.c_str());
    return true;
}

void EmulatorSession::StopInputMovie()
{
    if (m_inputMovie == InputMovieMode::None)
    {
        return;
    }
    IOperatingSystem & os = m_modules.Modules().OperatingSystem();
    os.StopInputMovie();
    InputMovieStatus status{};
    os.GetInputMovieStatus(status);
    const InputMovieMode mode = std::exchange(m_inputMovie, InputMovieMode::None);
    if (status.error[0] != '\0' && m_listener != nullptr)
    {
        m_listener->OnInputMovieEnded(mode, status.error);
    }
}

void EmulatorSession::UpdateInputMovie()
{
    if (m_inputMovie == InputMovieMode::None || m_modules.IsLaunching() || !IsRunning() || m_stateWork != StateWork::None)
    {
        return;
    }
    InputMovieStatus status{};
    m_modules.Modules().OperatingSystem().GetInputMovieStatus(status);
    if (status.mode == m_inputMovie)
    {
        if (status.waits_for_state && CurrentPhase() == Phase::Running)
        {
            ReplayInputs(m_inputMoviePath);
        }
        return;
    }
    const InputMovieMode mode = std::exchange(m_inputMovie, InputMovieMode::None);
    // A game that starts another program gets a new console, without the movie.
    const std::string error = status.finished ? std::string() : status.error[0] != '\0' ? status.error : Tr("The game started another program.");
    if (m_listener != nullptr)
    {
        m_listener->OnInputMovieEnded(mode, error);
    }
}

// When the game ends by itself. A replay that shows its last frame and has nothing more to press is complete: only
// the time that the game took to end is different.
void EmulatorSession::EndInputMovieWithGame()
{
    if (m_inputMovie != InputMovieMode::Play)
    {
        return;
    }
    InputMovieStatus status{};
    m_modules.Modules().OperatingSystem().GetInputMovieStatus(status);
    m_inputMovie = InputMovieMode::None;
    if (m_listener != nullptr)
    {
        m_listener->OnInputMovieEnded(InputMovieMode::Play, status.can_end ? std::string() : status.error[0] != '\0' ? status.error : Tr("The game has ended."));
    }
}

void EmulatorSession::Stop()
{
    m_inputMovie = InputMovieMode::None;
    if (m_modules.IsLaunching())
    {
        m_launchCancelled = true;
        m_modules.CancelLaunch();
        return;
    }
    if (!IsRunning())
    {
        return;
    }
    FinishStateWork();
    m_inputMovie = InputMovieMode::None; // The work can have started one
    m_currentProgramIndex = 0;
    m_previousProgramIndex = -1;
    SettingsStore::GetInstance().SetBool(NXCoreSetting::EmulationRunning, false);
}

void EmulatorSession::StopAfterStateWork()
{
    if (m_stateWork == StateWork::None)
    {
        Stop();
        return;
    }
    m_stopAfterStateWork = true;
}

void EmulatorSession::TogglePause()
{
    if (!m_modules.IsValid() || !IsRunning() || m_stateWork != StateWork::None)
    {
        return;
    }
    IOperatingSystem & os = m_modules.Modules().OperatingSystem();
    os.SetEmulationPaused(!os.IsEmulationPaused());
}

void EmulatorSession::StartStateWork(StateWork work, const std::filesystem::path & path)
{
    if (!m_modules.IsValid() || !IsRunning() || m_stateWork != StateWork::None)
    {
        return;
    }
    m_stateWork = work;
    m_stateDone = false;
    m_stateError.clear();
    m_stateThread = std::thread([this, work, path] {
        m_stateError = RunStateWork(work, path);
        m_stateDone = true;
    });
}

std::string EmulatorSession::RunStateWork(StateWork work, const std::filesystem::path & path)
{
    IOperatingSystem & os = m_modules.Modules().OperatingSystem();
    char error[256] = {};
    if (work == StateWork::Saving || work == StateWork::Loading)
    {
        const std::string file = Common::FS::PathToUTF8String(path);
        const bool done = work == StateWork::Saving ? os.SaveState(file.c_str(), error, sizeof(error)) : os.LoadState(file.c_str(), error, sizeof(error));
        return done ? std::string() : error;
    }

    const bool record = work == StateWork::StartingRecording;
    const std::string movie = Common::FS::PathToUTF8String(path);
    const std::string state = Common::FS::PathToUTF8String(InputRecordings::StateFile(path));
    if (os.StartInputMovie(record ? InputMovieMode::Record : InputMovieMode::Play, movie.c_str(), error, sizeof(error)) &&
        (record ? os.SaveState(state.c_str(), error, sizeof(error)) : os.LoadState(state.c_str(), error, sizeof(error))))
    {
        return {};
    }
    os.StopInputMovie();
    if (record)
    {
        // It cannot be replayed without its state.
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
    return error;
}

void EmulatorSession::FinishStateWork()
{
    if (m_stateWork == StateWork::None)
    {
        return;
    }
    m_stateThread.join();
    m_stopAfterStateWork = false;
    const StateWork work = std::exchange(m_stateWork, StateWork::None);
    const bool startsMovie = work == StateWork::StartingRecording || work == StateWork::StartingReplay;
    const InputMovieMode movie = work == StateWork::StartingRecording ? InputMovieMode::Record : InputMovieMode::Play;
    if (startsMovie)
    {
        m_inputMovie = m_stateError.empty() && IsRunning() ? movie : InputMovieMode::None;
    }
    if (m_listener != nullptr)
    {
        m_listener->OnStateWorkFinished(work, m_stateError);
        if (startsMovie && !m_stateError.empty())
        {
            m_listener->OnInputMovieEnded(movie, m_stateError);
        }
    }
}

bool EmulatorSession::IsRunning() const
{
    return m_modules.IsLaunching() || (m_modules.IsValid() && SettingsStore::GetInstance().GetBool(NXCoreSetting::EmulationRunning));
}

bool EmulatorSession::IsLaunching() const
{
    return m_modules.IsLaunching();
}

bool EmulatorSession::IsPaused()
{
    return m_modules.IsValid() && IsRunning() && m_modules.Modules().OperatingSystem().IsEmulationPaused();
}

EmulatorSession::Phase EmulatorSession::CurrentPhase() const
{
    if (m_modules.IsLaunching())
    {
        return Phase::Loading;
    }
    SettingsStore & settings = SettingsStore::GetInstance();
    switch (static_cast<EmulationState>(settings.GetInt(NXCoreSetting::EmulationState)))
    {
    case EmulationState::Starting:
    case EmulationState::LoadingRom:
    case EmulationState::RomLoaded:
        return Phase::Loading;
    case EmulationState::Running:
        return settings.GetBool(NXCoreSetting::DisplayedFrames) ? Phase::Running : Phase::Loading;
    case EmulationState::Paused:
        return Phase::Paused;
    default:
        return Phase::Idle;
    }
}

void EmulatorSession::Update(bool releaseStoppedResources)
{
    m_notification.Pump();
    if (m_stateDone)
    {
        m_stateDone = false;
        const bool stop = m_stopAfterStateWork;
        FinishStateWork();
        if (stop)
        {
            Stop();
        }
    }
    if (m_modules.IsLaunching())
    {
        if (m_modules.LaunchDone())
        {
            FinishLaunch();
        }
        return;
    }
    ProcessProgramEvents();
    UpdateInputMovie();
    if (m_importingShaders && IsRunning() &&
        SettingsStore::GetInstance().GetInt(NXCoreSetting::GpuInitializationState) == static_cast<int32_t>(GpuInitializationState::Finished))
    {
        const std::string error = SettingsStore::GetInstance().GetString(NXCoreSetting::ShaderImportError);
        EndShaderImport();
        Stop();
        if (m_listener != nullptr)
        {
            m_listener->OnShaderImportFinished(error);
        }
    }
    if (IsRunning() && SettingsStore::GetInstance().GetInt(NXCoreSetting::GpuInitializationState) == static_cast<int32_t>(GpuInitializationState::Failed))
    {
        Stop();
        ReportError(Tr("The graphics renderer could not be initialized. Check that your GPU drivers are up to date."));
    }
    if (IsRunning() && SettingsStore::GetInstance().GetInt(NXCoreSetting::GpuInitializationState) == static_cast<int32_t>(GpuInitializationState::DeviceLost))
    {
        Stop();
        ReportError(Tr("The GPU stopped responding, so the game was stopped. Start the game again."));
    }
    if (releaseStoppedResources && m_releasePending && !IsRunning() &&
        SettingsStore::GetInstance().GetInt(NXCoreSetting::EmulationState) == static_cast<int32_t>(EmulationState::Stopped))
    {
        if (!ResetModules())
        {
            ReportError(Tr("Required modules failed to reload after stopping the game."));
            return;
        }
        SettingsStore::GetInstance().SetInt(NXCoreSetting::EmulationState, static_cast<int32_t>(EmulationState::Stopped));
#ifdef __APPLE__
        m_idleTrimAt = SDL_GetTicks() + 1000;
#endif
    }
#ifdef __APPLE__
    if (m_idleTrimAt != 0 && releaseStoppedResources && !IsRunning() && SDL_GetTicks() >= m_idleTrimAt)
    {
        m_idleTrimAt = 0;
        malloc_zone_pressure_relief(nullptr, 0);
    }
#endif
    if (m_modules.IsValid())
    {
        m_modules.Modules().Input().Host().PumpEvents();
    }
}

void EmulatorSession::HandleKey(const SDL_KeyboardEvent & event)
{
    if (m_modules.IsValid())
    {
        ForwardKeyboardEvent(event, m_modules.Modules().Input().Host());
    }
}

void EmulatorSession::SetViewportSize(uint32_t width, uint32_t height)
{
    if (width == 0 || height == 0 || (width == m_viewportWidth && height == m_viewportHeight))
    {
        return;
    }
    m_viewportWidth = width;
    m_viewportHeight = height;
    if (m_modules.IsValid())
    {
        m_modules.Modules().Video().UpdateFramebufferLayout(width, height);
    }
}

bool EmulatorSession::LoadProgram(const std::string & path, int32_t programIndex, int32_t previousProgramIndex,
                                  ApplicationLaunchType launchType, const UserChannel & userChannel, InputMovie movie)
{
    const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    std::error_code error;
    bool isFile = false;
    try
    {
        isFile = std::filesystem::is_regular_file(std::filesystem::path{Common::FS::ToU8String(path)}, error);
    }
    catch (const std::exception &)
    {
        // A path that is not valid UTF-8 cannot be converted, e.g. one received in the wrong encoding.
        ReportError(Tr("The game path contains characters that cannot be read. Check the file name and its encoding."));
        return false;
    }
    if (!isFile)
    {
        ReportError(Tr("The game file does not exist:\n%1", {path}));
        return false;
    }
    uint64_t programId = 0;
    if (m_modules.IsValid())
    {
        // LoadRom applies programIndex to the ID, so resolve the base program here.
        IRomInfoPtr info(m_modules.Modules().Systemloader().RomInfo(path.c_str(), 0, 0));
        if (info)
        {
            info->ReadProgramId(programId);
        }
    }
    ReleaseModules();
    if (programId != 0)
    {
        char titleId[17];
        std::snprintf(titleId, sizeof(titleId), "%016llX", (unsigned long long)programId);
        SettingsStore::GetInstance().SetString(NXCoreSetting::GameTitleId, titleId);
    }
    m_ownsGameTitle = true;
    m_pendingLaunch = PendingLaunch{path, programId, programIndex, previousProgramIndex, launchType, userChannel, std::move(movie), started, {}};
    m_launchCancelled = false;
    m_notification.BindWindow(m_window);
    // Until FinishLaunch has started the renderer, which can crash in the graphics driver.
    Common::Log::SetFlushEachEntry(true);
    if (!m_modules.StartLaunch(m_renderWindow, PrepareLaunch, this))
    {
        Common::Log::SetFlushEachEntry(false);
        SettingsStore::GetInstance().SetString(NXCoreSetting::GameTitleId, "");
        m_ownsGameTitle = false;
        ReportError(Tr("Required modules failed to load."));
        return false;
    }
    m_releasePending = true;
    LOG_INFO(Frontend, "Game launch: load modules in {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
    return true;
}

bool EmulatorSession::PrepareLaunch(void * userData)
{
    EmulatorSession & session = *static_cast<EmulatorSession *>(userData);
    PendingLaunch & launch = session.m_pendingLaunch;
    ISystemModules & modules = session.m_modules.Modules();
    if (launch.movie.mode != InputMovieMode::None)
    {
        char error[256]{};
        if (!modules.OperatingSystem().StartInputMovie(launch.movie.mode, launch.movie.path.c_str(), error, sizeof(error)))
        {
            launch.error = Tr("The file of the recorded inputs cannot be used:\n%1\n\n%2", {launch.movie.path, error});
            return false;
        }
    }
    for (const std::vector<uint8_t> & entry : launch.userChannel)
    {
        modules.OperatingSystem().PushUserChannelEntry(entry.data(), static_cast<uint32_t>(entry.size()));
    }
    return modules.Systemloader().PrepareRom(launch.path.c_str(), launch.programId, launch.programIndex, launch.previousProgramIndex, launch.launchType);
}

void EmulatorSession::FinishLaunch()
{
    SCOPE_EXIT
    {
        Common::Log::SetFlushEachEntry(false);
    };
    const bool prepared = m_modules.FinishLaunch();
    const PendingLaunch launch = std::move(m_pendingLaunch);
    const std::chrono::steady_clock::time_point preparedAt = std::chrono::steady_clock::now();
    LOG_INFO(Frontend, "Game launch: prepared in {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(preparedAt - launch.started).count());
    if (m_launchCancelled || !prepared)
    {
        AbortLaunch(m_launchCancelled ? std::string() : !launch.error.empty() ? launch.error : LoadFailureMessage(launch.path));
        return;
    }

    m_modules.Modules().Input().InitializeInput();
    RegisterSystemCallbacks();
    if (m_viewportWidth != 0 && m_viewportHeight != 0)
    {
        m_modules.Modules().Video().UpdateFramebufferLayout(m_viewportWidth, m_viewportHeight);
    }
    if (m_listener != nullptr)
    {
        m_listener->OnModulesReady(true);
    }
    if (!m_modules.Modules().Systemloader().StartPreparedRom())
    {
        const bool gpuFailed = SettingsStore::GetInstance().GetInt(NXCoreSetting::GpuInitializationState) == static_cast<int32_t>(GpuInitializationState::Failed);
        AbortLaunch(gpuFailed ? Tr("The graphics renderer could not be initialized. Check that your GPU drivers are up to date.") : LoadFailureMessage(launch.path));
        return;
    }
    const std::chrono::steady_clock::time_point loaded = std::chrono::steady_clock::now();
    LOG_INFO(Frontend, "Game launch: start in {} ms, total {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(loaded - preparedAt).count(),
             std::chrono::duration_cast<std::chrono::milliseconds>(loaded - launch.started).count());
    m_currentProgramIndex = launch.programIndex;
    m_previousProgramIndex = launch.previousProgramIndex;
    if (launch.movie.mode != InputMovieMode::None)
    {
        m_inputMovie = launch.movie.mode;
        m_inputMoviePath = Common::FS::ToU8String(launch.movie.path);
    }
    if (m_listener != nullptr)
    {
        m_listener->OnGameStarted(launch.path);
    }
}

void EmulatorSession::AbortLaunch(const std::string & message)
{
    if (!ResetModules())
    {
        ReportError(Tr("Required modules failed to reload after stopping the game."));
        return;
    }
    SettingsStore::GetInstance().SetInt(NXCoreSetting::EmulationState, static_cast<int32_t>(EmulationState::Stopped));
    if (!message.empty())
    {
        ReportError(message);
    }
}

std::string EmulatorSession::LoadFailureMessage(const std::string & path) const
{
    const LoaderResultStatus result = static_cast<LoaderResultStatus>(SettingsStore::GetInstance().GetInt(NXCoreSetting::GameLoadResult));
    if (result == LoaderResultStatus::ErrorNoExeFS)
    {
        return Tr("This game has no usable executable (ExeFS).\n\nIf this copy requires an update, add its folder in Settings > Game directories, then enable the update in the game's details. If an update is already enabled, check that its files are complete and readable.\n\nGame: %1", {path});
    }
    if (result == LoaderResultStatus::ErrorBadNCAHeader)
    {
        return Tr("A game content file has an invalid or unreadable NCA header or filesystem. Check the base game and update files.\n\nGame: %1", {path});
    }
    if (result == LoaderResultStatus::ErrorNSPMissingProgramNCA ||
        result == LoaderResultStatus::ErrorXCIMissingProgramNCA)
    {
        return Tr("This package has no usable base program. Select the base game, and keep its required update enabled.\n\nGame: %1", {path});
    }
    if (result != LoaderResultStatus::ErrorNotInitialized)
    {
        return Tr("Could not load the game:\n%1\n\nLoader error: %2. Check that the game files are complete and that the required keys and firmware are available.", {path, std::to_string(static_cast<int>(result))});
    }
    return Tr("Could not load the game:\n%1", {path});
}

void EmulatorSession::EndShaderImport()
{
    m_importingShaders = false;
    SettingsStore::GetInstance().SetString(NXCoreSetting::ShaderImportFile, "");
}

void EmulatorSession::ReleaseModules()
{
    FinishStateWork();
    // Stopping or failing a launch ends an import session too.
    EndShaderImport();
    m_releasePending = false;
#ifdef __APPLE__
    m_idleTrimAt = 0;
#endif
    if (m_listener != nullptr)
    {
        m_listener->OnModulesReleasing();
    }
    m_notification.Close();
    SettingsStore::GetInstance().SetBool(NXCoreSetting::EmulationRunning, false);
    m_modules.ShutDown();
    SettingsStore::GetInstance().SetString(NXCoreSetting::GameTitleId, "");
    m_ownsGameTitle = false;
    m_callbackContext.reset();
    ++m_moduleGeneration;
    {
        std::lock_guard<std::mutex> lock(m_programEventsMutex);
        m_programEvents.clear();
    }
}

bool EmulatorSession::ResetModules()
{
    ReleaseModules();
    m_modules.Setup(m_renderWindow);
    m_notification.BindWindow(m_window);
    if (!m_modules.IsValid())
    {
        return false;
    }
    RegisterSystemCallbacks();
    if (m_viewportWidth != 0 && m_viewportHeight != 0)
    {
        m_modules.Modules().Video().UpdateFramebufferLayout(m_viewportWidth, m_viewportHeight);
    }
    if (m_listener != nullptr)
    {
        m_listener->OnModulesReady(false);
    }
    return true;
}

void EmulatorSession::RegisterSystemCallbacks()
{
    m_callbackContext = std::make_unique<CallbackContext>(CallbackContext{this, ++m_moduleGeneration});
    IOperatingSystem & os = m_modules.Modules().OperatingSystem();
    os.RegisterExecuteProgramCallback(ExecuteProgramCallback, m_callbackContext.get());
    os.RegisterExitCallback(ExitProgramCallback, m_callbackContext.get());
    if (m_keyboardApplet != nullptr || m_miiEditApplet != nullptr || m_errorApplet != nullptr || m_webBrowserApplet != nullptr)
    {
        os.SetFrontendApplets(nullptr, nullptr, m_errorApplet, m_miiEditApplet, nullptr, nullptr, nullptr, m_keyboardApplet, m_webBrowserApplet);
    }
}

void EmulatorSession::SetAppletHosts(ISoftwareKeyboardApplet * keyboard, IMiiEditApplet * miiEdit, IErrorApplet * error)
{
    m_keyboardApplet = keyboard;
    m_miiEditApplet = miiEdit;
    m_errorApplet = error;
    UpdateFrontendApplets();
}

void EmulatorSession::SetWebBrowser(IWebBrowserApplet * browser)
{
    m_webBrowserApplet = browser;
    UpdateFrontendApplets();
}

void EmulatorSession::UpdateFrontendApplets()
{
    if (m_modules.IsValid())
    {
        m_modules.Modules().OperatingSystem().SetFrontendApplets(nullptr, nullptr, m_errorApplet, m_miiEditApplet, nullptr, nullptr, nullptr, m_keyboardApplet, m_webBrowserApplet);
    }
}

void EmulatorSession::ProcessProgramEvents()
{
    std::deque<ProgramEvent> events;
    {
        std::lock_guard<std::mutex> lock(m_programEventsMutex);
        events.swap(m_programEvents);
    }
    for (const ProgramEvent & event : events)
    {
        if (event.generation != m_moduleGeneration)
        {
            continue;
        }
        const std::string path = SettingsStore::GetInstance().GetString(NXCoreSetting::GameFile);
        if (event.type == ProgramEvent::Type::Execute)
        {
            LoadProgram(path, static_cast<int32_t>(event.index), m_currentProgramIndex, ApplicationLaunchType::ApplicationInitiated, event.userChannel, {});
        }
        else if (m_currentProgramIndex != 0)
        {
            const int32_t previous = m_previousProgramIndex >= 0 ? m_previousProgramIndex : 0;
            LoadProgram(path, previous, m_currentProgramIndex, ApplicationLaunchType::ApplicationInitiated, {}, {});
        }
        else
        {
            EndInputMovieWithGame();
            Stop();
        }
    }
}

void EmulatorSession::ReportError(const std::string & message)
{
    if (m_listener != nullptr)
    {
        m_listener->OnSessionError(message);
    }
}

void EmulatorSession::CollectUserChannel(const uint8_t * data, uint32_t size, void * userData)
{
    UserChannel & channel = *static_cast<UserChannel *>(userData);
    if (data != nullptr && size != 0)
    {
        channel.emplace_back(data, data + size);
    }
    else
    {
        channel.emplace_back();
    }
}

void EmulatorSession::ExecuteProgramCallback(uint32_t index, void * userData)
{
    const CallbackContext & context = *static_cast<CallbackContext *>(userData);
    EmulatorSession & session = *context.session;
    ProgramEvent event{ProgramEvent::Type::Execute, context.generation, index, {}};
    session.m_modules.Modules().OperatingSystem().ExportUserChannel(CollectUserChannel, &event.userChannel);
    std::lock_guard<std::mutex> lock(session.m_programEventsMutex);
    session.m_programEvents.push_back(std::move(event));
}

void EmulatorSession::ExitProgramCallback(void * userData)
{
    const CallbackContext & context = *static_cast<CallbackContext *>(userData);
    EmulatorSession & session = *context.session;
    std::lock_guard<std::mutex> lock(session.m_programEventsMutex);
    session.m_programEvents.push_back({ProgramEvent::Type::Exit, context.generation, 0, {}});
}
