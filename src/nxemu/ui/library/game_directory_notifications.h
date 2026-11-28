#pragma once

#include "game_directory_watcher.h"
#include <functional>
#include <memory>
#include <span>

// Owns the platform subscription. The callback runs off the UI thread and may
// report that the watches need rebuilding. Destruction drains all callbacks.
class GameDirectoryNotifications
{
public:
    enum class Event { Changed, Rebuild };
    using Callback = std::function<void(Event)>;

    GameDirectoryNotifications(std::span<const GameDirectoryWatcher::Directory> directories, Callback callback);
    ~GameDirectoryNotifications();

    [[nodiscard]] bool Ready() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
