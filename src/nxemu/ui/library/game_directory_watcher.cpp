#include "game_directory_watcher.h"
#include "game_directory_notifications.h"
#include <algorithm>
#include <cctype>
#include <utility>
#include <nxemu-loader/core/loader/loose_romfs_paths.h>
#include <yuzu_common/fs/fs_util.h>
#include <yuzu_common/fs/path_util.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// Game containers and the executable metadata of unpacked games.
bool GameDirectoryWatcher::IsGameFile(const std::filesystem::path & path)
{
    std::string extension = Common::FS::PathToUTF8String(path.extension());
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
    return extension == ".nx" || extension == ".dxci" || extension == ".dnsp" || extension == ".nro" || extension == ".nca" ||
           path.filename() == "main" || path.filename() == "main.npdm";
}

namespace
{
// Another program still writes the file: a copy in progress. Windows lets a copy
// set the final size first, so the size alone does not tell.
bool BeingWritten(const std::string & utf8Path)
{
#ifdef _WIN32
    const std::filesystem::path path{Common::FS::ToU8String(utf8Path)};
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        return GetLastError() == ERROR_SHARING_VIOLATION;
    }
    CloseHandle(file);
#else
    (void)utf8Path;
#endif
    return false;
}

void Add(GameDirectoryWatcher::Listing & listing, const std::filesystem::directory_entry & entry)
{
    std::error_code error;
    if (!entry.is_regular_file(error) || !GameDirectoryWatcher::IsGameFile(entry.path()))
    {
        return;
    }
    GameDirectoryWatcher::Entry file;
    file.path = Common::FS::PathToUTF8String(entry.path());
    file.size = static_cast<uint64_t>(entry.file_size(error));
    file.modified = static_cast<int64_t>(entry.last_write_time(error).time_since_epoch().count());
    listing.push_back(std::move(file));
}

GameDirectoryWatcher::Listing Snapshot(const std::vector<GameDirectoryWatcher::Directory> & directories,
                                       const GameDirectoryWatcher::Listing & previous)
{
    auto listing = GameDirectoryWatcher::List(directories);
    for (auto & entry : listing)
    {
        const auto before = std::lower_bound(previous.begin(), previous.end(), entry.path,
                                             [](const auto & file, const auto & path) { return file.path < path; });
        const bool known = before != previous.end() && before->path == entry.path &&
                           before->size == entry.size && before->modified == entry.modified;
        entry.busy = (!known || before->busy) && BeingWritten(entry.path);
    }
    return listing;
}
} // namespace

void GameDirectoryWatcher::Tracker::Reset(Listing listing)
{
    m_baseline = std::move(listing);
    m_hasBaseline = true;
    m_hasPrevious = false;
    m_previous.clear();
}

bool GameDirectoryWatcher::Tracker::Settled(Listing listing, bool baselineMayIncludeChange)
{
    if (!m_hasBaseline)
    {
        Reset(std::move(listing));
        return false;
    }
    if (!baselineMayIncludeChange && listing == m_baseline)
    {
        m_hasPrevious = false;
        m_previous.clear();
        return false;
    }
    const bool busy = std::any_of(listing.begin(), listing.end(), [](const Entry & entry) { return entry.busy; });
    const bool settled = !busy && m_hasPrevious && listing == m_previous;
    if (settled)
    {
        Reset(std::move(listing));
        return true;
    }
    m_previous = std::move(listing);
    m_hasPrevious = true;
    return false;
}

GameDirectoryWatcher::GameDirectoryWatcher() = default;

GameDirectoryWatcher::~GameDirectoryWatcher()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
    }
    m_wake.notify_all();
    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

void GameDirectoryWatcher::SetDirectories(std::vector<Directory> directories)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (directories == m_directories)
        {
            return;
        }
        m_directories = std::move(directories);
        m_directoriesChanged = true;
        m_changed = false;
        m_changedAtomic.store(false, std::memory_order_release);
        if (!m_thread.joinable())
        {
            m_thread = std::thread([this] { Run(); });
        }
    }
    m_wake.notify_all();
}

void GameDirectoryWatcher::SetPaused(bool paused)
{
    if (m_pausedAtomic.load(std::memory_order_acquire) == paused)
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_paused == paused)
        {
            return;
        }
        m_paused = paused;
        m_pausedAtomic.store(paused, std::memory_order_release);
    }
    m_wake.notify_one();
}

bool GameDirectoryWatcher::TakeChange()
{
    if (!m_changedAtomic.load(std::memory_order_acquire))
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (!m_changed || m_paused || m_validating || (m_lastReport && now - *m_lastReport < kMinInterval))
    {
        return false;
    }
    m_changed = false;
    m_changedAtomic.store(false, std::memory_order_release);
    m_lastReport = now;
    return true;
}

GameDirectoryWatcher::Listing GameDirectoryWatcher::List(const std::vector<Directory> & directories)
{
    Listing listing;
    for (const Directory & directory : directories)
    {
        const std::filesystem::path root{Common::FS::ToU8String(directory.path)};
        std::error_code error;
        if (directory.subfolders)
        {
            for (std::filesystem::recursive_directory_iterator entry(root, std::filesystem::directory_options::skip_permission_denied, error), end;
                 !error && entry != end; entry.increment(error))
            {
                if (Loader::LooseFS::CanSkipRomFS(entry->path()))
                {
                    entry.disable_recursion_pending();
                }
                else
                {
                    Add(listing, *entry);
                }
            }
        }
        else
        {
            for (std::filesystem::directory_iterator entry(root, std::filesystem::directory_options::skip_permission_denied, error), end;
                 !error && entry != end; entry.increment(error))
            {
                Add(listing, *entry);
            }
        }
    }
    std::sort(listing.begin(), listing.end(), [](const Entry & left, const Entry & right) { return left.path < right.path; });
    listing.erase(std::unique(listing.begin(), listing.end(), [](const Entry & left, const Entry & right) { return left.path == right.path; }), listing.end());
    return listing;
}

void GameDirectoryWatcher::Run()
{
    using Clock = std::chrono::steady_clock;
    using Event = GameDirectoryNotifications::Event;
    constexpr auto never = Clock::time_point::max();
    constexpr std::chrono::seconds fallbackInterval{15};
    constexpr std::chrono::seconds retryInterval{30};

    Tracker tracker;
    Listing last;
    std::vector<Directory> directories;
    std::unique_ptr<GameDirectoryNotifications> notifications;
    auto checkAt = never;
    auto fallbackAt = never;
    auto retryAt = never;
    bool baselineMayIncludeChange = false;

    const auto onEvent = [this](Event event) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_eventPending = true;
        m_validating = true;
        m_rebuildWatch |= event == Event::Rebuild;
        if (!m_paused)
        {
            m_wake.notify_one();
        }
    };

    std::unique_lock<std::mutex> lock(m_mutex);
    const auto subscribe = [&] {
        lock.unlock();
        if (directories.empty())
        {
            notifications.reset();
        }
        else
        {
            // Start receiving on the new subscription before dropping the old one.
            notifications = std::make_unique<GameDirectoryNotifications>(directories, onEvent);
        }
        const bool useFallback = notifications && !notifications->Ready();
        const auto now = Clock::now();
        fallbackAt = useFallback ? now + fallbackInterval : never;
        retryAt = useFallback ? now + retryInterval : never;
        lock.lock();
    };

    while (!m_stop)
    {
        if (std::exchange(m_directoriesChanged, false))
        {
            directories = m_directories;
            m_eventPending = false;
            m_rebuildWatch = false;
            m_validating = false;
            subscribe();
            lock.unlock();
            last = Snapshot(directories, {});
            tracker.Reset(last);
            lock.lock();
            // The library may have scanned before an event observed by this initial snapshot.
            baselineMayIncludeChange = m_eventPending;
            const bool busy = std::any_of(last.begin(), last.end(), [](const Entry & file) { return file.busy; });
            checkAt = busy ? Clock::now() + kSettleInterval : never;
            continue;
        }
        if (m_paused)
        {
            m_wake.wait(lock);
            continue;
        }

        const auto now = Clock::now();
        if (std::exchange(m_rebuildWatch, false))
        {
            retryAt = std::min(retryAt, now + kSettleInterval);
        }
        if (std::exchange(m_eventPending, false))
        {
            checkAt = now + kSettleInterval;
        }
        if (retryAt <= now)
        {
            subscribe();
            // Resubscribe after lost notifications or when a disconnected root returns.
            checkAt = std::min(checkAt, Clock::now());
            continue;
        }
        if (checkAt <= now || fallbackAt <= now)
        {
            m_validating = true;
            lock.unlock();
            auto listing = Snapshot(directories, last);
            last = listing;
            const bool changed = tracker.Settled(std::move(listing), baselineMayIncludeChange);
            if (changed)
            {
                baselineMayIncludeChange = false;
            }
            const auto checkedAt = Clock::now();
            checkAt = tracker.NeedsConfirmation() ? checkedAt + kSettleInterval : never;
            if (fallbackAt != never)
            {
                fallbackAt = checkedAt + fallbackInterval;
            }
            lock.lock();
            if (!m_directoriesChanged)
            {
                m_changed |= changed;
                m_changedAtomic.store(m_changed, std::memory_order_release);
                m_validating = m_eventPending || checkAt != never;
            }
            continue;
        }

        const auto deadline = std::min({checkAt, fallbackAt, retryAt});
        if (deadline == never)
        {
            m_wake.wait(lock);
        }
        else
        {
            m_wake.wait_until(lock, deadline);
        }
    }

    // A backend callback may still be waiting for this mutex during teardown.
    lock.unlock();
    notifications.reset();
}
