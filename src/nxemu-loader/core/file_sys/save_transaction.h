// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/file_sys/save_backup.h"
#include "core/file_sys/save_journal.h"
#include "core/file_sys/vfs/vfs_types.h"

namespace Common
{
class StateArchive;
}

namespace FileSys
{

struct SaveNode;
class SaveStore;

// What the guest did with one file or directory of a save since its last commit, for a save state
struct SaveChange
{
    enum class Kind : uint8_t
    {
        RemovedFile,
        RemovedDirectory,
        Directory,
        File,
    };

    Kind kind = Kind::RemovedFile;
    std::string path;
    std::vector<uint8_t> data; // all of the file

    void Serialize(Common::StateArchive & ar);
};
// Whether the host can have this file or directory in the save. Its parent is not checked.
bool IsSavePath(const std::filesystem::path & save, std::string_view relative, bool is_directory);

// A save data directory as the guest sees it, shared by everyone who has it open. What the guest
// changes stays in memory, and is read back from there, until a commit has put it in the host files.
// Without a commit it is dropped with the last user, as on the console.
class SaveTransaction : public std::enable_shared_from_this<SaveTransaction>
{
public:
    // Reads the names and sizes of the host files. Throws if it cannot.
    // `path` is that of `host`, relative to the root of the store, UTF-8 with '/'.
    SaveTransaction(SaveStore & store, std::string path, VirtualDir host);
    ~SaveTransaction();

    SaveTransaction(const SaveTransaction &) = delete;
    SaveTransaction & operator=(const SaveTransaction &) = delete;

    SaveStore & Store() const
    {
        return m_store;
    }

private:
    friend class SaveDirectory;
    friend class SaveFile;
    friend class SaveStore;

    // What the directories and files of the guest share. Gone when the last of them is closed.
    struct Use
    {
        std::shared_ptr<SaveStore> store;
        std::shared_ptr<SaveTransaction> save;
    };

    using NodePtr = std::shared_ptr<SaveNode>;

    struct HostEntry
    {
        std::string path;
        bool is_directory;
    };
    // By path, folded as the host file system does.
    using HostPaths = std::map<std::string, HostEntry, std::less<>>;

    // All of these need m_mutex.
    void Load(const NodePtr & directory, const std::filesystem::path & host, unsigned depth);
    bool IsAttached(const NodePtr & node) const;
    std::string RelativePath(const SaveNode & node) const;
    std::filesystem::path HostPath(std::string_view relative) const;
    bool CanCreate(std::string_view relative, bool is_directory) const;
    bool CanMove(const SaveNode & node, const std::string & relative) const;

    NodePtr Find(const NodePtr & directory, std::string_view path) const;
    // Whether something above the path is a file
    bool IsInFile(std::string_view path) const;
    NodePtr AddDirectory(const NodePtr & directory, std::string_view path);
    NodePtr AddFile(const NodePtr & directory, std::string_view name);
    bool Remove(const NodePtr & directory, std::string_view name, bool is_directory, bool recursive);
    bool Rename(const NodePtr & node, std::string_view name);
    void CloseReaders(SaveNode & node);

    size_t Read(const NodePtr & file, std::span<uint8_t> data, uint64_t offset);
    size_t Write(const NodePtr & file, std::span<const uint8_t> data, uint64_t offset);
    bool Resize(const NodePtr & file, uint64_t size);
    bool ReadHost(SaveNode & file, std::span<uint8_t> data, uint64_t offset);
    bool KeepInMemory(const NodePtr & file);
    void DropBlocks(SaveNode & file);
    void Touch(SaveNode & node);

    template <typename Visitor>
    void Visit(const NodePtr & directory, const std::string & prefix, const Visitor & visitor) const;

    // Throws StateError if the changes cannot be read or are too many.
    std::vector<SaveChange> Changes();
    bool Change(const std::vector<SaveChange> & changes);

    // The steps of a commit, for SaveStore. The guest may change the save between Committed and Applied:
    // what it changes then stays for the next commit.
    bool Prepare();
    void WriteTo(class SaveJournalWriter & journal);
    // The journal has the save as it is now.
    void Committed(uint64_t commit);
    // The host files have the save as it was at the last Committed.
    void Applied();
    // The journal is gone and they may not.
    void Lost();

    SaveStore & m_store;
    const std::string m_path;
    const bool m_compressed;
    const VirtualDir m_host_directory;
    const std::filesystem::path m_host;

    std::mutex m_mutex;
    NodePtr m_root;
    std::weak_ptr<Use> m_use;
    // What there may be on the host before the journals are applied, and what the last one leaves.
    HostPaths m_host_paths;
    HostPaths m_committed_paths;
    uint64_t m_memory = 0;
    // Changed since the last commit.
    bool m_dirty = false;
    // Number of the last commit, for SaveStore.
    uint64_t m_commit = 0;
};

// The saves of one NAND directory: which ones are open, and their commits. The guest only waits for the
// journal of a commit. A thread then puts it in the host files.
class SaveStore : public std::enable_shared_from_this<SaveStore>
{
public:
    static std::shared_ptr<SaveStore> Get(const std::filesystem::path & root);

    // The two functions below for all the stores that Get returned
    static void SerializeAllChanges(Common::StateArchive & ar);
    static void ForgetAllChanges();

    // background: whether there is a thread. Without it the owner calls ApplyCommits (tests).
    SaveStore(std::filesystem::path root, bool background);
    // Applies what was committed.
    ~SaveStore();

    SaveStore(const SaveStore &) = delete;
    SaveStore & operator=(const SaveStore &) = delete;

    // Finishes the commits that a stopped run left.
    void Recover();

    // `path` is that of `host` below the root. Null if it cannot be read as it was at its last commit.
    VirtualDir Open(std::string_view path, const VirtualDir & host);

    const std::filesystem::path & HostRoot() const
    {
        return m_root;
    }

    // Keeps the changes of all of them, or of none. They must be of this store.
    bool Commit(std::span<const std::shared_ptr<SaveTransaction>> saves);

    // What the guest has changed in the saves that are open and has not committed. When loading, a save gets
    // its changes the next time it is opened, until ForgetChanges.
    void SerializeChanges(Common::StateArchive & ar);
    void ForgetChanges();

    // Puts the commits made so far in the host files.
    void ApplyCommits();

    // For a game that starts: copies the save if it changed since the last copy, then compresses the files
    // that are not yet.
    void Prepare(std::string_view path);

    // Newest first.
    std::vector<SaveBackup> Backups(std::string_view path) const;
    // Of all the saves of a game, those that were deleted too, newest first. user: its 16 bytes, or null for
    // those of every user. The saves that all users share are always there.
    std::vector<SaveBackup> GameBackups(uint64_t program_id, const uint8_t * user) const;
    // Puts a copy in the place of the save, all of it or nothing. The save as it is now is copied first.
    // False if it cannot, or if the save is open.
    bool Restore(std::string_view path, std::string_view backup);
    // The save as a zip file that NXEmu and other emulators can import.
    bool Export(std::string_view path, const std::filesystem::path & zip);

private:
    // Keeps other processes from changing the host files, for as long as it is there.
    class HostFilesLock;

    // Needs m_apply_mutex. Empty if a journal could not be read.
    std::optional<SaveReplayResult> Apply();
    // These need m_mutex.
    VirtualDir OpenAgain(std::string_view path);
    VirtualDir Root(const std::shared_ptr<SaveTransaction> & save);
    std::shared_ptr<void> LockJournals();
    void Work();
    bool IsOpen(std::string_view path);
    void ReplaceHostFile(const std::string & save, const std::filesystem::path & staging, const std::filesystem::path & target);
    std::filesystem::path HostPath(std::string_view path) const;
    std::filesystem::path BackupDirectory(std::string_view path) const;

    const std::filesystem::path m_root;
    const std::filesystem::path m_journals;
    const std::filesystem::path m_backups;
    const bool m_background;

    // Order: m_apply_mutex, m_mutex, SaveTransaction::m_mutex.
    std::mutex m_apply_mutex;
    std::mutex m_mutex;
    std::map<std::string, std::weak_ptr<SaveTransaction>, std::less<>> m_open;
    // With a commit that is not in the host files yet. This keeps them open.
    std::set<std::shared_ptr<SaveTransaction>> m_waiting;
    std::map<std::string, std::vector<SaveChange>, std::less<>> m_loaded_changes;
    uint64_t m_commits = 0;
    uint64_t m_tried = 0;
    std::weak_ptr<void> m_process_lock;

    std::condition_variable m_wake;
    bool m_has_work = false;
    bool m_stop = false;
    std::thread m_worker;
};

// Commits the saves these directories belong to, together. The others have nothing to commit.
bool CommitSaves(std::span<const VirtualDir> directories);

} // namespace FileSys
