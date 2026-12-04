#pragma once
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <nxemu-core/nxdb/nxdb_client.h>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Runs the NXDB client off the UI thread: at start the local copy, then an update when the last check is a day old,
// the shader packs and the fixes of the library, and the installs the user asks for. The UI polls TakeChanged.
class NxdbService
{
public:
    struct Progress
    {
        uint64_t title = 0;
        std::string name;
        uint64_t done = 0, total = 0;
    };

    NxdbService();
    ~NxdbService();

    // Something to show changed (database, an install's progress or result) since the last call.
    bool TakeChanged();
    // The title whose mods an install changed since the last call, 0 for none.
    uint64_t TakeInstalledTitle();

    std::shared_ptr<const Nxdb::Database> Database() const;
    uint32_t Revision() const;
    bool Checking() const;
    Nxdb::InstallState StateOf(uint64_t title, const std::string & name, const Nxdb::Sha256 & sha256) const;
    bool Installing(uint64_t title, const std::string & name, Progress & progress) const;
    std::string Error(uint64_t title, const std::string & name) const;
    std::string Status() const;

    // The installed games (title, version): their shader packs are downloaded and their fixes installed in the
    // background.
    void SetLibrary(std::vector<std::pair<uint64_t, std::string>> games);
    void Install(uint64_t title, const std::string & name, bool external);
    void Cancel(uint64_t title, const std::string & name);
    void Uninstall(uint64_t title, const std::string & name);
    void CheckNow();
    // A game is about to start and the background download has not fetched its shader pack yet: fetch that one now,
    // next to the library sync. False when there is nothing to fetch.
    bool FetchShaderPackNow(uint64_t title, const std::string & version);
    bool FetchingShaderPack() const;

private:
    NxdbService(const NxdbService &) = delete;
    NxdbService & operator=(const NxdbService &) = delete;

    void Queue(std::function<void()> job);
    void Run();
    void Changed();
    void SyncShaders();
    void SyncFixes(const std::vector<std::pair<uint64_t, std::string>> & games);

    Nxdb::Client m_client;
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<std::function<void()>> m_jobs;
    bool m_stop = false;
    bool m_changed = false;
    uint64_t m_installedTitle = 0;
    std::vector<std::pair<uint64_t, std::string>> m_library;
    std::vector<Progress> m_installing;
    std::set<std::string> m_cancelled; // "<title>/<name>"
    std::map<std::string, std::string> m_errors; // "<title>/<name>"
    std::string m_status;
    bool m_checking = false;
    bool m_launchFetching = false;
    std::thread m_launchFetch;
    std::thread m_thread;
};
