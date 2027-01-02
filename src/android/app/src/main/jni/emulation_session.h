#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <thread>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <nxemu-core/modules/system_modules.h>
#include <nxemu-core/play_time.h>
#include <nxemu-module-spec/operating_system.h>
#include <nxemu-module-spec/system_loader.h>
#include "android_render_window.h"

struct ANativeWindow;
class UiApplets;

class EmulationSession
{
public:
    static EmulationSession & GetInstance();

    PlayTimeRecords & PlayTime();

    void InitializeSystem();
    void ShutdownSystem();
    void FlushSettings();
    bool OwnsGameTitle() const { return m_owns_game_title; }

    std::string QueryRomMetadata(const std::string & path);
    bool ScanGameFiles(const std::vector<GameFileEntry> & files, IGameListScanCallback & callback);
    static std::string RomTitle(IRomInfo * rom);
    static std::string RomVersion(IRomInfo * rom);
    static std::vector<uint8_t> RomIcon(IRomInfo * rom);

    struct GameAddOn
    {
        enum class Kind
        {
            Update,
            AddOnContent,
            Mod,
        };
        Kind kind = Kind::Mod;
        std::string key;
        std::string name;
        std::string version;
        bool enabled = false;
    };

    struct GameProperties
    {
        bool readable = false;
        uint64_t programId = 0;
        std::string version;
        std::string developer;
        std::string modDirectory;
        std::vector<GameAddOn> addOns;
        std::string saveDirectory;
        std::string saveImportDirectory;
        uint64_t saveSize = 0;
        std::vector<SaveBackupInfo> saveBackups;
        std::string shaderDirectory;
        uint64_t shaderSize = 0;
    };

    GameProperties QueryGameProperties(const std::string & path, uint64_t program_id);
    void SetDisabledAddOns(uint64_t program_id, const std::vector<std::string> & names);
    std::string QueryRomInfo(const std::string & path, uint64_t program_id);
    bool CanOpenRom(const std::string & path, uint64_t program_id);

    std::array<double, 4> GetPerfStats();
    uint32_t GetShadersBuilding();
    std::string GetFirmwareVersion();
    std::string GetGameCardFirmwareUpdate(const std::string & path);
    bool RestoreSaveBackup(const SaveBackupInfo & backup);
    bool ExportSaveData(const std::string & save_directory, const std::string & zip_path);
    FirmwareInstallStatus InstallFirmware(const std::string & path, IFirmwareInstallObserver & observer);

    void SetOverlayButton(int port, int button_id, bool pressed);
    void SetOverlayJoystick(int port, int stick_id, float x, float y);
    void SetDeviceMotion(int port, uint64_t delta_microseconds, float gyro_x, float gyro_y, float gyro_z, float accel_x, float accel_y, float accel_z);
    void TouchPressed(int finger, float x, float y);
    void TouchMoved(int finger, float x, float y);
    void TouchReleased(int finger);
    int GetStyleIndex(int player_index);

    enum class ProgramEventResult
    {
        None,
        Reloaded,
        Exited,
        Failed,
    };

    bool Run(ANativeWindow * native_window, float pixel_ratio, const std::string & rom_path, uint64_t program_id);
    ProgramEventResult ProcessProgramEvents();
    void Stop();
    void SetPaused(bool paused);
    void TrimMemory();
    bool IsPaused();
    std::vector<int64_t> SaveStateTimes(); // of the running game, newest first
    // They run until the work is done and return an error, or nothing. A game that was paused goes on after a load.
    std::string SaveState();
    std::string LoadState(int64_t time);
    void SetNativeWindow(ANativeWindow * native_window);
    void SurfaceDestroyed();
    void SurfaceChanged();
    bool ReadAppletCapture(std::vector<uint8_t> & out, uint32_t & width, uint32_t & height);
    void AppletCaptureSize(uint32_t & width, uint32_t & height);

    ANativeWindow * NativeWindow() const;
    float PixelRatio() const;

    IOperatingSystem * OperatingSystem();
    SystemModules * Modules();

private:
    EmulationSession() = default;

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
        EmulationSession * session;
        IOperatingSystem * os;
        uint64_t generation;
    };

    void RestoreStubModulesLocked();
    IInputHost * RunningInputHostLocked();
    void LoadModules();
    void UnloadModules();
    void ReleaseGameTitle();
    bool StartProgramLocked(uint64_t program_id, int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type,
                            const UserChannel & user_channel);
    void QueueProgramEvent(ProgramEvent event);

    static void CollectUserChannel(const uint8_t * data, uint32_t size, void * userData);
    static void ExecuteProgramCallback(uint32_t index, void * userData);
    static void ExitProgramCallback(void * userData);

    mutable std::mutex m_mutex;
    // m_mutex can be held for a whole library scan, so saving settings only waits on module load and unload.
    std::mutex m_modules_mutex;
    // The modules stay while save data is exported: that can be long, and the UI needs m_mutex. Taken after m_mutex.
    std::mutex m_export_mutex;
    std::atomic<bool> m_owns_game_title = false;
    AndroidRenderWindow m_render_window;
    std::unique_ptr<SystemModules> m_system_modules;
    ANativeWindow * m_native_window = nullptr;
    float m_pixel_ratio = 1.0f;
    UiApplets * m_applets = nullptr;

    // Programs in a multi-program title (e.g. a collection's menu and its games) ask the frontend to load
    // another program from the same file, or to go back when they exit. See EmulatorSession on desktop.
    std::string m_rom_path;
    uint64_t m_program_id = 0;
    int32_t m_current_program_index = 0;
    int32_t m_previous_program_index = -1;
    std::unique_ptr<CallbackContext> m_callback_context;
    uint64_t m_module_generation = 0;
    std::mutex m_program_events_mutex;
    std::deque<ProgramEvent> m_program_events;

    std::string RunStateWork(bool saving, int64_t time);
    void SetPausedLocked(bool paused);

    // Held while a state is saved or loaded, with m_mutex free: the interface goes on, but the modules stay loaded.
    std::mutex m_state_work_mutex;
    bool m_state_work = false;
    bool m_paused_after_state_work = false;

    void CountPlayTime(uint64_t program_id);
    void PlayTimeTicker();

    std::unique_ptr<PlayTimeRecords> m_play_time;
    std::mutex m_play_time_mutex;
    uint64_t m_playing_program = 0;
    std::atomic<uint64_t> m_counting_program = 0;
    std::thread m_play_time_ticker;
    std::mutex m_ticker_mutex;
    std::condition_variable m_ticker_wake;
    bool m_ticker_stop = false;
};
