#pragma once
#include <SDL3/SDL.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <nxemu-core/modules/system_modules.h>
#include <nxemu-module-spec/base.h>
#include <nxemu-module-spec/operating_system.h>
#include <nxemu-module-spec/system_loader.h>
#include <string>
#include <thread>
#include <vector>

class UiNotification;

// Inputs to record or to replay from the start of a game
struct InputMovie
{
    InputMovieMode mode = InputMovieMode::None;
    std::string path;
};

class EmulatorSession final
{
public:
    enum class Phase
    {
        Idle,
        Loading,
        Running,
        Paused,
    };

    enum class StateWork
    {
        None,
        Saving,
        Loading,
        StartingRecording, // saves the state that it begins with
        StartingReplay,    // loads that state
    };

    class Listener
    {
    public:
        virtual void OnModulesReleasing() = 0;
        virtual void OnModulesReady(bool gameStarting) = 0;
        virtual void OnGameStarted(const std::string & path) = 0;
        virtual void OnSessionError(const std::string & message) = 0;
        // An import session stopped; error is empty when the shaders were imported.
        virtual void OnShaderImportFinished(const std::string & error) = 0;
        // error is empty when the state of the game was saved or loaded. When a movie could not start with
        // one, OnInputMovieEnded follows.
        virtual void OnStateWorkFinished(StateWork work, const std::string & error) = 0;
        // Recorded inputs were played to their end, or the recording or the replay stopped with an error.
        virtual void OnInputMovieEnded(InputMovieMode mode, const std::string & error) = 0;

    protected:
        ~Listener() = default;
    };

    EmulatorSession(IRenderWindow & renderWindow, UiNotification & notification, SDL_Window * window);
    ~EmulatorSession();

    // Ends the game and frees the modules; also done on destruction.
    void ShutDown();

    void SetListener(Listener * listener) { m_listener = listener; }
    // Handed to every emulated system the session creates.
    void SetAppletHosts(ISoftwareKeyboardApplet * keyboard, IMiiEditApplet * miiEdit, IErrorApplet * error);
    void SetWebBrowser(IWebBrowserApplet * browser);

    bool Initialise();
    bool IsValid() const { return m_modules.IsValid(); }
    ISystemModules & Modules() { return m_modules.Modules(); }
    void FlushSettings();
    IRomInfo * CachedGameInfo(const std::string & path) const { return m_modules.CachedGameInfo(path.c_str()); }

    bool LoadGame(const std::string & path, int32_t programIndex = 0, InputMovie movie = {});
    // Loads the game only to import a shader file into its cache and build it, then stops.
    bool ImportShaders(const std::string & path, const std::string & file);
    bool ImportingShaders() const { return m_importingShaders; }
    InputMovieMode CurrentInputMovie() const { return m_inputMovie; }
    void StopInputMovie();
    // Records from now on, or goes back to where a recording of this kind began and replays it.
    void RecordInputs(const std::filesystem::path & path) { StartStateWork(StateWork::StartingRecording, path); }
    void ReplayInputs(const std::filesystem::path & path) { StartStateWork(StateWork::StartingReplay, path); }
    void Stop();
    void TogglePause();
    // Saves or loads the state of the game on another thread. The listener learns how it went.
    void SaveState(const std::filesystem::path & path) { StartStateWork(StateWork::Saving, path); }
    void LoadState(const std::filesystem::path & path) { StartStateWork(StateWork::Loading, path); }
    StateWork CurrentStateWork() const { return m_stateWork; }
    void StopAfterStateWork(); // Stops the game without waiting on this thread for a state that is saved or loaded
    bool IsRunning() const;
    bool IsLaunching() const;
    bool ReleasePending() const { return m_releasePending; }
    bool OwnsGameTitle() const { return m_ownsGameTitle; }
    bool IsPaused();
    Phase CurrentPhase() const;

    void Update(bool releaseStoppedResources = true);
    void HandleKey(const SDL_KeyboardEvent & event);
    void SetViewportSize(uint32_t width, uint32_t height);

private:
    EmulatorSession(const EmulatorSession &) = delete;
    EmulatorSession & operator=(const EmulatorSession &) = delete;

    using UserChannel = std::vector<std::vector<uint8_t>>;

    struct ProgramEvent
    {
        enum class Type
        {
            Execute,
            Exit,
        };
        Type type;
        uint64_t generation;
        uint32_t index;
        UserChannel userChannel;
    };

    struct CallbackContext
    {
        EmulatorSession * session;
        uint64_t generation;
    };

    struct PendingLaunch
    {
        std::string path;
        uint64_t programId = 0;
        int32_t programIndex = 0;
        int32_t previousProgramIndex = -1;
        ApplicationLaunchType launchType = ApplicationLaunchType::FrontendInitiated;
        UserChannel userChannel;
        InputMovie movie;
        std::chrono::steady_clock::time_point started;
        std::string error; // why it could not be prepared, when that is not the fault of the game
    };

    bool LoadProgram(const std::string & path, int32_t programIndex, int32_t previousProgramIndex,
                     ApplicationLaunchType launchType, const UserChannel & userChannel, InputMovie movie);
    void StartStateWork(StateWork work, const std::filesystem::path & path);
    std::string RunStateWork(StateWork work, const std::filesystem::path & path); // returns the error
    void FinishStateWork();
    void FinishLaunch();
    void AbortLaunch(const std::string & message);
    std::string LoadFailureMessage(const std::string & path) const;
    void ReleaseModules();
    void EndShaderImport();
    void UpdateInputMovie();
    void EndInputMovieWithGame();
    bool ResetModules();
    void RegisterSystemCallbacks();
    void UpdateFrontendApplets();
    void ProcessProgramEvents();
    void ReportError(const std::string & message);

    static bool PrepareLaunch(void * userData);
    static void CollectUserChannel(const uint8_t * data, uint32_t size, void * userData);
    static void ExecuteProgramCallback(uint32_t index, void * userData);
    static void ExitProgramCallback(void * userData);

    IRenderWindow & m_renderWindow;
    UiNotification & m_notification;
    SDL_Window * m_window;
    Listener * m_listener = nullptr;
    ISoftwareKeyboardApplet * m_keyboardApplet = nullptr;
    IMiiEditApplet * m_miiEditApplet = nullptr;
    IErrorApplet * m_errorApplet = nullptr;
    IWebBrowserApplet * m_webBrowserApplet = nullptr;
    SystemModules m_modules;
    std::mutex m_programEventsMutex;
    std::deque<ProgramEvent> m_programEvents;
    std::unique_ptr<CallbackContext> m_callbackContext;
    PendingLaunch m_pendingLaunch;
    bool m_launchCancelled = false;
    uint64_t m_moduleGeneration = 0;
    int32_t m_currentProgramIndex = 0;
    int32_t m_previousProgramIndex = -1;
    uint32_t m_viewportWidth = 0;
    uint32_t m_viewportHeight = 0;
    bool m_releasePending = false;
    bool m_ownsGameTitle = false;
    bool m_importingShaders = false;
    StateWork m_stateWork = StateWork::None;
    std::thread m_stateThread;
    std::atomic<bool> m_stateDone{false};
    bool m_stopAfterStateWork = false;
    std::string m_stateError;
    InputMovieMode m_inputMovie = InputMovieMode::None;
    std::filesystem::path m_inputMoviePath; // of the one that started with the game
#ifdef __APPLE__
    uint64_t m_idleTrimAt = 0;
#endif
};
