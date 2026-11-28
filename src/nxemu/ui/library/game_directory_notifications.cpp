#include "game_directory_notifications.h"
#include <yuzu_common/fs/fs_util.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <array>
#include <cstddef>
#include <string_view>

struct GameDirectoryNotifications::Impl
{
    struct Watch
    {
        HANDLE handle = INVALID_HANDLE_VALUE;
        HANDLE finished = nullptr;
        OVERLAPPED operation{};
        alignas(DWORD) std::array<std::byte, 16 * 1024> buffer{};
        std::wstring rootName;
        bool recursive = false;
        bool pending = false;

        ~Watch()
        {
            if (handle != INVALID_HANDLE_VALUE)
            {
                if (pending)
                {
                    CancelIoEx(handle, &operation);
                    DWORD unused;
                    GetOverlappedResult(handle, &operation, &unused, TRUE);
                }
                CloseHandle(handle);
            }
            if (finished != nullptr)
            {
                CloseHandle(finished);
            }
        }

        bool Arm()
        {
            ResetEvent(finished);
            operation = {};
            operation.hEvent = finished;
            const DWORD names = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME;
            const DWORD changes = rootName.empty() ? names | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE : names;
            pending = ReadDirectoryChangesW(handle, buffer.data(), static_cast<DWORD>(buffer.size()), recursive,
                                            changes, nullptr, &operation, nullptr) != FALSE;
            return pending;
        }

        bool HasRelevantChange(DWORD size) const
        {
            for (DWORD offset = 0; offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) <= size;)
            {
                const auto & entry = *reinterpret_cast<const FILE_NOTIFY_INFORMATION *>(buffer.data() + offset);
                const std::wstring_view name{entry.FileName, entry.FileNameLength / sizeof(wchar_t)};
                if (!rootName.empty())
                {
                    if (CompareStringOrdinal(name.data(), static_cast<int>(name.size()), rootName.data(),
                                             static_cast<int>(rootName.size()), TRUE) == CSTR_EQUAL)
                    {
                        return true;
                    }
                }
                else if (GameDirectoryWatcher::IsGameFile(std::filesystem::path{name}) ||
                         (recursive && entry.Action != FILE_ACTION_MODIFIED))
                {
                    // A structural change may also introduce or remove a folder of games.
                    return true;
                }
                if (entry.NextEntryOffset == 0)
                {
                    break;
                }
                offset += entry.NextEntryOffset;
            }
            return false;
        }
    };

    Impl(std::span<const GameDirectoryWatcher::Directory> directories, Callback notify) : callback(std::move(notify))
    {
        port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
        if (port == nullptr)
        {
            return;
        }
        ready = true;
        for (const auto & directory : directories)
        {
            std::error_code error;
            auto root = std::filesystem::absolute(std::filesystem::path{Common::FS::ToU8String(directory.path)}, error).lexically_normal();
            if (root.has_relative_path() && !root.has_filename())
            {
                root = root.parent_path();
            }
            if (error)
            {
                ready = false;
                continue;
            }
            ready &= GetDriveTypeW(root.root_path().c_str()) != DRIVE_REMOTE;
            ready &= Add(root, directory.subfolders, {});
            // ReadDirectoryChangesW watches the contents, so also watch for the root being moved or replaced.
            if (root.has_filename())
            {
                ready &= Add(root.parent_path(), false, root.filename().native());
            }
        }
        if (!watches.empty())
        {
            thread = std::thread([this] { Run(); });
        }
    }

    ~Impl()
    {
        if (thread.joinable())
        {
            PostQueuedCompletionStatus(port, 0, 0, nullptr);
            thread.join();
        }
        watches.clear();
        if (port != nullptr)
        {
            CloseHandle(port);
        }
    }

    bool Add(const std::filesystem::path & root, bool recursive, std::wstring rootName)
    {
        auto watch = std::make_unique<Watch>();
        watch->handle = CreateFileW(root.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        watch->finished = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (watch->handle == INVALID_HANDLE_VALUE || watch->finished == nullptr ||
            CreateIoCompletionPort(watch->handle, port, reinterpret_cast<ULONG_PTR>(watch.get()), 0) == nullptr)
        {
            return false;
        }
        watch->recursive = recursive;
        watch->rootName = std::move(rootName);
        if (!watch->Arm())
        {
            return false;
        }
        watches.push_back(std::move(watch));
        return true;
    }

    void Run()
    {
        bool stopping = false;
        size_t cancellations = 0;
        for (;;)
        {
            DWORD size = 0;
            ULONG_PTR key = 0;
            OVERLAPPED * completed = nullptr;
            const BOOL result = GetQueuedCompletionStatus(port, &size, &key, &completed, INFINITE);
            if (completed == nullptr)
            {
                if (!result)
                {
                    callback(Event::Rebuild);
                    return;
                }
                stopping = true;
                for (const auto & watch : watches)
                {
                    if (watch->pending)
                    {
                        // The completion packet still arrives if the operation already finished.
                        CancelIoEx(watch->handle, &watch->operation);
                        ++cancellations;
                    }
                }
                if (cancellations == 0)
                {
                    return;
                }
                continue;
            }
            auto & watch = *reinterpret_cast<Watch *>(key);
            watch.pending = false;
            if (stopping)
            {
                if (--cancellations == 0)
                {
                    return;
                }
                continue;
            }
            const bool canRearm = result || GetLastError() == ERROR_NOTIFY_ENUM_DIR;
            const bool parent = !watch.rootName.empty();
            const bool changed = size == 0 || (result && watch.HasRelevantChange(size));
            if (!canRearm || !watch.Arm() || (parent && changed))
            {
                callback(Event::Rebuild);
            }
            else if (!parent && changed)
            {
                // A zero-byte completion can mean the buffer overflowed. Recheck the snapshot too.
                callback(Event::Changed);
            }
        }
    }

    Callback callback;
    bool ready = false;
    HANDLE port = nullptr;
    std::vector<std::unique_ptr<Watch>> watches;
    std::thread thread;
};

#elif defined(__linux__) && !defined(__ANDROID__)
#include <nxemu-loader/core/loader/loose_romfs_paths.h>
#include <array>
#include <cerrno>
#include <cstddef>
#include <linux/magic.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <unordered_map>

struct GameDirectoryNotifications::Impl
{
    Impl(std::span<const GameDirectoryWatcher::Directory> directories, Callback notify) : callback(std::move(notify))
    {
        events = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
        wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (events < 0 || wake < 0)
        {
            return;
        }
        ready = true;
        for (const auto & directory : directories)
        {
            const std::filesystem::path root{Common::FS::ToU8String(directory.path)};
            ready &= IsLocal(root);
            ready &= Add(root, directory.subfolders);
            if (!directory.subfolders)
            {
                continue;
            }
            std::error_code error;
            for (std::filesystem::recursive_directory_iterator entry(root, std::filesystem::directory_options::none, error), end;
                 !error && entry != end; entry.increment(error))
            {
                if (!entry->is_directory(error))
                {
                    continue;
                }
                if (entry->is_symlink(error) || Loader::LooseFS::CanSkipRomFS(entry->path()))
                {
                    entry.disable_recursion_pending();
                    continue;
                }
                ready &= Add(entry->path(), true);
            }
            ready &= !error;
        }
        if (!watches.empty())
        {
            thread = std::thread([this] { Run(); });
        }
    }

    ~Impl()
    {
        if (thread.joinable())
        {
            const uint64_t signal = 1;
            ssize_t result;
            do
            {
                result = write(wake, &signal, sizeof(signal));
            } while (result < 0 && errno == EINTR);
            thread.join();
        }
        if (wake >= 0)
        {
            close(wake);
        }
        if (events >= 0)
        {
            close(events);
        }
    }

    static bool IsLocal(const std::filesystem::path & path)
    {
        struct statfs info{};
        if (statfs(path.c_str(), &info) != 0)
        {
            return false;
        }
        switch (static_cast<uint32_t>(info.f_type))
        {
        case NFS_SUPER_MAGIC:
        case SMB_SUPER_MAGIC:
        case CIFS_SUPER_MAGIC:
        case SMB2_SUPER_MAGIC:
        case V9FS_MAGIC:
        case FUSE_SUPER_MAGIC:
            return false;
        default:
            return true;
        }
    }

    bool Add(const std::filesystem::path & path, bool withSubfolders)
    {
        constexpr uint32_t mask = IN_ONLYDIR | IN_CLOSE_WRITE | IN_MODIFY | IN_ATTRIB | IN_CREATE | IN_DELETE |
                                  IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT;
        const int watch = inotify_add_watch(events, path.c_str(), mask);
        if (watch < 0)
        {
            return false;
        }
        auto [entry, inserted] = watches.try_emplace(watch, Watch{path, withSubfolders});
        if (!inserted)
        {
            entry->second.recursive |= withSubfolders;
        }
        return true;
    }

    void Run()
    {
        pollfd descriptors[] = {{wake, POLLIN, 0}, {events, POLLIN, 0}};
        alignas(inotify_event) std::array<std::byte, 16 * 1024> buffer{};
        for (;;)
        {
            if (poll(descriptors, 2, -1) < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                break;
            }
            if (descriptors[0].revents != 0)
            {
                return;
            }
            if ((descriptors[1].revents & POLLIN) == 0)
            {
                break;
            }
            const ssize_t size = read(events, buffer.data(), buffer.size());
            if (size < 0 && (errno == EINTR || errno == EAGAIN))
            {
                continue;
            }
            if (size <= 0)
            {
                break;
            }
            bool changed = false;
            bool rebuild = false;
            for (size_t offset = 0; offset < static_cast<size_t>(size);)
            {
                const auto & event = *reinterpret_cast<const inotify_event *>(buffer.data() + offset);
                offset += sizeof(event) + event.len;
                constexpr uint32_t invalidated = IN_Q_OVERFLOW | IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT;
                constexpr uint32_t structure = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO;
                if ((event.mask & invalidated) != 0)
                {
                    rebuild = true;
                }
                else if ((event.mask & IN_ISDIR) != 0)
                {
                    const auto watch = watches.find(event.wd);
                    rebuild |= (event.mask & structure) != 0 && watch != watches.end() && watch->second.recursive;
                }
                else if (event.len != 0 && GameDirectoryWatcher::IsGameFile(event.name))
                {
                    // A new regular file will notify again once the writer closes it.
                    if ((event.mask & ~IN_CREATE) != 0)
                    {
                        changed = true;
                    }
                    else if (const auto watch = watches.find(event.wd); watch != watches.end())
                    {
                        std::error_code error;
                        changed |= std::filesystem::is_symlink(watch->second.path / event.name, error);
                    }
                }
            }
            if (rebuild || changed)
            {
                callback(rebuild ? Event::Rebuild : Event::Changed);
            }
        }
        callback(Event::Rebuild);
    }

    struct Watch
    {
        std::filesystem::path path;
        bool recursive;
    };
    Callback callback;
    bool ready = false;
    int events = -1;
    int wake = -1;
    std::unordered_map<int, Watch> watches;
    std::thread thread;
};

#elif defined(__APPLE__)
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <sys/mount.h>

struct GameDirectoryNotifications::Impl
{
    Impl(std::span<const GameDirectoryWatcher::Directory> directories, Callback notify) : callback(std::move(notify))
    {
        CFMutableArrayRef paths = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
        if (paths == nullptr)
        {
            return;
        }
        ready = true;
        for (const auto & directory : directories)
        {
            std::error_code error;
            const auto path = std::filesystem::absolute(std::filesystem::path{Common::FS::ToU8String(directory.path)}, error);
            if (error || !std::filesystem::is_directory(path, error))
            {
                ready = false;
                continue;
            }
            struct statfs info{};
            ready &= statfs(path.c_str(), &info) == 0 && (info.f_flags & MNT_LOCAL) != 0;
            CFStringRef name = CFStringCreateWithCString(kCFAllocatorDefault, path.c_str(), kCFStringEncodingUTF8);
            if (name == nullptr)
            {
                ready = false;
                continue;
            }
            CFArrayAppendValue(paths, name);
            CFRelease(name);
        }
        if (CFArrayGetCount(paths) != 0)
        {
            FSEventStreamContext context{};
            context.info = this;
            const auto flags = kFSEventStreamCreateFlagWatchRoot | kFSEventStreamCreateFlagNoDefer;
            stream = FSEventStreamCreate(kCFAllocatorDefault, OnEvent, &context, paths, kFSEventStreamEventIdSinceNow, 0.25, flags);
            if (stream != nullptr)
            {
                queue = dispatch_queue_create("nxemu.game-directories", DISPATCH_QUEUE_SERIAL);
                FSEventStreamSetDispatchQueue(stream, queue);
                started = FSEventStreamStart(stream);
            }
            ready &= started;
        }
        CFRelease(paths);
    }

    ~Impl()
    {
        if (stream != nullptr)
        {
            if (started)
            {
                FSEventStreamStop(stream);
            }
            FSEventStreamInvalidate(stream);
            FSEventStreamRelease(stream);
            dispatch_sync_f(queue, nullptr, [](void *) {});
            dispatch_release(queue);
        }
    }

    static void OnEvent(ConstFSEventStreamRef, void * context, size_t count, void *, const FSEventStreamEventFlags flags[],
                        const FSEventStreamEventId[])
    {
        bool rebuild = false;
        for (size_t index = 0; index < count; ++index)
        {
            rebuild |= (flags[index] & (kFSEventStreamEventFlagRootChanged | kFSEventStreamEventFlagUnmount)) != 0;
        }
        // A coalesced or dropped event also requires a fresh snapshot of the watched paths.
        static_cast<Impl *>(context)->callback(rebuild ? Event::Rebuild : Event::Changed);
    }

    Callback callback;
    bool ready = false;
    bool started = false;
    FSEventStreamRef stream = nullptr;
    dispatch_queue_t queue = nullptr;
};

#else
struct GameDirectoryNotifications::Impl
{
    Impl(std::span<const GameDirectoryWatcher::Directory>, Callback) {}
    bool ready = false;
};
#endif

GameDirectoryNotifications::GameDirectoryNotifications(std::span<const GameDirectoryWatcher::Directory> directories, Callback callback) :
    m_impl(std::make_unique<Impl>(directories, std::move(callback)))
{
}

GameDirectoryNotifications::~GameDirectoryNotifications() = default;

bool GameDirectoryNotifications::Ready() const
{
    return m_impl->ready;
}
