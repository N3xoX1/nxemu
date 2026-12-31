#include "emulation_session.h"
#include "ui/ui_applets.h"

#include <android/log.h>
#include <android/native_window.h>
#include <cstdio>
#include <vector>

#include <common/base64.h>
#include <common/json.h>
#include <yuzu_common/android/java_bridge.h>
#include <filesystem>
#include <map>
#include <yuzu_common/fs/fs.h>
#include <yuzu_common/fs/path_util.h>
#include <nxemu-core/settings/core_settings.h>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu-module-spec/base.h>
#include <nxemu-module-spec/operating_system.h>
#include <nxemu-module-spec/system_loader.h>
#include <nxemu-module-spec/video.h>
#include <nxemu/ui/applets/applet_input.h>
#include <nxemu/ui/library/save_states.h>

namespace
{
    constexpr const char * kLogTag = "NxEmu";
    constexpr uint32_t kMaxArtworkBytes = 16 * 1024 * 1024;

    std::vector<uint8_t> ReadRomImage(IRomInfo * rom, LoaderResultStatus (IRomInfo::*reader)(uint8_t *, uint32_t *))
    {
        if (rom == nullptr)
        {
            return {};
        }
        uint32_t size = 0;
        LoaderResultStatus status = (rom->*reader)(nullptr, &size);
        if (status != LoaderResultStatus::Success || size == 0 || size >= kMaxArtworkBytes)
        {
            return {};
        }
        std::vector<uint8_t> data(size);
        status = (rom->*reader)(data.data(), &size);
        if (status != LoaderResultStatus::Success || size == 0)
        {
            return {};
        }
        data.resize(size);
        return data;
    }

    std::string EncodeRomImage(IRomInfo * rom, LoaderResultStatus (IRomInfo::*reader)(uint8_t *, uint32_t *))
    {
        const std::vector<uint8_t> data = ReadRomImage(rom, reader);
        return data.empty() ? std::string() : base64_encode(data.data(), data.size());
    }

    std::string ReadRomText(IRomInfo * rom, LoaderResultStatus (IRomInfo::*reader)(char *, uint32_t *))
    {
        if (rom == nullptr)
        {
            return {};
        }
        std::string text;
        uint32_t size = 0;
        LoaderResultStatus status = (rom->*reader)(nullptr, &size);
        if (status == LoaderResultStatus::Success && size > 0 && size < 1024 * 1024)
        {
            text.resize(size);
            status = (rom->*reader)(text.data(), &size);
            if (status != LoaderResultStatus::Success)
            {
                text.clear();
            }
        }
        if (const auto nul = text.find('\0'); nul != std::string::npos)
        {
            text.resize(nul);
        }
        return text;
    }

    uint64_t DirectorySize(const std::filesystem::path & directory)
    {
        uint64_t size = 0;
        std::error_code error;
        for (std::filesystem::recursive_directory_iterator entry(directory, error), end; !error && entry != end; entry.increment(error))
        {
            std::error_code entryError;
            if (entry->is_regular_file(entryError))
            {
                size += entry->file_size(entryError);
            }
        }
        return size;
    }

    void FindSaveDirectories(const std::string & title_id, std::string & existing, std::string & import)
    {
        const std::filesystem::path all = Common::FS::GetYuzuPath(Common::FS::YuzuPath::NANDDir) / "user/save";
        const std::filesystem::path users = all / "0000000000000000";
        std::map<std::filesystem::path, size_t> saves;
        std::error_code error;
        // The game uses this layout, of newer versions, if it is there.
        for (std::filesystem::directory_iterator user(all / "account", error), end; !error && existing.empty() && user != end; user.increment(error))
        {
            std::error_code entryError;
            if (std::filesystem::is_directory(user->path() / title_id / "0", entryError))
            {
                existing = Common::FS::PathToUTF8String(user->path() / title_id / "0");
            }
        }
        for (std::filesystem::directory_iterator user(users, error), end; !error && user != end; user.increment(error))
        {
            std::error_code entryError;
            if (!user->is_directory(entryError))
            {
                continue;
            }
            if (existing.empty() && std::filesystem::is_directory(user->path() / title_id, entryError))
            {
                existing = Common::FS::PathToUTF8String(user->path() / title_id);
            }
            size_t count = 0;
            for (std::filesystem::directory_iterator game(user->path(), entryError), gamesEnd; !entryError && game != gamesEnd; game.increment(entryError))
            {
                count++;
            }
            saves[user->path()] = count;
        }
        if (existing.empty() && std::filesystem::is_directory(all / "device" / title_id / "0", error))
        {
            existing = Common::FS::PathToUTF8String(all / "device" / title_id / "0");
        }
        if (!existing.empty())
        {
            import = existing;
            return;
        }
        const auto most = std::max_element(saves.begin(), saves.end(), [](const auto & a, const auto & b) { return a.second < b.second; });
        if (most != saves.end() && most->second != 0)
        {
            import = Common::FS::PathToUTF8String(most->first / title_id);
        }
    }

    std::string ReadRomTitle(IRomInfo * rom)
    {
        return ReadRomText(rom, &IRomInfo::ReadTitle);
    }
}

EmulationSession & EmulationSession::GetInstance()
{
    static EmulationSession instance;
    return instance;
}

PlayTimeRecords & EmulationSession::PlayTime()
{
    std::lock_guard lock(m_play_time_mutex);
    if (!m_play_time)
    {
        m_play_time = std::make_unique<PlayTimeRecords>(Common::FS::GetYuzuPath(Common::FS::YuzuPath::PlayTimeDir) / "play_time.json");
    }
    return *m_play_time;
}

void EmulationSession::CountPlayTime(uint64_t program_id)
{
    m_counting_program = program_id;
    PlayTime().SetPlaying(program_id);
}

void EmulationSession::PlayTimeTicker()
{
    std::unique_lock lock(m_ticker_mutex);
    while (!m_ticker_wake.wait_for(lock, std::chrono::minutes(1), [this] { return m_ticker_stop; }))
    {
        const uint64_t program_id = m_counting_program;
        if (program_id != 0)
        {
            PlayTime().SetPlaying(program_id);
        }
    }
}

void EmulationSession::InitializeSystem()
{
    if (!m_play_time_ticker.joinable())
    {
        m_ticker_stop = false;
        m_play_time_ticker = std::thread([this] { PlayTimeTicker(); });
    }
    std::lock_guard lock(m_mutex);
    SettingsStore::GetInstance().SetBool(NXCoreSetting::EmulationRunning, false);
    RestoreStubModulesLocked();
    if (m_system_modules && m_system_modules->IsValid())
    {
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "SystemModules: setup OK");
    }
    else
    {
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "SystemModules: setup incomplete — ROM metadata will be unavailable");
        UnloadModules();
    }
}

void EmulationSession::ShutdownSystem()
{
    CountPlayTime(0);
    {
        std::lock_guard ticker_lock(m_ticker_mutex);
        m_ticker_stop = true;
    }
    m_ticker_wake.notify_all();
    if (m_play_time_ticker.joinable())
    {
        m_play_time_ticker.join();
    }
    std::lock_guard lock(m_mutex);
    SettingsStore::GetInstance().SetBool(NXCoreSetting::EmulationRunning, false);
    UnloadModules();
    ReleaseGameTitle();
    m_render_window.ClearSurface();
    m_native_window = nullptr;
    m_pixel_ratio = 1.0f;
}

void EmulationSession::RestoreStubModulesLocked()
{
    m_playing_program = 0;
    CountPlayTime(0);
    UnloadModules();
    ReleaseGameTitle();
    {
        std::lock_guard events_lock(m_program_events_mutex);
        m_program_events.clear();
        m_module_generation++;
    }
    m_render_window.ClearSurface();
    m_native_window = nullptr;
    m_pixel_ratio = 1.0f;
    LoadModules();
}

void EmulationSession::LoadModules()
{
    std::lock_guard lock(m_modules_mutex);
    m_system_modules = std::make_unique<SystemModules>();
    m_system_modules->Setup(m_render_window);
}

void EmulationSession::UnloadModules()
{
    if (m_applets != nullptr)
    {
        m_applets->Detach();
    }
    {
        std::scoped_lock lock(m_state_work_mutex, m_export_mutex, m_modules_mutex);
        m_system_modules.reset();
    }
    if (m_applets != nullptr)
    {
        m_applets->SystemFreed();
    }
}

void EmulationSession::ReleaseGameTitle()
{
    SettingsStore::GetInstance().SetString(NXCoreSetting::GameTitleId, "");
    m_owns_game_title = false;
}

void EmulationSession::FlushSettings()
{
    std::lock_guard lock(m_modules_mutex);
    if (m_system_modules)
    {
        m_system_modules->FlushSettings();
    }
    else
    {
        SaveCoreSetting();
    }
}

bool EmulationSession::Run(ANativeWindow * native_window, float pixel_ratio, const std::string & rom_path, uint64_t program_id)
{
    UiApplets * const applets = UiApplets::Get();
    std::lock_guard lock(m_mutex);
    m_applets = applets;
    m_render_window.SetPaused(false);
    SettingsStore::GetInstance().SetBool(NXCoreSetting::EmulationRunning, false);
    uint64_t title_id = 0;
    if (m_system_modules && m_system_modules->IsValid())
    {
        if (IRomInfo * rom = m_system_modules->Modules().Systemloader().RomInfo(rom_path.c_str(), program_id, 0))
        {
            if (rom->ReadProgramId(title_id) != LoaderResultStatus::Success)
            {
                title_id = 0;
            }
            rom->Release();
        }
    }
    UnloadModules();

    if (native_window == nullptr)
    {
        RestoreStubModulesLocked();
        return false;
    }

    m_native_window = native_window;
    m_pixel_ratio = pixel_ratio > 0.f ? pixel_ratio : 1.0f;
    m_render_window.AttachSurface(native_window, m_pixel_ratio);
    m_owns_game_title = true;
    char title_text[17] = "";
    if (title_id != 0)
    {
        std::snprintf(title_text, sizeof(title_text), "%016llX", static_cast<unsigned long long>(title_id));
    }
    SettingsStore::GetInstance().SetString(NXCoreSetting::GameTitleId, title_text);
    LoadModules();

    if (!m_system_modules->IsValid())
    {
        RestoreStubModulesLocked();
        return false;
    }

    const int native_w = ANativeWindow_getWidth(m_native_window);
    const int native_h = ANativeWindow_getHeight(m_native_window);
    if (native_w > 0 && native_h > 0)
    {
        m_system_modules->Modules().Video().UpdateFramebufferLayout(static_cast<uint32_t>(native_w),
                                                                 static_cast<uint32_t>(native_h));
    }

    m_rom_path = rom_path;
    m_program_id = program_id;
    m_playing_program = 0;
    if (!StartProgramLocked(program_id, 0, -1, ApplicationLaunchType::FrontendInitiated, {}))
    {
        RestoreStubModulesLocked();
        return false;
    }
    if (IRomInfo * loaded = m_system_modules->Modules().Systemloader().LoadedRomInfo())
    {
        uint64_t loaded_id = 0;
        if (loaded->ReadProgramId(loaded_id) == LoaderResultStatus::Success)
        {
            m_playing_program = loaded_id;
        }
        loaded->Release();
    }
    CountPlayTime(m_playing_program);
    return true;
}

bool EmulationSession::StartProgramLocked(uint64_t program_id, int32_t program_index, int32_t previous_program_index,
                                          ApplicationLaunchType launch_type, const UserChannel & user_channel)
{
    if (!m_system_modules)
    {
        SettingsStore::GetInstance().SetBool(NXCoreSetting::EmulationRunning, false);
        LoadModules();
        if (!m_system_modules->IsValid())
        {
            return false;
        }
        const int native_w = m_native_window != nullptr ? ANativeWindow_getWidth(m_native_window) : 0;
        const int native_h = m_native_window != nullptr ? ANativeWindow_getHeight(m_native_window) : 0;
        if (native_w > 0 && native_h > 0)
        {
            m_system_modules->Modules().Video().UpdateFramebufferLayout(static_cast<uint32_t>(native_w), static_cast<uint32_t>(native_h));
        }
    }

    IOperatingSystem & os = m_system_modules->Modules().OperatingSystem();
    m_callback_context = std::make_unique<CallbackContext>(CallbackContext{this, &os, ++m_module_generation});
    os.RegisterExecuteProgramCallback(ExecuteProgramCallback, m_callback_context.get());
    os.RegisterExitCallback(ExitProgramCallback, m_callback_context.get());
    if (m_applets != nullptr)
    {
        m_applets->Attach(m_system_modules->Modules());
    }
    for (const std::vector<uint8_t> & entry : user_channel)
    {
        os.PushUserChannelEntry(entry.data(), static_cast<uint32_t>(entry.size()));
    }

    if (!m_system_modules->Modules().Systemloader().LoadRom(m_rom_path.c_str(), program_id, program_index, previous_program_index, launch_type))
    {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "LoadRom failed for program %d of %s", program_index, m_rom_path.c_str());
        return false;
    }
    m_current_program_index = program_index;
    m_previous_program_index = previous_program_index;
    return true;
}

EmulationSession::ProgramEventResult EmulationSession::ProcessProgramEvents()
{
    std::deque<ProgramEvent> events;
    {
        std::lock_guard lock(m_program_events_mutex);
        events.swap(m_program_events);
    }
    std::lock_guard lock(m_mutex);
    ProgramEventResult result = ProgramEventResult::None;
    for (const ProgramEvent & event : events)
    {
        if (event.generation != m_module_generation || !m_system_modules || !m_system_modules->IsValid())
        {
            continue;
        }
        int32_t index = 0;
        const int32_t previous = m_current_program_index;
        if (event.type == ProgramEvent::Type::Execute)
        {
            index = static_cast<int32_t>(event.index);
        }
        else if (m_current_program_index != 0)
        {
            index = m_previous_program_index >= 0 ? m_previous_program_index : 0;
        }
        else
        {
            return ProgramEventResult::Exited;
        }

        UnloadModules();
        if (!StartProgramLocked(m_program_id, index, previous, ApplicationLaunchType::ApplicationInitiated,
                                event.type == ProgramEvent::Type::Execute ? event.userChannel : UserChannel{}))
        {
            return ProgramEventResult::Failed;
        }
        result = ProgramEventResult::Reloaded;
    }
    return result;
}

void EmulationSession::QueueProgramEvent(ProgramEvent event)
{
    {
        std::lock_guard lock(m_program_events_mutex);
        m_program_events.push_back(std::move(event));
    }
    if (JNIEnv * env = GetEnvForThread(); env != nullptr)
    {
        CallNativeLibrary(env, "onProgramEvent", "()V");
    }
}

void EmulationSession::CollectUserChannel(const uint8_t * data, uint32_t size, void * userData)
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

void EmulationSession::ExecuteProgramCallback(uint32_t index, void * userData)
{
    const CallbackContext & context = *static_cast<CallbackContext *>(userData);
    ProgramEvent event{ProgramEvent::Type::Execute, context.generation, index, {}};
    context.os->ExportUserChannel(CollectUserChannel, &event.userChannel);
    context.session->QueueProgramEvent(std::move(event));
}

void EmulationSession::ExitProgramCallback(void * userData)
{
    const CallbackContext & context = *static_cast<CallbackContext *>(userData);
    context.session->QueueProgramEvent({ProgramEvent::Type::Exit, context.generation, 0, {}});
}

void EmulationSession::Stop()
{
    std::lock_guard lock(m_mutex);
    m_render_window.SetPaused(true);
    SettingsStore::GetInstance().SetBool(NXCoreSetting::EmulationRunning, false);
    RestoreStubModulesLocked();
}

void EmulationSession::SetPaused(bool paused)
{
    std::lock_guard lock(m_mutex);
    if (m_state_work)
    {
        m_paused_after_state_work = paused;
        return;
    }
    SetPausedLocked(paused);
}

void EmulationSession::SetPausedLocked(bool paused)
{
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return;
    }
    IOperatingSystem & os = m_system_modules->Modules().OperatingSystem();
    if (!os.IsPoweredOn())
    {
        return;
    }
    os.SetEmulationPaused(paused);
    m_render_window.SetPaused(paused);
    CountPlayTime(paused ? 0 : m_playing_program);
}

void EmulationSession::TrimMemory()
{
    std::lock_guard lock(m_mutex);
    if (m_system_modules && m_system_modules->IsValid() &&
        SettingsStore::GetInstance().GetBool(NXCoreSetting::EmulationRunning))
    {
        const bool paused = m_system_modules->Modules().OperatingSystem().IsEmulationPaused();
        m_system_modules->Modules().Video().TrimMemory(paused);
    }
}

bool EmulationSession::IsPaused()
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return false;
    }
    return m_state_work ? m_paused_after_state_work : m_system_modules->Modules().OperatingSystem().IsEmulationPaused();
}

std::vector<int64_t> EmulationSession::SaveStateTimes()
{
    std::vector<int64_t> times;
    std::lock_guard lock(m_mutex);
    if (m_system_modules && m_system_modules->IsValid())
    {
        for (const SaveStates::Entry & state : SaveStates::List(m_system_modules->Modules().OperatingSystem().GetProgramId()))
        {
            times.push_back(state.time);
        }
    }
    return times;
}

std::string EmulationSession::SaveState()
{
    return RunStateWork(true, 0);
}

std::string EmulationSession::LoadState(int64_t time)
{
    return RunStateWork(false, time);
}

std::string EmulationSession::RunStateWork(bool saving, int64_t time)
{
    std::unique_lock lock(m_mutex);
    if (m_state_work || !m_system_modules || !m_system_modules->IsValid() || !m_system_modules->Modules().OperatingSystem().IsPoweredOn())
    {
        return "No game is running";
    }
    IOperatingSystem & os = m_system_modules->Modules().OperatingSystem();
    const uint64_t program_id = os.GetProgramId();
    std::filesystem::path file;
    if (saving)
    {
        file = SaveStates::NewFile(program_id);
    }
    else
    {
        for (const SaveStates::Entry & state : SaveStates::List(program_id))
        {
            if (state.time == time)
            {
                file = state.path;
            }
        }
    }
    const bool was_paused = os.IsEmulationPaused();
    m_paused_after_state_work = was_paused && saving;
    m_state_work = true;
    std::unique_lock work_lock(m_state_work_mutex);
    lock.unlock();

    char error[256] = {};
    const std::string path = Common::FS::PathToUTF8String(file);
    const bool done = saving ? os.SaveState(path.c_str(), error, sizeof(error)) : os.LoadState(path.c_str(), error, sizeof(error));
    if (done && saving)
    {
        SaveStates::RemoveOld(program_id);
    }

    work_lock.unlock();
    lock.lock();
    m_state_work = false;
    if (!done && was_paused)
    {
        // The game that was paused is still there.
        m_paused_after_state_work = true;
    }
    SetPausedLocked(m_paused_after_state_work);
    return done ? std::string() : std::string(error);
}

void EmulationSession::SetNativeWindow(ANativeWindow * native_window)
{
    std::lock_guard lock(m_mutex);
    m_render_window.AttachSurface(native_window, m_pixel_ratio);
    m_native_window = native_window;
}

void EmulationSession::SurfaceDestroyed()
{
    std::lock_guard lock(m_mutex);
    const bool keep_running = m_system_modules && m_system_modules->IsValid() &&
                              SettingsStore::GetInstance().GetBool(NXCoreSetting::EmulationRunning);
    m_render_window.SuppressPresentation();
    if (keep_running)
    {
        m_system_modules->Modules().Video().NotifyWindowChanged();
    }
}

void EmulationSession::SurfaceChanged()
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid() || m_native_window == nullptr)
    {
        return;
    }
    if (!SettingsStore::GetInstance().GetBool(NXCoreSetting::EmulationRunning))
    {
        return;
    }
    IVideo & video = m_system_modules->Modules().Video();
    video.NotifyWindowChanged();
    const int native_w = ANativeWindow_getWidth(m_native_window);
    const int native_h = ANativeWindow_getHeight(m_native_window);
    if (native_w > 0 && native_h > 0)
    {
        video.UpdateFramebufferLayout(static_cast<uint32_t>(native_w), static_cast<uint32_t>(native_h));
    }
}

bool EmulationSession::ReadAppletCapture(std::vector<uint8_t> & out, uint32_t & width, uint32_t & height)
{
    IVideo * video = nullptr;
    {
        std::lock_guard lock(m_mutex);
        if (!m_system_modules || !m_system_modules->IsValid())
        {
            return false;
        }
        video = &m_system_modules->Modules().Video();
    }
    out = ReadGamePicture(*video, width, height);
    return !out.empty();
}

void EmulationSession::AppletCaptureSize(uint32_t & width, uint32_t & height)
{
    width = 0;
    height = 0;
    IVideo * video = nullptr;
    {
        std::lock_guard lock(m_mutex);
        if (!m_system_modules || !m_system_modules->IsValid())
        {
            return;
        }
        video = &m_system_modules->Modules().Video();
    }
    video->GetLinearAppletCaptureBuffer(nullptr, 0, &width, &height);
}

ANativeWindow * EmulationSession::NativeWindow() const
{
    std::lock_guard lock(m_mutex);
    return m_native_window;
}

float EmulationSession::PixelRatio() const
{
    std::lock_guard lock(m_mutex);
    return m_pixel_ratio;
}

std::string EmulationSession::QueryRomMetadata(const std::string & path)
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return {};
    }

    ISystemloader & loader = m_system_modules->Modules().Systemloader();
    IRomInfo * const rom = loader.RomInfo(path.c_str(), 0, 0);
    if (rom == nullptr)
    {
        return {};
    }

    const LoaderFileType file_type = rom->GetFileType();

    uint64_t program_id = 0;
    const LoaderResultStatus pid_res = rom->ReadProgramId(program_id);
    const bool have_pid = pid_res == LoaderResultStatus::Success;

    const std::string title = ReadRomTitle(rom);
    const std::string icon_b64 = EncodeRomImage(rom, &IRomInfo::ReadIcon);

    rom->Release();

    char pid_hex[17];
    if (have_pid)
    {
        snprintf(pid_hex, sizeof(pid_hex), "%016llx", (unsigned long long)program_id);
    }
    else
    {
        snprintf(pid_hex, sizeof(pid_hex), "0");
    }

    JsonValue obj(JsonValueType::Object);
    obj["path"] = path;
    obj["title"] = title;
    obj["programId"] = pid_hex;
    obj["fileType"] = static_cast<int>(file_type);
    obj["icon"] = icon_b64;
    obj["error"] = JsonValue();
    return JsonStyledWriter().write(obj);
}

bool EmulationSession::ScanGameFiles(const std::vector<GameFileEntry> & files, IGameListScanCallback & callback)
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return false;
    }
    return m_system_modules->Modules().Systemloader().ScanGameFiles(files.data(), static_cast<uint32_t>(files.size()), callback);
}

std::string EmulationSession::RomTitle(IRomInfo * rom)
{
    return ReadRomTitle(rom);
}

std::string EmulationSession::RomVersion(IRomInfo * rom)
{
    return ReadRomText(rom, &IRomInfo::ReadDisplayVersion);
}

std::vector<uint8_t> EmulationSession::RomIcon(IRomInfo * rom)
{
    return ReadRomImage(rom, &IRomInfo::ReadIcon);
}

EmulationSession::GameProperties EmulationSession::QueryGameProperties(const std::string & path, uint64_t program_id)
{
    std::lock_guard lock(m_mutex);
    GameProperties properties;
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return properties;
    }
    ISystemloader & loader = m_system_modules->Modules().Systemloader();
    IRomInfo * const rom = loader.RomInfo(path.c_str(), program_id, 0);
    if (rom == nullptr)
    {
        return properties;
    }
    if (rom->ReadProgramId(properties.programId) != LoaderResultStatus::Success || properties.programId == 0)
    {
        rom->Release();
        return properties;
    }
    properties.readable = true;
    properties.version = ReadRomText(rom, &IRomInfo::ReadDisplayVersion);

    loader.ManualContentProvider().ClearAllEntries();
    rom->PrepareManualContent();
    if (IFileSysNACP * control = rom->GetControlMetadata())
    {
        properties.developer = control->GetDeveloperName() != nullptr ? control->GetDeveloperName() : "";
        control->Release();
    }
    std::vector<GamePatchInfo> patches(rom->GetGamePatches(nullptr, 0));
    patches.resize(rom->GetGamePatches(patches.data(), static_cast<uint32_t>(patches.size())));
    rom->Release();
    for (const GamePatchInfo & patch : patches)
    {
        const GameAddOn::Kind kind = patch.type == GamePatchType::Update         ? GameAddOn::Kind::Update
                                     : patch.type == GamePatchType::AddOnContent ? GameAddOn::Kind::AddOnContent
                                                                                 : GameAddOn::Kind::Mod;
        properties.addOns.push_back({kind, patch.key[0] != '\0' ? patch.key : patch.name, patch.name, patch.version, patch.enabled});
    }

    char title_id[17];
    snprintf(title_id, sizeof(title_id), "%016llX", static_cast<unsigned long long>(properties.programId));
    properties.modDirectory = Common::FS::PathToUTF8String(Common::FS::GetYuzuPath(Common::FS::YuzuPath::LoadDir) / title_id);

    FindSaveDirectories(title_id, properties.saveDirectory, properties.saveImportDirectory);
    if (!properties.saveDirectory.empty())
    {
        properties.saveSize = DirectorySize(std::filesystem::path{Common::FS::ToU8String(properties.saveDirectory)});
    }

    if (properties.programId != 0)
    {
        properties.saveBackups.resize(32);
        properties.saveBackups.resize(loader.GetSaveBackups(properties.programId, nullptr, properties.saveBackups.data(),
                                                            static_cast<uint32_t>(properties.saveBackups.size())));
    }

    char cache_id[17];
    snprintf(cache_id, sizeof(cache_id), "%016llx", static_cast<unsigned long long>(properties.programId));
    const std::filesystem::path shaders = Common::FS::GetYuzuPath(Common::FS::YuzuPath::ShaderDir) / cache_id;
    std::error_code error;
    if (std::filesystem::is_directory(shaders, error))
    {
        properties.shaderDirectory = Common::FS::PathToUTF8String(shaders);
        properties.shaderSize = DirectorySize(shaders);
    }
    return properties;
}

void EmulationSession::SetDisabledAddOns(uint64_t program_id, const std::vector<std::string> & names)
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid() || program_id == 0)
    {
        return;
    }
    std::vector<const char *> pointers;
    for (const std::string & name : names)
    {
        pointers.push_back(name.c_str());
    }
    m_system_modules->Modules().Systemloader().SetDisabledAddons(program_id, pointers.data(), static_cast<uint32_t>(pointers.size()));
}

std::string EmulationSession::QueryRomInfo(const std::string & path, uint64_t program_id)
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return {};
    }

    ISystemloader & loader = m_system_modules->Modules().Systemloader();
    IRomInfo * rom = nullptr;
    if (!path.empty())
    {
        rom = loader.RomInfo(path.c_str(), program_id, 0);
    }
    if (rom == nullptr)
    {
        rom = loader.LoadedRomInfo();
    }
    if (rom == nullptr)
    {
        return {};
    }

    JsonValue obj(JsonValueType::Object);
    obj["title"] = ReadRomTitle(rom);
    obj["icon"] = EncodeRomImage(rom, &IRomInfo::ReadIcon);
    obj["logo"] = EncodeRomImage(rom, &IRomInfo::ReadLogo);
    obj["banner"] = EncodeRomImage(rom, &IRomInfo::ReadBanner);
    rom->Release();
    return JsonStyledWriter().write(obj);
}

bool EmulationSession::CanOpenRom(const std::string & path, uint64_t program_id)
{
    std::lock_guard lock(m_mutex);
    if (path.empty() || !m_system_modules || !m_system_modules->IsValid())
    {
        return false;
    }
    IRomInfo * rom = m_system_modules->Modules().Systemloader().RomInfo(path.c_str(), program_id, 0);
    if (rom == nullptr)
    {
        return false;
    }
    rom->Release();
    return true;
}

std::array<double, 4> EmulationSession::GetPerfStats()
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return {0.0, 0.0, 0.0, 0.0};
    }
    IOperatingSystem & os = m_system_modules->Modules().OperatingSystem();
    if (!os.IsPoweredOn())
    {
        return {0.0, 0.0, 0.0, 0.0};
    }
    const PerfStatsResults results = os.GetAndResetPerfStats();
    return {results.system_fps, results.average_game_fps, results.frametime, results.emulation_speed};
}

uint32_t EmulationSession::GetShadersBuilding()
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return 0;
    }
    return m_system_modules->Modules().Video().ShadersBuilding();
}

std::string EmulationSession::GetFirmwareVersion()
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return "N/A";
    }
    char buffer[32]{};
    const uint32_t length =
        m_system_modules->Modules().Systemloader().GetInstalledFirmwareDisplayVersion(buffer, sizeof(buffer));
    if (length == 0)
    {
        return "N/A";
    }
    return std::string(buffer, length);
}

std::string EmulationSession::GetGameCardFirmwareUpdate(const std::string & path)
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return {};
    }
    char version[64]{};
    const uint32_t length = m_system_modules->Modules().Systemloader().GetGameCardFirmwareUpdate(path.c_str(), version, sizeof(version));
    return std::string(version, length);
}

bool EmulationSession::RestoreSaveBackup(const SaveBackupInfo & backup)
{
    std::lock_guard lock(m_mutex);
    return m_system_modules && m_system_modules->IsValid() &&
           m_system_modules->Modules().Systemloader().RestoreSaveBackup(backup);
}

bool EmulationSession::ExportSaveData(const std::string & save_directory, const std::string & zip_path)
{
    std::unique_lock lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return false;
    }
    std::lock_guard export_lock(m_export_mutex);
    ISystemloader & loader = m_system_modules->Modules().Systemloader();
    lock.unlock();
    return loader.ExportSaveData(save_directory.c_str(), zip_path.c_str());
}

FirmwareInstallStatus EmulationSession::InstallFirmware(const std::string & path, IFirmwareInstallObserver & observer)
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return FirmwareInstallStatus::StorageUnavailable;
    }
    char version[64]{};
    return m_system_modules->Modules().Systemloader().InstallFirmwarePackage(path.c_str(), &observer, version, sizeof(version));
}

IInputHost * EmulationSession::RunningInputHostLocked()
{
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return nullptr;
    }
    if (!m_system_modules->Modules().OperatingSystem().IsPoweredOn())
    {
        return nullptr;
    }
    return &m_system_modules->Modules().Input().Host();
}

void EmulationSession::SetOverlayButton(int port, int button_id, bool pressed)
{
    std::lock_guard lock(m_mutex);
    if (IInputHost * host = RunningInputHostLocked())
    {
        host->SetVirtualButtonState((uint32_t)port, (uint32_t)button_id, pressed);
    }
}

void EmulationSession::SetOverlayJoystick(int port, int stick_id, float x, float y)
{
    std::lock_guard lock(m_mutex);
    if (IInputHost * host = RunningInputHostLocked())
    {
        host->SetVirtualAnalogState((uint32_t)port, (uint32_t)stick_id, x, y);
    }
}

void EmulationSession::SetDeviceMotion(int port, uint64_t delta_microseconds, float gyro_x, float gyro_y, float gyro_z, float accel_x, float accel_y, float accel_z)
{
    // Sensors report on the UI thread while Run holds the lock for a whole boot; dropping a sample beats blocking it
    std::unique_lock lock(m_mutex, std::try_to_lock);
    if (!lock.owns_lock())
    {
        return;
    }
    if (IInputHost * host = RunningInputHostLocked())
    {
        host->SetVirtualMotionState((uint32_t)port, delta_microseconds, gyro_x, gyro_y, gyro_z, accel_x, accel_y, accel_z);
    }
}

void EmulationSession::TouchPressed(int finger, float x, float y)
{
    std::lock_guard lock(m_mutex);
    IInputHost * host = RunningInputHostLocked();
    float touch_x = 0.0f;
    float touch_y = 0.0f;
    if (host != nullptr && m_system_modules->Modules().Video().MapToTouchScreen(x, y, touch_x, touch_y))
    {
        host->TouchPressed((uint32_t)finger, touch_x, touch_y);
    }
}

void EmulationSession::TouchMoved(int finger, float x, float y)
{
    std::lock_guard lock(m_mutex);
    IInputHost * host = RunningInputHostLocked();
    float touch_x = 0.0f;
    float touch_y = 0.0f;
    if (host != nullptr && m_system_modules->Modules().Video().MapToTouchScreen(x, y, touch_x, touch_y))
    {
        host->TouchMoved((uint32_t)finger, touch_x, touch_y);
    }
}

void EmulationSession::TouchReleased(int finger)
{
    std::lock_guard lock(m_mutex);
    if (IInputHost * host = RunningInputHostLocked())
    {
        host->TouchReleased((uint32_t)finger);
    }
}

int EmulationSession::GetStyleIndex(int player_index)
{
    std::lock_guard lock(m_mutex);
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return static_cast<int>(NpadStyleIndex::Fullkey);
    }
    IOperatingSystem & os = m_system_modules->Modules().OperatingSystem();
    const NpadIdType npad_id = player_index == 8 ? NpadIdType::Handheld : (NpadIdType)player_index;
    return (int)os.GetEmulatedController(npad_id).GetNpadStyleIndex();
}

IOperatingSystem * EmulationSession::OperatingSystem()
{
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return nullptr;
    }
    return &m_system_modules->Modules().OperatingSystem();
}

SystemModules * EmulationSession::Modules()
{
    if (!m_system_modules || !m_system_modules->IsValid())
    {
        return nullptr;
    }
    return m_system_modules.get();
}
