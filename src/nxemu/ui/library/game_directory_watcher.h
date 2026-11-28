#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// Waits for filesystem notifications and compares file metadata after changes settle.
// Uses periodic checks only where notifications are unavailable.
class GameDirectoryWatcher
{
public:
    struct Directory
    {
        std::string path;
        bool subfolders = false;

        bool operator==(const Directory &) const = default;
    };

    // A file listed in a game directory, as compared between two listings.
    struct Entry
    {
        std::string path;
        uint64_t size = 0;
        int64_t modified = 0;
        bool busy = false; // still being written by another program

        bool operator==(const Entry & other) const
        {
            return path == other.path && size == other.size && modified == other.modified && busy == other.busy;
        }
    };
    using Listing = std::vector<Entry>;

    // Compares listings: what a scan already saw (baseline), the one before
    // (previous) and the newest. Reports a change once it has settled.
    class Tracker
    {
    public:
        // The listing the library holds now, after a scan.
        void Reset(Listing listing);
        // Reports a stable change. At startup an event may have arrived during
        // the baseline snapshot, so the baseline can be newer than the game list.
        bool Settled(Listing listing, bool baselineMayIncludeChange);
        bool NeedsConfirmation() const { return m_hasPrevious; }

    private:
        bool m_hasBaseline = false;
        Listing m_baseline;
        bool m_hasPrevious = false;
        Listing m_previous;
    };

    GameDirectoryWatcher();
    ~GameDirectoryWatcher();

    // The directories to look at. The next listing becomes what the scan saw.
    void SetDirectories(std::vector<Directory> directories);
    // Stops looking (while a game plays, or a scan runs) without forgetting what was seen.
    void SetPaused(bool paused);
    // True once when a settled change is found, at most once per kMinInterval.
    bool TakeChange();

    // Lists the game files of the directories, sorted by path.
    static Listing List(const std::vector<Directory> & directories);
    static bool IsGameFile(const std::filesystem::path & path);

    static constexpr std::chrono::seconds kSettleInterval{3};
    static constexpr std::chrono::seconds kMinInterval{15};

private:
    GameDirectoryWatcher(const GameDirectoryWatcher &) = delete;
    GameDirectoryWatcher & operator=(const GameDirectoryWatcher &) = delete;

    void Run();

    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::vector<Directory> m_directories;
    bool m_directoriesChanged = false;
    bool m_eventPending = false;
    bool m_rebuildWatch = false;
    bool m_validating = false;
    bool m_paused = false;
    bool m_stop = false;
    bool m_changed = false;
    std::atomic<bool> m_pausedAtomic{false};
    std::atomic<bool> m_changedAtomic{false};
    std::optional<std::chrono::steady_clock::time_point> m_lastReport;
    std::thread m_thread;
};
