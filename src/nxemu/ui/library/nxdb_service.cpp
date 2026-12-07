#include "nxdb_service.h"
#include "interface_language.h"
#include <algorithm>
#include <ctime>
#include <yuzu_common/fs/path_util.h>
#include <yuzu_common/logging/log.h>

namespace
{
constexpr int64_t kCheckInterval = 24 * 60 * 60;
constexpr uint64_t kShaderBudget = 200ull * 1024 * 1024;

std::string Key(uint64_t title, const std::string & name)
{
    return std::to_string(title) + "/" + name;
}

// Whether NXDB installs an entry by itself for a library game: everything but mods (files that replace the game's,
// often large, which the user picks), and translations only into the interface language
bool InstalledByItself(Nxdb::Kind kind, const std::vector<std::string> & languages, const std::string & language)
{
    return kind != Nxdb::Kind::Mod && (kind != Nxdb::Kind::Translation || std::find(languages.begin(), languages.end(), language) != languages.end());
}

bool MadeFor(const std::vector<Nxdb::Build> & builds, const std::string & version)
{
    return builds.empty() || std::any_of(builds.begin(), builds.end(), [&](const Nxdb::Build & b) { return b.version.empty() || b.version == version; });
}
}

NxdbService::NxdbService() :
    m_client(Common::FS::GetYuzuPath(Common::FS::YuzuPath::YuzuDir), Common::FS::GetYuzuPath(Common::FS::YuzuPath::LoadDir), Nxdb::DefaultUrl(),
             Nxdb::PublicKey())
{
    m_thread = std::thread([this] { Run(); });
    Queue([this] {
        std::string error;
        if (m_client.LoadLocal(error))
        {
            Changed();
        }
        if (std::time(nullptr) - m_client.LastCheck() < kCheckInterval)
        {
            return;
        }
        const Nxdb::UpdateResult result = m_client.Update(error);
        if (result == Nxdb::UpdateResult::Updated)
        {
            LOG_INFO(Frontend, "NXDB updated to revision {}", m_client.Revision());
            SyncShaders();
        }
        else if (result != Nxdb::UpdateResult::UpToDate)
        {
            LOG_WARNING(Frontend, "NXDB update: {}", error);
        }
        std::lock_guard lock(m_mutex);
        m_status = result == Nxdb::UpdateResult::Offline ? error : result == Nxdb::UpdateResult::Refused ? error : std::string();
        m_changed = true;
    });
}

NxdbService::~NxdbService()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
        m_jobs.clear();
    }
    m_wake.notify_all();
    if (m_thread.joinable())
    {
        m_thread.join();
    }
    if (m_launchFetch.joinable())
    {
        m_launchFetch.join();
    }
}

bool NxdbService::FetchShaderPackNow(uint64_t title, const std::string & version)
{
    if (!m_client.ShaderPackMissing(title, version))
    {
        return false;
    }
    std::lock_guard lock(m_mutex);
    if (m_launchFetching)
    {
        return true;
    }
    if (m_launchFetch.joinable())
    {
        m_launchFetch.join(); // the previous one has finished
    }
    m_launchFetching = true;
    m_launchFetch = std::thread([this, title, version] {
        std::string error;
        const int written = m_client.SyncShaderPacks({{title, version}}, kShaderBudget, error);
        if (written > 0)
        {
            LOG_INFO(Frontend, "NXDB: shader pack of {:016X} downloaded before the game started", title);
        }
        else if (!error.empty())
        {
            LOG_WARNING(Frontend, "NXDB: shader pack of {:016X}: {}", title, error);
        }
        std::lock_guard done(m_mutex);
        m_launchFetching = false;
        m_changed = true;
    });
    return true;
}

bool NxdbService::FetchingShaderPack() const
{
    std::lock_guard lock(m_mutex);
    return m_launchFetching;
}

void NxdbService::Queue(std::function<void()> job)
{
    {
        std::lock_guard lock(m_mutex);
        m_jobs.push_back(std::move(job));
    }
    m_wake.notify_one();
}

void NxdbService::Run()
{
    for (;;)
    {
        std::function<void()> job;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [this] { return m_stop || !m_jobs.empty(); });
            if (m_stop)
            {
                return;
            }
            job = std::move(m_jobs.front());
            m_jobs.pop_front();
        }
        job();
    }
}

void NxdbService::Changed()
{
    std::lock_guard lock(m_mutex);
    m_changed = true;
}

bool NxdbService::TakeChanged()
{
    std::lock_guard lock(m_mutex);
    return std::exchange(m_changed, false);
}

uint64_t NxdbService::TakeInstalledTitle()
{
    std::lock_guard lock(m_mutex);
    return std::exchange(m_installedTitle, 0);
}

std::shared_ptr<const Nxdb::Database> NxdbService::Database() const
{
    return m_client.Current();
}

uint32_t NxdbService::Revision() const
{
    return m_client.Revision();
}

bool NxdbService::Checking() const
{
    std::lock_guard lock(m_mutex);
    return m_checking;
}

Nxdb::InstallState NxdbService::StateOf(uint64_t title, const std::string & name, const Nxdb::Sha256 & sha256) const
{
    return m_client.StateOf(title, name, sha256);
}

bool NxdbService::Installing(uint64_t title, const std::string & name, Progress & progress) const
{
    std::lock_guard lock(m_mutex);
    const auto it = std::find_if(m_installing.begin(), m_installing.end(), [&](const Progress & p) { return p.title == title && p.name == name; });
    if (it == m_installing.end())
    {
        return false;
    }
    progress = *it;
    return true;
}

std::string NxdbService::Error(uint64_t title, const std::string & name) const
{
    std::lock_guard lock(m_mutex);
    const auto it = m_errors.find(Key(title, name));
    return it == m_errors.end() ? std::string() : it->second;
}

std::string NxdbService::Status() const
{
    std::lock_guard lock(m_mutex);
    return m_status;
}

void NxdbService::SetLibrary(std::vector<std::pair<uint64_t, std::string>> games)
{
    {
        std::lock_guard lock(m_mutex);
        if (games == m_library)
        {
            return;
        }
        m_library = std::move(games);
    }
    Queue([this] { SyncShaders(); });
}

void NxdbService::SyncShaders()
{
    std::vector<std::pair<uint64_t, std::string>> games;
    {
        std::lock_guard lock(m_mutex);
        games = m_library;
    }
    if (games.empty() || !m_client.Current())
    {
        return;
    }
    SyncMods(games);
    std::string error;
    const int written = m_client.SyncShaderPacks(games, kShaderBudget, error);
    if (written > 0)
    {
        LOG_INFO(Frontend, "NXDB: {} shader pack(s) downloaded", written);
    }
    if (!error.empty())
    {
        LOG_WARNING(Frontend, "NXDB shader packs: {}", error);
    }
}

// Fixes, patches, cheats and translations into the interface language, NXDB's own or hosted by their authors, are
// installed and kept up to date by themselves for each library game, so the add-ons list shows them at once. Fixes
// are on; the rest stays off until the user turns it on (mod.json "enabled_by_default": false). Mods wait for the
// user. A local folder of the same name that NXDB did not install is left alone.
void NxdbService::SyncMods(const std::vector<std::pair<uint64_t, std::string>> & games)
{
    const auto database = m_client.Current();
    const std::string language = InterfaceLanguage::Code().substr(0, 2);
    const auto stopped = [this](uint64_t, uint64_t) {
        std::lock_guard lock(m_mutex);
        return !m_stop;
    };
    for (const auto & [title, version] : games)
    {
        const Nxdb::Game * game = database ? database->Find(title) : nullptr;
        if (game == nullptr)
        {
            continue;
        }
        for (const Nxdb::External & ex : game->external)
        {
            const Nxdb::InstallState state = m_client.StateOf(title, ex.name, Nxdb::Client::ExternalId(ex));
            if (!InstalledByItself(ex.kind, ex.languages, language) || !MadeFor(ex.builds, version) ||
                (state != Nxdb::InstallState::None && state != Nxdb::InstallState::UpdateAvailable))
            {
                continue;
            }
            std::string error;
            if (m_client.InstallExternal(title, ex, stopped, error))
            {
                LOG_INFO(Frontend, "NXDB: {} synced for {:016X}", ex.name, title);
                std::lock_guard lock(m_mutex);
                m_installedTitle = title;
                m_changed = true;
            }
            else
            {
                LOG_WARNING(Frontend, "NXDB: {} for {:016X} not synced: {}", ex.name, title, error);
            }
        }
        for (const Nxdb::Mod & mod : game->mods)
        {
            const Nxdb::InstallState state = m_client.StateOf(title, mod.name, mod.payload);
            if (!InstalledByItself(mod.kind, mod.languages, language) || !MadeFor(mod.builds, version) ||
                (state != Nxdb::InstallState::None && state != Nxdb::InstallState::UpdateAvailable))
            {
                continue;
            }
            std::string error;
            if (m_client.InstallMod(title, mod, stopped, error))
            {
                LOG_INFO(Frontend, "NXDB: {} synced for {:016X}", mod.name, title);
                std::lock_guard lock(m_mutex);
                m_installedTitle = title;
                m_changed = true;
            }
            else
            {
                LOG_WARNING(Frontend, "NXDB: {} for {:016X} not synced: {}", mod.name, title, error);
            }
        }
    }
}

void NxdbService::CheckNow()
{
    {
        std::lock_guard lock(m_mutex);
        if (m_checking)
        {
            return;
        }
        m_checking = true;
        m_changed = true;
    }
    Queue([this] {
        std::string error;
        const Nxdb::UpdateResult result = m_client.Update(error);
        if (result == Nxdb::UpdateResult::Updated)
        {
            SyncShaders();
        }
        std::lock_guard lock(m_mutex);
        m_checking = false;
        m_status = result == Nxdb::UpdateResult::Offline || result == Nxdb::UpdateResult::Refused ? error : std::string();
        m_changed = true;
    });
}

void NxdbService::Cancel(uint64_t title, const std::string & name)
{
    std::lock_guard lock(m_mutex);
    const bool active = std::any_of(m_installing.begin(), m_installing.end(), [&](const Progress & p) { return p.title == title && p.name == name; });
    if (active)
    {
        m_cancelled.insert(Key(title, name));
        m_changed = true;
    }
}

void NxdbService::Uninstall(uint64_t title, const std::string & name)
{
    {
        std::lock_guard lock(m_mutex);
        m_errors.erase(Key(title, name));
    }
    Queue([this, title, name] {
        std::string error;
        const bool ok = m_client.Uninstall(title, name, error);
        if (ok)
        {
            LOG_INFO(Frontend, "NXDB: uninstalled {} for {:016X}", name, title);
        }
        else
        {
            LOG_WARNING(Frontend, "NXDB: {} not uninstalled: {}", name, error);
        }
        std::lock_guard lock(m_mutex);
        if (!ok)
        {
            m_errors[Key(title, name)] = error;
        }
        else
        {
            m_installedTitle = title;
        }
        m_changed = true;
    });
}

void NxdbService::Install(uint64_t title, const std::string & name, bool external)
{
    const std::string key = Key(title, name);
    {
        std::lock_guard lock(m_mutex);
        if (std::any_of(m_installing.begin(), m_installing.end(), [&](const Progress & p) { return p.title == title && p.name == name; }))
        {
            return;
        }
        m_installing.push_back(Progress{title, name, 0, 0});
        m_cancelled.erase(key);
        m_errors.erase(key);
        m_changed = true;
    }
    Queue([this, title, name, external, key] {
        {
            std::lock_guard lock(m_mutex);
            if (m_cancelled.erase(key) != 0)
            {
                m_installing.erase(std::remove_if(m_installing.begin(), m_installing.end(), [&](const Progress & p) { return p.title == title && p.name == name; }),
                                   m_installing.end());
                m_changed = true;
                return;
            }
        }
        std::string error;
        bool ok = false;
        bool cancelled = false;
        const auto database = m_client.Current();
        const Nxdb::Game * game = database ? database->Find(title) : nullptr;
        const auto progress = [&](uint64_t done, uint64_t total) {
            std::lock_guard lock(m_mutex);
            if (m_cancelled.count(key) != 0)
            {
                cancelled = true;
                return false;
            }
            for (Progress & p : m_installing)
            {
                if (p.title == title && p.name == name)
                {
                    // Redraw every percent, not every packet
                    if (total == 0 || p.done * 100 / total != done * 100 / total)
                    {
                        m_changed = true;
                    }
                    p.done = done;
                    p.total = total;
                }
            }
            return !m_stop;
        };
        if (game != nullptr && external)
        {
            const auto it = std::find_if(game->external.begin(), game->external.end(), [&](const Nxdb::External & e) { return e.name == name; });
            ok = it != game->external.end() && m_client.InstallExternal(title, *it, progress, error);
        }
        else if (game != nullptr)
        {
            const auto it = std::find_if(game->mods.begin(), game->mods.end(), [&](const Nxdb::Mod & m) { return m.name == name; });
            ok = it != game->mods.end() && m_client.InstallMod(title, *it, progress, error);
        }
        if (!ok && !cancelled && error.empty())
        {
            error = "no longer listed in NXDB";
        }
        if (ok)
        {
            LOG_INFO(Frontend, "NXDB: installed {} for {:016X}", name, title);
        }
        else if (cancelled)
        {
            LOG_INFO(Frontend, "NXDB: install of {} for {:016X} cancelled", name, title);
        }
        else
        {
            LOG_WARNING(Frontend, "NXDB: {} not installed: {}", name, error);
        }
        std::lock_guard lock(m_mutex);
        m_cancelled.erase(key);
        m_installing.erase(std::remove_if(m_installing.begin(), m_installing.end(), [&](const Progress & p) { return p.title == title && p.name == name; }),
                           m_installing.end());
        if (!ok && !cancelled)
        {
            m_errors[key] = error;
        }
        m_installedTitle = ok ? title : m_installedTitle;
        m_changed = true;
    });
}
