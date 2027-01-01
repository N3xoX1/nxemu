// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Save data commits (save_transaction.cpp, save_journal.cpp) on real files. After a stop at any point
// a save is as it was at one of its commits, never between two.
//   test_save_transactions [seed]                  everything
//   test_save_transactions random <seed> <rounds>  only the random part, for longer
//   test_save_transactions bench                   time of a commit

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <share.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "common/state_archive.h"
#include "core/file_sys/save_backup.h"
#include "core/file_sys/save_file.h"
#include "core/file_sys/save_journal.h"
#include "core/file_sys/save_transaction.h"
#include "core/file_sys/vfs/vfs_real.h"

namespace
{

namespace fs = std::filesystem;
using FileSys::SaveStore;
using FileSys::VirtualDir;
using FileSys::VirtualFile;
using Bytes = std::vector<uint8_t>;

int g_failures = 0;
std::string g_context;

void Check(bool ok, const std::string & what)
{
    if (!ok)
    {
        ++g_failures;
        std::printf("FAIL %s: %s\n", g_context.c_str(), what.c_str());
    }
}

// What a save holds. A directory has no bytes.
struct Entry
{
    bool is_directory = false;
    Bytes bytes;
    bool operator==(const Entry &) const = default;
};
using Contents = std::map<std::string, Entry>;

// Stops the production code like a crash: nothing there catches it.
struct Stopped
{
};
std::atomic<int> g_steps_left = -1;

void StopByThrow()
{
    if (g_steps_left >= 0 && g_steps_left-- == 0)
    {
        throw Stopped{};
    }
}

void StopByExit()
{
    if (g_steps_left-- == 0)
    {
        _exit(77);
    }
}

const std::string SaveA = "user/save/A";
const std::string SaveB = "user/save/B";

// What the guest wrote to a host file.
Bytes Decoded(const fs::path & path)
{
    FileSys::SaveFileReader reader(path, true);
    Bytes bytes(reader.Size());
    Check(reader.Read(bytes, 0), "read " + path.string());
    return bytes;
}

Bytes Raw(const fs::path & path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

void WriteRaw(const fs::path & path, const Bytes & bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

Bytes Noise(size_t size, uint32_t seed)
{
    std::mt19937 random(seed);
    Bytes bytes(size);
    for (uint8_t & byte : bytes)
    {
        byte = static_cast<uint8_t>(random());
    }
    return bytes;
}

class Nand
{
public:
    explicit Nand(const fs::path & path) :
        root(path)
    {
        fs::create_directories(root / SaveA);
        fs::create_directories(root / SaveB);
    }

    // Like a new process: no store and no open file is left.
    void Restart(bool background = false)
    {
        store.reset();
        vfs = std::make_shared<FileSys::RealVfsFilesystem>();
        store = std::make_shared<SaveStore>(root, background);
    }

    // With the host files in place, which a thread does in NXEmu.
    bool Commit(const std::vector<VirtualDir> & saves)
    {
        const bool committed = FileSys::CommitSaves(saves);
        store->ApplyCommits();
        return committed;
    }

    VirtualDir Open(const std::string & save)
    {
        return store->Open(save, vfs->OpenDirectory((root / save).string(), VirtualFileOpenMode::ReadWrite));
    }

    Contents OnDisk(const std::string & save) const
    {
        Contents contents;
        for (const fs::directory_entry & entry : fs::recursive_directory_iterator(root / save))
        {
            // Left by a stop, and never shown to the guest.
            if (entry.path().filename() == FileSys::SaveStagingName)
            {
                continue;
            }
            Entry & out = contents[entry.path().lexically_relative(root / save).generic_string()];
            out.is_directory = entry.is_directory();
            if (!out.is_directory)
            {
                out.bytes = Decoded(entry.path());
            }
        }
        return contents;
    }

    size_t JournalFiles() const
    {
        size_t count = 0;
        const fs::path journals = root / "nxemu_save_journal";
        if (fs::exists(journals))
        {
            for (const fs::directory_entry & entry : fs::directory_iterator(journals))
            {
                count += entry.path().filename() != "lock";
            }
        }
        return count;
    }

    uintmax_t JournalSize() const
    {
        uintmax_t size = 0;
        for (const fs::directory_entry & entry : fs::directory_iterator(root / "nxemu_save_journal"))
        {
            size += entry.file_size();
        }
        return size;
    }

    const fs::path root;
    std::shared_ptr<FileSys::RealVfsFilesystem> vfs;
    std::shared_ptr<SaveStore> store;
};

void ReadInto(const VirtualDir & directory, const std::string & prefix, Contents & contents)
{
    for (const VirtualFile & file : directory->GetFiles())
    {
        contents[prefix + file->GetName()] = {false, file->ReadAllBytes()};
    }
    for (const VirtualDir & child : directory->GetSubdirectories())
    {
        contents[prefix + child->GetName()] = {true, {}};
        ReadInto(child, prefix + child->GetName() + "/", contents);
    }
}

// The save as the guest reads it.
Contents AsGuest(const VirtualDir & save)
{
    Contents contents;
    ReadInto(save, "", contents);
    return contents;
}

Bytes Pattern(size_t size, uint8_t seed)
{
    Bytes bytes(size);
    for (size_t i = 0; i < size; ++i)
    {
        bytes[i] = static_cast<uint8_t>(i * 31 + (i >> 8) + seed);
    }
    return bytes;
}

void Put(const VirtualDir & save, const std::string & path, const Bytes & bytes)
{
    const VirtualFile file = save->CreateFileRelative(path);
    Check(file && file->Write(bytes.data(), bytes.size(), 0) == bytes.size(), "write " + path);
}

// Everything a commit can have to do, on two saves.
void MakeBase(Nand & nand)
{
    const VirtualDir a = nand.Open(SaveA);
    const VirtualDir b = nand.Open(SaveB);
    Put(a, "slot0.sav", Pattern(100000, 1));
    Put(a, "slot1.sav", Pattern(40000, 2));
    Put(a, "old.bin", Pattern(5000, 3));
    Put(a, "gone/deep/x", Pattern(10, 4));
    Put(a, "turns_to_dir", Pattern(20, 5));
    Put(a, "turns_to_file/y", Pattern(30, 6));
    Put(a, "names/one", Pattern(20000, 7));
    Put(b, "index", Pattern(64, 8));
    Check(nand.Commit({a, b}), "base commit");
}

void Change(const VirtualDir & a, const VirtualDir & b)
{
    const Bytes small = Pattern(300, 50);
    a->GetFile("slot0.sav")->Write(small.data(), small.size(), 16300);
    a->GetFile("slot1.sav")->Resize(1000);
    a->GetFile("slot1.sav")->Resize(50000);
    a->DeleteFile("old.bin");
    a->DeleteSubdirectoryRecursive("gone");
    a->DeleteFile("turns_to_dir");
    a->CreateSubdirectory("turns_to_dir/sub");
    a->DeleteSubdirectoryRecursive("turns_to_file");
    Put(a, "turns_to_file", Pattern(17000, 51));
    a->GetSubdirectory("names")->Rename("renamed");
    // The usual safe way to save: write apart, then swap the names.
    Put(a, "new.tmp", Pattern(30000, 52));
    a->GetFile("slot0.sav")->Rename("slot0.bak");
    a->GetFile("new.tmp")->Rename("slot0.sav");
    const Bytes index = Pattern(64, 53);
    b->GetFile("index")->Write(index.data(), index.size(), 0);
}

void GuestView(const fs::path & path)
{
    g_context = "guest view";
    Nand nand(path);
    std::ofstream(nand.root / SaveA / ".nxemu_save_size") << "size";
    nand.Restart();
    MakeBase(nand);
    const Contents before = nand.OnDisk(SaveA);
    const VirtualDir a = nand.Open(SaveA);
    const VirtualDir other_user = nand.Open(SaveA);
    const VirtualDir b = nand.Open(SaveB);
    Change(a, b);

    const Contents seen = AsGuest(a);
    Check(seen.at("slot0.sav").bytes == Pattern(30000, 52) && !seen.contains("old.bin"), "the guest reads its own changes");
    Bytes grown = Pattern(1000, 2);
    grown.resize(50000);
    Check(seen.at("slot1.sav").bytes == grown, "bytes cut off do not come back");
    const VirtualFile changed = b->CreateFile("changed");
    const Bytes long_bytes = Pattern(20000, 9);
    changed->Write(long_bytes.data(), long_bytes.size(), 0);
    Check(changed->Resize(100) && changed->Resize(20000), "resize");
    Bytes cut = Pattern(100, 9);
    cut.resize(20000);
    Check(changed->ReadAllBytes() == cut, "nor do those that were not committed");
    Check(AsGuest(other_user) == seen, "all users of a save see the same");
    Check(!seen.contains(".nxemu_save_size"), "our own file is not shown");
    Check(nand.OnDisk(SaveA) == before, "no host file changes before the commit");
    Check(!a->DeleteSubdirectory("renamed"), "a directory with files needs the recursive delete");
    Check(a->GetFileTimeStamp("new_file").created == 0 && a->GetFileTimeStamp("turns_to_file").modified != 0, "time stamps");

    Check(nand.Commit({a}), "commit");
    Contents after = nand.OnDisk(SaveA);
    after.erase(".nxemu_save_size");
    Check(after == seen, "the host files are what the guest saw");
    Check(AsGuest(a) == seen, "the guest sees the same after the commit");
    Check(nand.JournalFiles() == 0, "no journal is left");
    Check(nand.OnDisk(SaveB).at("index").bytes == Pattern(64, 8), "the other save was not committed");
    Check(fs::exists(nand.root / SaveA / ".nxemu_save_size"), "our own file is still there");
}

// The guest goes on before the host files have its commit.
void ChangedBeforeApplied(const fs::path & path)
{
    g_context = "changed before applied";
    Nand nand(path);
    nand.Restart();
    MakeBase(nand);
    Contents committed;
    {
        const VirtualDir a = nand.Open(SaveA);
        const VirtualDir b = nand.Open(SaveB);
        const Contents base = nand.OnDisk(SaveA);
        Change(a, b);
        committed = AsGuest(a);
        Check(FileSys::CommitSaves({{a, b}}), "commit");
        Check(nand.OnDisk(SaveA) == base && nand.JournalFiles() == 1, "the commit only writes a journal");

        const Bytes small = Pattern(10, 90);
        a->GetFile("slot0.sav")->Write(small.data(), small.size(), 20000);
        a->GetFile("slot0.bak")->Resize(17000);
        a->GetFile("slot0.bak")->Resize(18000);
        a->GetFile("slot1.sav")->Rename("slot2.sav");
        a->DeleteFile("turns_to_file");
        Put(a, "slot1.sav", Pattern(50, 91));
        Put(a, "after", Pattern(50, 92));
        const Contents changed = AsGuest(a);
        {
            // Back to how the host files are, which the journal is about to change.
            const VirtualFile index = b->GetFile("index");
            const Bytes more = Pattern(100, 94);
            index->Write(more.data(), more.size(), 20000);
            b->CreateSubdirectory("dir");
            Check(FileSys::CommitSaves({{b}}), "commit");
            index->Resize(64);
            b->DeleteSubdirectory("dir");
            Check(FileSys::CommitSaves({{b}}), "commit");
            b->CreateSubdirectory("dir");
            Check(FileSys::CommitSaves({{b}}), "commit");
        }
        nand.store->ApplyCommits();
        Check(nand.OnDisk(SaveB) == AsGuest(b) && nand.OnDisk(SaveB).size() == 2, "the last of several commits");
        {
            const VirtualFile index = b->GetFile("index");
            const Contents before = AsGuest(b);
            const Bytes more = Pattern(100, 95);
            index->Write(more.data(), more.size(), 20000);
            Check(FileSys::CommitSaves({{b}}), "commit");
            index->Resize(64);
            Check(AsGuest(b) == before && nand.Commit({b}) && nand.OnDisk(SaveB) == before, "a file that is again as the host has it");
            Put(b, "big", Pattern(100000, 96));
            Check(nand.Commit({b}), "commit");
            b->GetFile("big")->Write(more.data(), 1, 0);
            Check(FileSys::CommitSaves({{b}}) && nand.JournalSize() < 20000, "a commit only has what changed since the last one");
            nand.store->ApplyCommits();
        }
        Check(nand.OnDisk(SaveA) == committed && nand.JournalFiles() == 0, "the host files are those of the commit");
        Check(AsGuest(a) == changed, "the guest keeps what it changed since");
        Check(a->GetFileTimeStamp("after").modified != 0, "time stamp of a file that is not on the host");
    }
    Check(AsGuest(nand.Open(SaveA)) == committed, "which goes with the last user");
    {
        const VirtualDir a = nand.Open(SaveA);
        Put(a, "x", Pattern(50, 93));
        committed = AsGuest(a);
        Check(FileSys::CommitSaves({{a}}), "commit");
    }
    Check(nand.JournalFiles() == 1 && AsGuest(nand.Open(SaveA)) == committed && nand.JournalFiles() == 1,
          "a save opened again does not wait for its host files");
    {
        const VirtualDir a = nand.Open(SaveA);
        a->DeleteFile("x");
    }
    Check(AsGuest(nand.Open(SaveA)) == committed && nand.JournalFiles() == 0, "unless it was closed without a commit");
}

// With the thread: many commits, and the guest never waits for the host files.
void Background(const fs::path & path)
{
    g_context = "thread";
    Nand nand(path);
    nand.Restart(true);
    std::mt19937 random(3);
    Contents model;
    for (int round = 0; round < 400; ++round)
    {
        const VirtualDir a = nand.Open(SaveA);
        for (int edit = 0; edit < 3; ++edit)
        {
            const std::string name(1, static_cast<char>('a' + random() % 4));
            Bytes & bytes = model[name].bytes;
            const VirtualFile file = a->GetFile(name) ? a->GetFile(name) : a->CreateFile(name);
            const size_t offset = random() % 40000;
            if (random() % 4 == 0)
            {
                Check(file->Resize(offset), "resize");
                bytes.resize(offset);
                continue;
            }
            const Bytes part = Pattern(1 + random() % 20000, static_cast<uint8_t>(random()));
            Check(file->Write(part.data(), part.size(), offset) == part.size(), "write");
            bytes.resize(std::max(bytes.size(), offset + part.size()));
            std::copy(part.begin(), part.end(), bytes.begin() + static_cast<std::ptrdiff_t>(offset));
        }
        Check(AsGuest(a) == model, "the guest reads its changes in round " + std::to_string(round));
        Check(FileSys::CommitSaves({{a}}), "commit");
        Check(AsGuest(a) == model, "and after the commit");
        if (round % 50 == 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
    }
    // Waits for the thread.
    nand.store.reset();
    Check(nand.OnDisk(SaveA) == model && nand.JournalFiles() == 0, "all is in the host files at the end");
}

void DroppedWithoutCommit(const fs::path & path)
{
    g_context = "no commit";
    Nand nand(path);
    nand.Restart();
    MakeBase(nand);
    const Contents before = nand.OnDisk(SaveA);
    {
        const VirtualDir a = nand.Open(SaveA);
        Change(a, nand.Open(SaveB));
    }
    Check(nand.OnDisk(SaveA) == before && AsGuest(nand.Open(SaveA)) == before, "the save is that of the last commit");
}

// What a save state does with changes that the guest has not committed.
void ChangesInAState(const fs::path & path)
{
    g_context = "changes in a state";
    Nand nand(path);
    nand.Restart();
    MakeBase(nand);
    const auto save = [&] {
        Common::StateArchive ar;
        nand.store->SerializeChanges(ar);
        return ar.TakeData();
    };
    const auto load = [&](const std::vector<uint8_t> & state) {
        Common::StateArchive ar{std::span<const uint8_t>(state)};
        nand.store->SerializeChanges(ar);
    };

    VirtualDir a = nand.Open(SaveA);
    VirtualDir b = nand.Open(SaveB);
    const std::vector<uint8_t> unchanged = save();
    const Contents base = AsGuest(a);
    Change(a, b);
    const Contents seen_a = AsGuest(a);
    const Contents seen_b = AsGuest(b);
    const std::vector<uint8_t> state = save();
    Check(unchanged.size() < 100 && state.size() > 30000, "only changes are saved");
    a.reset();
    b.reset();
    Check(save() == unchanged, "changes that were dropped are not saved");

    // In the same run, with a commit that waits for its thread
    a = nand.Open(SaveA);
    Put(a, "later", Pattern(40000, 60));
    Check(FileSys::CommitSaves({{a}}), "commit");
    a.reset();
    load(state);
    a = nand.Open(SaveA);
    Contents expected = seen_a;
    expected["later"] = {false, Pattern(40000, 60)};
    Check(AsGuest(a) == expected, "the changes come back, and the last commit stays");
    Check(AsGuest(nand.Open(SaveB)) == seen_b, "in each save");
    a.reset();
    Check(!AsGuest(nand.Open(SaveA)).contains("new_file"), "without a commit they are dropped again");

    // In another run
    nand.store->ApplyCommits();
    nand.Restart();
    load(state);
    a = nand.Open(SaveA);
    Check(nand.Commit({a}), "commit");
    Check(AsGuest(a) == expected && nand.OnDisk(SaveA) == expected, "a commit keeps them");
    nand.store->ForgetChanges();
    Check(AsGuest(nand.Open(SaveB)) != seen_b, "a save that was not opened gets none after the load");

    // Taken after a commit that is not in the host files yet
    Put(a, "slot1.sav", Pattern(500, 61));
    Check(FileSys::CommitSaves({{a}}), "commit");
    a->GetFile("later")->Rename("moved");
    expected = AsGuest(a);
    const std::vector<uint8_t> waiting = save();
    a.reset();
    nand.store->ApplyCommits();
    nand.Restart();
    load(waiting);
    Check(AsGuest(nand.Open(SaveA)) == expected, "a new name after a commit");
    Check(base != expected, "the test changes something");
}

// Files that become directories, and commits that are newer than the state
void DirectoriesInAState(const fs::path & path)
{
    g_context = "directories in a state";
    Nand nand(path);
    nand.Restart();
    VirtualDir a = nand.Open(SaveA);
    Put(a, "swap", Pattern(100, 1));
    Check(a->CreateSubdirectory("old") != nullptr && a->CreateSubdirectory("old/inner") != nullptr, "directories");
    Put(a->GetSubdirectory("old"), "gone", Pattern(200, 2));
    Put(a->GetSubdirectory("old")->GetSubdirectory("inner"), "gone", Pattern(300, 3));
    Check(nand.Commit({a}), "commit");

    // Not committed: the file is an empty directory now, and the directory is a file.
    Check(a->DeleteFile("swap") && a->CreateSubdirectory("swap") != nullptr, "a file becomes a directory");
    Check(a->DeleteSubdirectoryRecursive("old"), "remove");
    Put(a, "old", Pattern(400, 4));
    const Contents seen = AsGuest(a);
    Common::StateArchive saving;
    nand.store->SerializeChanges(saving);
    const std::vector<uint8_t> state = saving.TakeData();
    const auto load = [&] {
        Common::StateArchive ar{std::span<const uint8_t>(state)};
        nand.store->SerializeChanges(ar);
    };
    a.reset();
    load();
    a = nand.Open(SaveA);
    Check(AsGuest(a) == seen, "the changes come back");
    a.reset();

    // The game goes on after the save, and commits a file in the directory that the state removed.
    a = nand.Open(SaveA);
    Put(a->GetSubdirectory("old"), "newer", Pattern(500, 5));
    Put(a->GetSubdirectory("old")->GetSubdirectory("inner"), "newer", Pattern(600, 6));
    Check(nand.Commit({a}), "commit");
    a.reset();
    load();
    a = nand.Open(SaveA);
    Check(a != nullptr, "the save opens");
    const Contents loaded = AsGuest(a);
    Check(loaded.contains("old/newer") && loaded.contains("old/inner/newer"), "newer files stay");
    Check(!loaded.contains("old/gone") && !loaded.contains("old/inner/gone"), "files that the state removed go");
    Check(loaded.at("swap") == seen.at("swap"), "the empty directory comes back");
    a.reset();

    // New in the state, and then the game commits the other kind under the same name, or a file above it.
    a = nand.Open(SaveA);
    Check(a->CreateSubdirectory("new_directory") != nullptr && a->CreateSubdirectory("above") != nullptr, "directories");
    Put(a, "new_file", Pattern(700, 7));
    Put(a->GetSubdirectory("above"), "inside", Pattern(800, 8));
    Common::StateArchive conflicting;
    nand.store->SerializeChanges(conflicting);
    const std::vector<uint8_t> conflicts = conflicting.TakeData();
    a.reset();
    a = nand.Open(SaveA);
    Put(a, "new_directory", Pattern(900, 9));
    Put(a, "above", Pattern(1000, 10));
    Check(a->CreateSubdirectory("new_file") != nullptr, "directory");
    Check(nand.Commit({a}), "commit");
    const Contents newer = AsGuest(a);
    a.reset();
    Common::StateArchive ar{std::span<const uint8_t>(conflicts)};
    nand.store->SerializeChanges(ar);
    a = nand.Open(SaveA);
    Check(a != nullptr, "the save opens when something newer is in the way");
    Check(AsGuest(a) == newer, "what the game committed later is never removed");
}

// A state that is damaged but has the right checksums
void EmptyNamesInAState(const fs::path & path)
{
    g_context = "empty names in a state";
    Nand nand(path);
    nand.Restart();
    for (const FileSys::SaveChange::Kind kind : {FileSys::SaveChange::Kind::File, FileSys::SaveChange::Kind::Directory, FileSys::SaveChange::Kind::RemovedFile, FileSys::SaveChange::Kind::RemovedDirectory})
    {
        std::map<std::string, std::vector<FileSys::SaveChange>, std::less<>> changes;
        changes[SaveA].push_back({kind, "", {}});
        Common::StateArchive saving;
        saving(changes);
        const std::vector<uint8_t> state = saving.TakeData();
        Common::StateArchive ar{std::span<const uint8_t>(state)};
        nand.store->SerializeChanges(ar);
        const bool removes = kind == FileSys::SaveChange::Kind::RemovedFile || kind == FileSys::SaveChange::Kind::RemovedDirectory;
        Check((nand.Open(SaveA) != nullptr) == removes, "the root stays");
        nand.store->ForgetChanges();
    }
}

void HostNames(const fs::path & path)
{
    g_context = "names";
    Nand nand(path);
    nand.Restart();
    const VirtualDir a = nand.Open(SaveA);
    Check(!a->CreateFile("..") && !a->CreateFile("") && !a->CreateSubdirectory("x/../../y"), "no way out of the save");
    Check(!a->GetFileRelative("../B/index"), "no way into another save");
    Check(!a->CreateFile(std::string(300, 'n')), "too long for the host");
#ifdef _WIN32
    Check(!a->CreateFile("a:b") && !a->CreateFile("nul.sav") && !a->CreateFile("dot."), "not a Windows name");
    Check(!a->CreateFile("\xff\xfe"), "not UTF-8");
    Put(a, "Case.sav", Pattern(10, 1));
    Check(a->GetFile("case.SAV") != nullptr, "one file for the host is one file for the guest");
#endif
    Put(a, "\xe3\x82\xbb\xe3\x83\xbc\xe3\x83\x96.sav", Pattern(10, 2));
    const Contents seen = AsGuest(a);
    Check(nand.Commit({a}), "commit");
    nand.Restart();
    Check(AsGuest(nand.Open(SaveA)) == seen, "names outside of ASCII");
}

// "..", "." and an empty name lead back to the directory itself, which must stay.
void RootStays(const fs::path & path)
{
    fs::remove_all(path);
    fs::create_directories(path / "root" / "child");
    std::shared_ptr<FileSys::RealVfsFilesystem> vfs = std::make_shared<FileSys::RealVfsFilesystem>();
    const VirtualDir root = vfs->OpenDirectory((path / "root").string(), VirtualFileOpenMode::ReadWrite);
    for (const char * const name : {"..", ".", "", "child/..", "../.."})
    {
        Check(!root->DeleteSubdirectoryRecursive(name) && fs::exists(path / "root" / "child"), std::string("the root is deleted through \"") + name + "\"");
        Check(!root->DeleteSubdirectory(name) && fs::exists(path / "root"), std::string("the empty root is deleted through \"") + name + "\"");
    }
    Check(root->DeleteSubdirectoryRecursive("child") && !fs::exists(path / "root" / "child"), "a real subdirectory is not deleted");
}

// Stops a commit before each of its changes to a host file, and checks the save after a restart.
void EveryStop(const fs::path & path)
{
    int stops = 0;
    bool finished = false;
    size_t old_count = 0;
    for (int stop = 0; !finished; ++stop)
    {
        g_context = "stop at " + std::to_string(stop);
        const fs::path run = path / std::to_string(stop);
        Nand nand(run);
        nand.Restart();
        MakeBase(nand);
        const Contents old_a = nand.OnDisk(SaveA);
        const Contents old_b = nand.OnDisk(SaveB);
        Contents new_a;
        Contents new_b;
        {
            const VirtualDir a = nand.Open(SaveA);
            const VirtualDir b = nand.Open(SaveB);
            Change(a, b);
            new_a = AsGuest(a);
            new_b = AsGuest(b);
            g_steps_left = stop;
            FileSys::save_journal_step = &StopByThrow;
            try
            {
                finished = nand.Commit({a, b});
            }
            catch (const Stopped &)
            {
                ++stops;
            }
        }
        // The recovery is stopped as well, once, further each time.
        g_steps_left = stop / 2;
        try
        {
            nand.Restart();
            nand.store->Recover();
        }
        catch (const Stopped &)
        {
        }
        FileSys::save_journal_step = nullptr;
        nand.Restart();
        nand.store->Recover();
        const Contents a = nand.OnDisk(SaveA);
        const Contents b = nand.OnDisk(SaveB);
        const bool is_old = a == old_a && b == old_b;
        Check(is_old || (a == new_a && b == new_b), "both saves are whole and of the same commit");
        Check(!finished || !is_old, "a finished commit is kept");
        Check(AsGuest(nand.Open(SaveA)) == a, "the guest reads the host files");
        Check(nand.JournalFiles() == 0, "nothing is left of the journal");
        old_count += is_old;
        fs::remove_all(run);
    }
    g_context = "every stop";
    Check(old_count > 1 && stops > static_cast<int>(old_count) + 10, "stops before and after the commit point");
    std::printf("%d stops in one commit, %zu left the old saves\n", stops, old_count);
}

int RunChild(const std::string & self, const char * kind, const fs::path & path, int stop)
{
    const std::string stop_text = std::to_string(stop);
    const std::string path_text = path.string();
#ifdef _WIN32
    const std::string quoted = '"' + path_text + '"';
    return static_cast<int>(_spawnl(_P_WAIT, self.c_str(), "test", kind, quoted.c_str(), stop_text.c_str(), nullptr));
#else
    const pid_t pid = fork();
    if (pid == 0)
    {
        execl(self.c_str(), self.c_str(), kind, path_text.c_str(), stop_text.c_str(), nullptr);
        _exit(1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

int Child(const fs::path & path, int stop)
{
    Nand nand(path);
    nand.Restart();
    const VirtualDir a = nand.Open(SaveA);
    const VirtualDir b = nand.Open(SaveB);
    Change(a, b);
    g_steps_left = stop;
    FileSys::save_journal_step = &StopByExit;
    return nand.Commit({a, b}) ? 0 : 1;
}

// Numbered commits of both saves, with the thread. Each makes a file once it has returned.
constexpr int NumberedCommits = 12;
int NumberedChild(const fs::path & path, int stop)
{
    Nand nand(path);
    nand.Restart(true);
    g_steps_left = stop;
    FileSys::save_journal_step = &StopByExit;
    for (int number = 1; number <= NumberedCommits; ++number)
    {
        const VirtualDir a = nand.Open(SaveA);
        const VirtualDir b = nand.Open(SaveB);
        Put(a, "f" + std::to_string(number % 3), Pattern(20000, static_cast<uint8_t>(number)));
        Put(a, "number", {static_cast<uint8_t>(number)});
        Put(b, "number", {static_cast<uint8_t>(number)});
        if (!FileSys::CommitSaves({{a, b}}))
        {
            return 1;
        }
        std::ofstream(path / ("returned" + std::to_string(number)));
    }
    return 0;
}

void EndedWithThread(const std::string & self, const fs::path & path)
{
    int ended = 0;
    int last = 0;
    for (int stop = 1; stop < 150; stop += 6)
    {
        g_context = "process with a thread ended at " + std::to_string(stop);
        const fs::path run = path / std::to_string(stop);
        Nand nand(run);
        const int result = RunChild(self, "numbered", run, stop);
        Check(result == 77 || result == 0, "child result " + std::to_string(result));
        ended += result == 77;
        int returned = 0;
        while (fs::exists(run / ("returned" + std::to_string(returned + 1))))
        {
            ++returned;
        }
        nand.Restart();
        nand.store->Recover();
        const Contents a = nand.OnDisk(SaveA);
        const Contents b = nand.OnDisk(SaveB);
        const int number = a.contains("number") ? a.at("number").bytes.at(0) : 0;
        Contents expected;
        for (int commit = 1; commit <= number; ++commit)
        {
            expected["f" + std::to_string(commit % 3)].bytes = Pattern(20000, static_cast<uint8_t>(commit));
            expected["number"].bytes = {static_cast<uint8_t>(commit)};
        }
        Check(a == expected && (b.contains("number") ? b.at("number").bytes.at(0) : 0) == number, "both saves are of the same commit");
        // One can be stopped between its journal and the note that it returned.
        Check(number == returned || number == returned + 1, "no commit that returned is lost");
        last = std::max(last, number);
        nand.store.reset();
        fs::remove_all(run);
    }
    g_context = "process with a thread";
    Check(ended > 10 && last > 3, "stops in many places");
}

// The same with a process that really ends, buffers of the C library included.
void EndedProcess(const std::string & self, const fs::path & path)
{
    g_context = "ended process";
    Nand expected(path / "expected");
    expected.Restart();
    MakeBase(expected);
    const Contents old_a = expected.OnDisk(SaveA);
    const Contents old_b = expected.OnDisk(SaveB);
    Check(Child(path / "expected", -1) == 0, "commit without a stop");
    FileSys::save_journal_step = nullptr;
    const Contents new_a = expected.OnDisk(SaveA);
    const Contents new_b = expected.OnDisk(SaveB);

    int result = 77;
    for (int stop = 0; result == 77; ++stop)
    {
        g_context = "process ended at " + std::to_string(stop);
        const fs::path run = path / std::to_string(stop);
        {
            Nand nand(run);
            nand.Restart();
            MakeBase(nand);
        }
        result = RunChild(self, "child", run, stop);
        Check(result == 77 || result == 0, "child result " + std::to_string(result));
        Nand nand(run);
        nand.Restart();
        nand.store->Recover();
        const Contents a = nand.OnDisk(SaveA);
        const Contents b = nand.OnDisk(SaveB);
        Check((a == old_a && b == old_b && result == 77) || (a == new_a && b == new_b), "both saves are whole and of the same commit");
        nand.store.reset();
        fs::remove_all(run);
    }
}

// A host file that cannot be written after the commit point: the commit counts, and is finished later.
void HostFileBusy(const fs::path & path)
{
    g_context = "busy host file";
    Nand nand(path);
    nand.Restart();
    MakeBase(nand);
    const VirtualDir a = nand.Open(SaveA);
    const VirtualDir b = nand.Open(SaveB);
    Change(a, b);
    const Contents first = AsGuest(a);
    // A directory with a file in it where the commit wants to write a file.
    const fs::path obstacle = nand.root / SaveA / "slot0.bak";
    fs::create_directories(obstacle / "in the way");
    Check(nand.Commit({a, b}), "the commit counts");
    Check(nand.JournalFiles() == 1, "its journal waits");
    Check(AsGuest(a) == first, "the guest still reads the new save");

    Check(nand.Commit({a, b}) && nand.JournalFiles() == 1, "a commit without a change adds nothing");
    Put(a, "later", Pattern(100, 60));
    a->DeleteFile("turns_to_file");
    // This one could be written, but the first would then go over it.
    a->DeleteFile("slot0.bak");
    const Contents second = AsGuest(a);
    Check(nand.Commit({a}) && nand.JournalFiles() == 2, "so does the next one, which waits behind it");
    Check(AsGuest(a) == second, "the guest reads the second commit");

    const std::shared_ptr<SaveStore> new_run = std::make_shared<SaveStore>(nand.root, false);
    Check(!new_run->Open(SaveA, nullptr), "a save with a part of a commit is not opened");
    fs::remove_all(obstacle);
    const VirtualDir reopened = new_run->Open(SaveA, nullptr);
    Check(reopened && AsGuest(reopened) == second && nand.OnDisk(SaveA) == second, "both commits are there once it can be written");
    Check(nand.OnDisk(SaveB).at("index").bytes == Pattern(64, 53) && nand.JournalFiles() == 0, "and the other save");
}

void DamagedJournals(const fs::path & path)
{
    g_context = "damaged journal";
    Nand nand(path);
    nand.Restart();
    MakeBase(nand);
    const Contents old_a = nand.OnDisk(SaveA);
    const Contents old_b = nand.OnDisk(SaveB);
    const fs::path journals = nand.root / "nxemu_save_journal";
    {
        // Finished, but not applied.
        FileSys::SaveJournalWriter writer(journals);
        writer.AddSave(SaveB);
        writer.WriteFile(SaveB + "/index", 0, 40000);
        writer.WriteData(0, Pattern(40000, 70));
        writer.Finish();
    }
    fs::path journal;
    for (const fs::directory_entry & entry : fs::directory_iterator(journals))
    {
        if (entry.path().extension() == ".journal")
        {
            journal = entry.path();
        }
    }
#ifdef _WIN32
    if (std::FILE * const held = _wfsopen(journal.c_str(), L"rb", _SH_DENYRW))
    {
        nand.Restart();
        nand.store->Recover();
        Check(!nand.Open(SaveA), "no save is opened while a journal cannot be read");
        std::fclose(held);
        Check(fs::exists(journal), "and it is not taken for a damaged one");
    }
#endif
    std::ifstream in(journal, std::ios::binary);
    const Bytes good{std::istreambuf_iterator<char>(in), {}};
    in.close();
    fs::remove(journal);
    std::mt19937 random(5);
    for (int i = 0; i < 200; ++i)
    {
        Bytes bad = good;
        if (i % 2 == 0)
        {
            bad.resize(random() % bad.size());
        }
        else
        {
            bad[random() % bad.size()] ^= static_cast<uint8_t>(1 + random() % 255);
        }
        std::ofstream(journal, std::ios::binary).write(reinterpret_cast<const char *>(bad.data()), static_cast<std::streamsize>(bad.size()));
        nand.Restart();
        nand.store->Recover();
        Check(!fs::exists(journal), "it is put aside");
    }
    Check(nand.OnDisk(SaveA) == old_a && nand.OnDisk(SaveB) == old_b, "nothing of it is applied");

    // A whole one after a damaged one: its commit was made on top of the lost one.
    std::ofstream(journal, std::ios::binary).write(reinterpret_cast<const char *>(good.data()), static_cast<std::streamsize>(good.size() / 2));
    {
        FileSys::SaveJournalWriter writer(journals);
        writer.AddSave(SaveB);
        writer.WriteFile(SaveB + "/index", 0, 1);
        writer.Finish();
    }
    nand.Restart();
    nand.store->Recover();
    Check(nand.OnDisk(SaveB) == old_b, "nor what comes after it");

    // Whole, but it names files that are not in a save.
    for (const char * const outside : {"user/save/B/../A/slot0.sav", "user/save/BB/x", "../x", "user/save/A/slot0.sav"})
    {
        FileSys::SaveJournalWriter writer(journals);
        writer.AddSave(SaveB);
        writer.WriteFile(outside, 0, 1);
        writer.Finish();
        nand.Restart();
        nand.store->Recover();
    }
    Check(nand.OnDisk(SaveA) == old_a && nand.OnDisk(SaveB) == old_b && !fs::exists(nand.root / "user/save/BB"), "nothing outside of the save");
}

// The compressed form of a file against its bytes.
void CompressedFiles(const fs::path & path)
{
    g_context = "compressed files";
    fs::create_directories(path);
    const fs::path file = path / "file";
    std::mt19937 random(9);
    const uint64_t sizes[]{0, 1, 100, 0xFFFF, 0x10000, 0x10001, 0x30000, 300000};
    Bytes now;
    for (int round = 0; round < 400; ++round)
    {
        const uint64_t size = random() % 3 == 0 ? sizes[random() % std::size(sizes)] : random() % 300000;
        const uint64_t keep = std::min<uint64_t>({size, now.size(), random() % 2 == 0 ? UINT64_MAX : random() % 300000});
        Bytes next(now.begin(), now.begin() + static_cast<std::ptrdiff_t>(keep));
        next.resize(size);
        FileSys::SaveFileWriter writer(file, keep, size);
        for (uint64_t offset = random() % 100000; offset < size && random() % 4 != 0; offset += random() % 100000)
        {
            const Bytes part = random() % 2 == 0 ? Pattern(1 + random() % 90000, static_cast<uint8_t>(random())) : Noise(1 + random() % 5000, random());
            const size_t count = std::min<size_t>(part.size(), size - offset);
            writer.Write(offset, std::span{part}.first(count));
            std::copy_n(part.begin(), count, next.begin() + static_cast<std::ptrdiff_t>(offset));
            offset += count;
        }
        fs::rename(writer.Finish(), file);
        now = std::move(next);
        Check(Decoded(file) == now, "contents in round " + std::to_string(round));
        FileSys::SaveFileReader reader(file, true);
        Check(reader.IsCompressed() == !now.empty() && reader.Size() == now.size(), "size");
        for (int read = 0; read < 5 && !now.empty(); ++read)
        {
            const uint64_t offset = random() % now.size();
            Bytes part(random() % (now.size() - offset) + 1);
            Check(reader.Read(part, offset) && std::equal(part.begin(), part.end(), now.begin() + static_cast<std::ptrdiff_t>(offset)), "a part");
        }
        Bytes beyond(2);
        Check(!reader.Read(beyond, now.size() - (now.empty() ? 0 : 1)), "past the end");
    }

    // A changed byte or a missing end is never taken for what was saved.
    FileSys::SaveFileWriter writer(file, 0, 150000);
    writer.Write(0, Noise(150000, 1));
    fs::rename(writer.Finish(), file);
    const Bytes contents = Noise(150000, 1);
    const Bytes good = Raw(file);
    int unnoticed = 0;
    for (int i = 0; i < 400; ++i)
    {
        Bytes bad = good;
        if (i % 4 == 0)
        {
            // Below the size of an index it is a small file of another emulator.
            bad.resize(40 + random() % (bad.size() - 40));
        }
        else
        {
            // Past the first 16 bytes, which tell that it is one of ours.
            const size_t end = i % 4 == 1 ? 60 : bad.size();
            bad[16 + random() % (end - 16)] ^= static_cast<uint8_t>(1 + random() % 255);
        }
        WriteRaw(file, bad);
        try
        {
            FileSys::SaveFileReader reader(file, true);
            Bytes bytes(reader.Size());
            unnoticed += reader.Read(bytes, 0) && bytes != contents;
        }
        catch (const FileSys::DamagedSaveFile &)
        {
        }
    }
    Check(unnoticed == 0, std::to_string(unnoticed) + " damaged files were not noticed");
}

// Saves of an older version or another emulator.
void Existing(const fs::path & path)
{
    g_context = "existing save";
    Nand nand(path);
    Contents old;
    old["slot.sav"].bytes = Pattern(200000, 1);
    old["dir"].is_directory = true;
    old["dir/noise"].bytes = Noise(70000, 2);
    old["dir/empty"] = {};
    old["empty_dir"].is_directory = true;
    old["\xe3\x82\xbb.sav"].bytes = Pattern(10, 3);
    const fs::path save = nand.root / SaveA;
    for (const auto & [name, entry] : old)
    {
        const fs::path host = save / fs::path{std::u8string(name.begin(), name.end())};
        entry.is_directory ? static_cast<void>(fs::create_directories(host)) : WriteRaw(host, entry.bytes);
    }
    WriteRaw(save / ".nxemu_save_size", Pattern(16, 4));
    const fs::file_time_type modified = fs::file_time_type::clock::now() - std::chrono::hours(1000);
    fs::last_write_time(save / "slot.sav", modified);
    // Of a stopped run.
    WriteRaw(save / FileSys::SaveStagingName, Pattern(100, 5));

    nand.Restart();
    {
        const VirtualDir a = nand.Open(SaveA);
        Check(AsGuest(a) == old, "it is read as it is");
        const Bytes small = Pattern(10, 6);
        a->GetFile("slot.sav")->Write(small.data(), small.size(), 100000);
        std::copy(small.begin(), small.end(), old["slot.sav"].bytes.begin() + 100000);
        nand.store->Prepare(SaveA);
        Check(nand.store->Backups(SaveA).empty(), "an open save is left alone");
        Check(nand.Commit({a}) && AsGuest(a) == old, "a commit on top of it");
        Check(FileSys::SaveFileReader(save / "slot.sav", true).IsCompressed(), "which compresses the file");
    }
    WriteRaw(save / "slot.sav", old["slot.sav"].bytes);
    fs::last_write_time(save / "slot.sav", modified);
    nand.Restart();
    nand.store->Prepare(SaveA);
    Check(AsGuest(nand.Open(SaveA)) == old, "the guest sees the same after it was compressed");
    Check(FileSys::SaveFileReader(save / "slot.sav", true).IsCompressed() && FileSys::SaveFileReader(save / "dir/noise", true).IsCompressed(),
          "every file is compressed");
    Check(fs::file_size(save / "slot.sav") < 20000, "and smaller");
    Check(Raw(save / ".nxemu_save_size") == Pattern(16, 4), "our own file stays as it is");
    Check(std::chrono::abs(fs::last_write_time(save / "slot.sav") - modified) < std::chrono::seconds(2), "the time it was saved");
    const Bytes compressed = Raw(save / "slot.sav");
    nand.Restart();
    nand.store->Prepare(SaveA);
    Check(Raw(save / "slot.sav") == compressed && nand.store->Backups(SaveA).size() == 1, "once is enough");

    // Not a save of a game.
    WriteRaw(nand.root / "user/save/cache/C/data", Pattern(100000, 7));
    nand.store->Prepare("user/save/cache/C");
    {
        const VirtualDir cache =
            nand.store->Open("user/save/cache/C", nand.vfs->OpenDirectory((nand.root / "user/save/cache/C").string(), VirtualFileOpenMode::ReadWrite));
        // The beginning of a compressed file, as data.
        cache->GetFile("data")->Write(compressed.data(), compressed.size(), 0);
        Check(nand.Commit({cache}), "commit");
        Bytes expected = Pattern(100000, 7);
        std::copy(compressed.begin(), compressed.end(), expected.begin());
        Check(Raw(nand.root / "user/save/cache/C/data") == expected && cache->GetFile("data")->ReadAllBytes() == expected, "cache storage is not compressed");
    }
    {
        const VirtualDir b = nand.Open(SaveB);
        Put(b, "like_ours", compressed);
        Check(nand.Commit({b}), "commit");
        nand.Restart();
        Check(nand.Open(SaveB)->GetFile("like_ours")->ReadAllBytes() == compressed, "a game may write the bytes of a compressed file");
    }
}

void Backups(const fs::path & path)
{
    g_context = "backups";
    Nand nand(path);
    nand.Restart();
    nand.store->Prepare(SaveA);
    Check(nand.store->Backups(SaveA).empty(), "no copy of an empty save");
    MakeBase(nand);
    nand.Open(SaveA)->CreateSubdirectory("empty/dir");
    nand.Commit({nand.Open(SaveA)});
    WriteRaw(nand.root / SaveA / ".nxemu_save_size", Pattern(16, 4));
    std::vector<Contents> versions;
    const auto prepare = [&] {
        nand.Restart();
        nand.store->Prepare(SaveA);
        return nand.store->Backups(SaveA);
    };
    versions.push_back(nand.OnDisk(SaveA));
    Check(prepare().size() == 1 && prepare().size() == 1, "one copy as long as nothing changes");
    for (uint8_t version = 0; version < 11; ++version)
    {
        {
            const VirtualDir a = nand.Open(SaveA);
            Put(a, "slot0.sav", Pattern(100000, static_cast<uint8_t>(100 + version)));
            a->DeleteFile("extra" + std::to_string(version - 1));
            Put(a, "extra" + std::to_string(version), Pattern(5, version));
            Check(nand.Commit({a}), "commit");
        }
        versions.push_back(nand.OnDisk(SaveA));
        prepare();
    }
    std::vector<FileSys::SaveBackup> backups = nand.store->Backups(SaveA);
    Check(backups.size() == FileSys::MaxSaveBackups && backups[0].size != 0, "the last ones are kept");
    Check(nand.store->Backups(SaveB).empty(), "each save has its own");

    {
        const VirtualDir a = nand.Open(SaveA);
        Check(!nand.store->Restore(SaveA, backups[3].name), "not while it is open");
        Put(a, "not_copied", Pattern(500, 1));
        Check(nand.Commit({a}), "commit");
    }
    const Contents replaced = nand.OnDisk(SaveA);
    nand.Restart();
    Check(nand.store->Restore(SaveA, backups[3].name) && nand.OnDisk(SaveA) == versions[versions.size() - 4], "an older version");
    Check(AsGuest(nand.Open(SaveA)).size() == versions[0].size() && nand.JournalFiles() == 0, "as the guest sees it");
    Check(Raw(nand.root / SaveA / ".nxemu_save_size") == Pattern(16, 4), "our own file stays");
    nand.Restart();
    backups = nand.store->Backups(SaveA);
    Check(backups.size() == FileSys::MaxSaveBackups && nand.store->Restore(SaveA, backups[0].name) && nand.OnDisk(SaveA) == replaced,
          "what it replaced can be restored as well");
    fs::remove_all(nand.root / SaveA);
    const std::string oldest = nand.store->Backups(SaveA).back().name;
    Check(nand.store->Restore(SaveA, oldest) && !nand.OnDisk(SaveA).empty(), "a save that was deleted");

    // Stopped anywhere: the old save or the restored one.
    const Contents before = nand.OnDisk(SaveA);
    const fs::path directory = nand.root / "nxemu_save_backups" / SaveA;
    const Bytes good = Raw(directory / nand.store->Backups(SaveA).front().name);
    const Bytes good_before = Raw(directory / oldest);
    // Each restore makes copies, which would take the place of these.
    const auto restore = [&](const Bytes & zip) {
        WriteRaw(directory / "0.zip", zip);
        return nand.store->Restore(SaveA, "0.zip");
    };
    Check(restore(good), "restore");
    const Contents restored = nand.OnDisk(SaveA);
    Check(restore(good_before) && nand.OnDisk(SaveA) == before && before != restored, "and back");
    bool finished = false;
    int stops = 0;
    for (int stop = 0; !finished && stop < 200; ++stop)
    {
        g_steps_left = stop;
        FileSys::save_journal_step = &StopByThrow;
        try
        {
            finished = restore(good);
        }
        catch (const Stopped &)
        {
            ++stops;
        }
        FileSys::save_journal_step = nullptr;
        nand.Restart();
        nand.store->Recover();
        const Contents now = nand.OnDisk(SaveA);
        Check(now == restored || (now == before && !finished), "whole after a stop at " + std::to_string(stop));
        if (now != before)
        {
            Check(restore(good_before) && nand.OnDisk(SaveA) == before, "back again");
        }
    }
    Check(finished && stops > 20, "stops in many places");

    // Zip files that are not whole or name files outside.
    const Contents kept = nand.OnDisk(SaveA);
    std::mt19937 random(11);
    for (int i = 0; i < 60; ++i)
    {
        Bytes bad = good;
        bad.resize(random() % bad.size());
        WriteRaw(directory / "0.zip", bad);
        Check(!nand.store->Restore(SaveA, "0.zip"), "a cut zip file");
    }
    const Contents other = nand.OnDisk(SaveB);
    const std::string from = "extra";
    for (const std::string to : {"../B/", "..\\B\\", "sub\\f"})
    {
        Bytes outside = good;
        for (Bytes::iterator it = outside.begin(); (it = std::search(it, outside.end(), from.begin(), from.end())) != outside.end();)
        {
            it = std::copy(to.begin(), to.end(), it);
        }
        WriteRaw(directory / "0.zip", outside);
        Check(outside != good && !nand.store->Restore(SaveA, "0.zip") && nand.OnDisk(SaveB) == other, "no way out of the save");
        Check(nand.OnDisk(SaveA) == kept && nand.JournalFiles() == 0, "nor into a directory that is not there");
    }
    Check(!nand.store->Restore(SaveA, "missing.zip") && nand.OnDisk(SaveA) == kept && nand.JournalFiles() == 0, "the save stays as it was");

    // A damaged save can be restored.
    WriteRaw(directory / "0.zip", good);
    Bytes damaged = Raw(nand.root / SaveA / "slot0.sav");
    damaged[20] ^= 1;
    WriteRaw(nand.root / SaveA / "slot0.sav", damaged);
    nand.Restart();
    Check(!nand.Open(SaveA), "a damaged save is not opened");
    Check(nand.store->Restore(SaveA, "0.zip") && nand.OnDisk(SaveA) == restored, "but it can be restored");

    const fs::path exported = nand.root / "exported.zip";
    Check(nand.store->Export(SaveA, exported), "export");
    std::map<std::string, uint64_t> sizes;
    FileSys::SaveZipReader(exported).Read([&](const std::string & name, bool, uint64_t size) { sizes[name] = size; }, [](uint64_t, std::span<const uint8_t>) {});
    Check(sizes.size() == restored.size() && sizes.at("slot0.sav") == 100000, "it has the files as the guest wrote them");
    if (const char * const copy = std::getenv("NXEMU_TEST_EXPORT"))
    {
        fs::copy_file(exported, copy, fs::copy_options::overwrite_existing);
        fs::copy_file(nand.root / SaveA / "slot0.sav", std::string(copy) + ".zst", fs::copy_options::overwrite_existing);
    }
}

// Its first bytes, then the CRC-32 of these: the CRC of the whole file is always the same.
Bytes WithOwnCrc(Bytes bytes)
{
    uint32_t crc = UINT32_MAX;
    for (const uint8_t byte : bytes)
    {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit)
        {
            crc = (crc >> 1) ^ (crc % 2 != 0 ? 0xEDB88320 : 0);
        }
    }
    crc = ~crc;
    for (int i = 0; i < 4; ++i)
    {
        bytes.push_back(static_cast<uint8_t>(crc >> (8 * i)));
    }
    return bytes;
}

// Which copies are made, found and kept.
void BackupRules(const fs::path & path)
{
    g_context = "backup rules";
    Nand nand(path);
    const std::string crc_save = "user/save/crc";
    std::vector<Bytes> written;
    for (uint8_t progress = 1; progress <= 3; ++progress)
    {
        written.push_back(WithOwnCrc(Pattern(5000, progress)));
        WriteRaw(nand.root / crc_save / "slot", written.back());
        for (int start = 0; start < 2; ++start)
        {
            nand.Restart();
            nand.store->Prepare(crc_save);
            Check(nand.store->Backups(crc_save).size() == progress, "a file that ends with its own CRC, version " + std::to_string(progress));
        }
    }
    Check(nand.store->Restore(crc_save, nand.store->Backups(crc_save).back().name) && Decoded(nand.root / crc_save / "slot") == written[0] &&
              nand.store->Backups(crc_save).size() == 3,
          "restored, and what it replaced was there already");
    // The same bytes in other places are another save.
    fs::rename(nand.root / crc_save / "slot", nand.root / crc_save / "tols");
    nand.store->Prepare(crc_save);
    Check(nand.store->Backups(crc_save).size() == 4, "a file with a new name");

    // The copies of a game, wherever it saved, without the saves.
    constexpr uint64_t Game = 0x0100ABCD12345000;
    std::array<uint8_t, 16> user;
    for (uint8_t i = 0; i < user.size(); ++i)
    {
        user[i] = static_cast<uint8_t>(0xA0 + i);
    }
    const std::string mine[]{"user/save/account/a0a1a2a3a4a5a6a7a8a9aaabacadaeaf/0100ABCD12345000/0",
                             "user/save/0000000000000000/AFAEADACABAAA9A8A7A6A5A4A3A2A1A0/0100ABCD12345000",
                             "user/save/device/0100ABCD12345000/0",
                             "user/save/0000000000000000/00000000000000000000000000000000/0100ABCD12345000"};
    const std::string others[]{"user/save/0000000000000000/11111111111111111111111111111111/0100ABCD12345000",
                               "user/save/account/11111111111111111111111111111111/0100ABCD12345000/0"};
    const std::string other_game = "user/save/device/0100ABCD99999000/0";
    std::vector<std::string> newest_first;
    fs::file_time_type time = fs::file_time_type::clock::now() - std::chrono::hours(100);
    const auto add = [&](const std::string & save) {
        WriteRaw(nand.root / save / "slot", Pattern(1000, static_cast<uint8_t>(newest_first.size())));
        nand.store->Prepare(save);
        fs::last_write_time(nand.root / "nxemu_save_backups" / save / nand.store->Backups(save).at(0).name, time += std::chrono::hours(1));
        newest_first.insert(newest_first.begin(), save);
    };
    const auto found = [&](const uint8_t * id) {
        std::vector<std::string> saves;
        for (const FileSys::SaveBackup & backup : nand.store->GameBackups(Game, id))
        {
            saves.push_back(backup.save);
        }
        return saves;
    };
    std::for_each(std::begin(mine), std::end(mine), add);
    Check(found(user.data()) == newest_first && found(nullptr) == newest_first, "the copies of a game");
    std::for_each(std::begin(others), std::end(others), add);
    add(other_game);
    newest_first.erase(newest_first.begin());
    fs::remove_all(nand.root / "user");
    Check(found(nullptr) == newest_first, "those of all users, after the saves were deleted");
    Check(found(user.data()) == std::vector<std::string>(newest_first.end() - std::ssize(mine), newest_first.end()), "those of one user");
    for (const std::string & save : mine)
    {
        Check(nand.store->Restore(save, nand.store->Backups(save).at(0).name) && fs::exists(nand.root / save / "slot"), "restored to where it was");
    }

    // Damaged: its files are kept as they are, though they are no copy that can be listed.
    const fs::path slot = nand.root / mine[0] / "slot";
    const fs::path copies = nand.root / "nxemu_save_backups" / mine[0];
    const std::string name = nand.store->Backups(mine[0]).at(0).name;
    Bytes damaged = Raw(slot);
    damaged.back() ^= 1;
    WriteRaw(slot, damaged);
    Check(nand.store->Restore(mine[0], name) && Decoded(slot) == Pattern(1000, 0) && nand.store->Backups(mine[0]).size() == 1, "a damaged save");
    int kept = 0;
    for (const fs::directory_entry & entry : fs::directory_iterator(copies))
    {
        kept += entry.is_directory() && Raw(entry.path() / "slot") == damaged;
    }
    Check(kept == 1, "what was left of it is kept");
#ifdef _WIN32
    // A file that cannot be read now is not a damaged one.
    {
        const std::unique_ptr<std::FILE, int (*)(std::FILE *)> locked(_wfsopen(slot.c_str(), L"rb+", _SH_DENYRW), &std::fclose);
        Check(locked && !nand.store->Restore(mine[0], name), "not without a copy of the save");
    }
#endif
    Check(Decoded(slot) == Pattern(1000, 0) && nand.JournalFiles() == 0, "which stays as it is");
}

// Two processes with the same NAND. In one of them a store holds the lock of the journals.
void TwoProcesses(const fs::path & path)
{
    g_context = "two processes";
    Nand nand(path);
    WriteRaw(nand.root / SaveA / "slot", Pattern(1000, 1));
    const fs::path journals = nand.root / "nxemu_save_journal";
    fs::create_directories(journals);
    nand.Restart();
    std::shared_ptr<void> other = FileSys::LockSaveJournals(journals);
    std::atomic<bool> done = false;
    std::thread prepare([&] {
        nand.store->Prepare(SaveA);
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    Check(!done && Raw(nand.root / SaveA / "slot") == Pattern(1000, 1), "nothing is compressed while the other one may write");
    other.reset();
    prepare.join();
    Check(FileSys::SaveFileReader(nand.root / SaveA / "slot", true).IsCompressed(), "but after it");
}

class Random
{
public:
    Random(const fs::path & path, uint32_t seed) :
        m_nand(path),
        m_random(seed)
    {
    }

    void Run(int rounds)
    {
        m_nand.Restart();
        Reopen();
        for (int round = 0; round < rounds; ++round)
        {
            m_round = round;
            const uint32_t kind = Below(100);
            if (kind < 92)
            {
                Edit(Below(2));
            }
            else if (kind < 95)
            {
                CommitOne();
            }
            else if (kind < 97)
            {
                CheckHost();
            }
            else if (kind < 99)
            {
                StoppedCommit();
            }
            else
            {
                m_dirs[0].reset();
                m_dirs[1].reset();
                m_model[0] = m_committed[0];
                m_model[1] = m_committed[1];
                Reopen();
            }
            if (g_failures > 5)
            {
                return;
            }
        }
    }

private:
    uint32_t Below(uint32_t limit)
    {
        return m_random() % limit;
    }

    void Reopen()
    {
        m_files.clear();
        m_dirs[0] = m_nand.Open(SaveA);
        m_dirs[1] = m_nand.Open(SaveB);
        Compare("reopened");
    }

    void Compare(const std::string & what)
    {
        for (int save = 0; save < 2; ++save)
        {
            Check(AsGuest(m_dirs[save]) == m_model[save], what + " in round " + std::to_string(m_round) + ", save " + std::to_string(save));
        }
    }

    std::string Path()
    {
        static const char * const names[]{"a", "b", "c"};
        // Few paths, for many changes to the same file between two commits.
        std::string path = names[Below(3)];
        for (uint32_t depth = Below(4) == 0 ? 1 + Below(2) : 0; depth != 0; --depth)
        {
            path += std::string("/") + names[Below(3)];
        }
        return path;
    }

    static std::string Parent(const std::string & path)
    {
        const size_t slash = path.rfind('/');
        return slash == std::string::npos ? std::string{} : path.substr(0, slash);
    }

    static bool IsDirectory(const Contents & model, const std::string & path)
    {
        const auto entry = model.find(path);
        return path.empty() || (entry != model.end() && entry->second.is_directory);
    }

    static void EraseBelow(Contents & model, const std::string & path)
    {
        std::erase_if(model, [&](const auto & entry) { return entry.first == path || entry.first.starts_with(path + "/"); });
    }

    void Edit(uint32_t save)
    {
        const VirtualDir & dir = m_dirs[save];
        Contents & model = m_model[save];
        const std::string path = Path();
        const std::string parent = Parent(path);
        const std::string name = path.substr(parent.empty() ? 0 : parent.size() + 1);
        const auto entry = model.find(path);
        const bool is_file = entry != model.end() && !entry->second.is_directory;
        const VirtualDir parent_dir = parent.empty() ? dir : dir->GetDirectoryRelative(parent);
        Check((parent_dir != nullptr) == IsDirectory(model, parent), "parent of " + path);
        if (!parent_dir)
        {
            Check(!dir->GetFileRelative(path), "file without its directory " + path);
            const VirtualDir made = dir->CreateSubdirectory(parent);
            bool possible = true;
            for (std::string part = parent; !part.empty(); part = Parent(part))
            {
                possible = possible && (!model.contains(part) || model[part].is_directory);
            }
            Check((made != nullptr) == possible, "make " + parent);
            for (std::string part = parent; possible && !part.empty(); part = Parent(part))
            {
                model[part] = {true, {}};
            }
            // The part above the file that is in the way was made.
            if (!possible)
            {
                Contents seen = AsGuest(dir);
                for (const auto & [key, value] : seen)
                {
                    if (value.is_directory)
                    {
                        model.try_emplace(key, value);
                    }
                }
            }
            return;
        }
        switch (Below(9))
        {
        case 0:
        case 1:
        {
            const VirtualFile file = parent_dir->CreateFile(name);
            Check((file != nullptr) == (entry == model.end() || is_file), "create " + path);
            if (file)
            {
                model[path] = {};
                m_files.push_back(file);
            }
            break;
        }
        case 2:
        case 3:
        case 4:
        {
            const VirtualFile file = parent_dir->GetFile(name);
            Check((file != nullptr) == is_file, "open " + path);
            if (!file)
            {
                break;
            }
            const uint64_t offset = Offset();
            const Bytes bytes = Pattern(1 + Below(Below(4) == 0 ? 60000 : 500), static_cast<uint8_t>(m_random()));
            Check(file->Write(bytes.data(), bytes.size(), offset) == bytes.size(), "write " + path);
            Bytes & expected = model[path].bytes;
            expected.resize(std::max<size_t>(expected.size(), offset + bytes.size()));
            std::copy(bytes.begin(), bytes.end(), expected.begin() + static_cast<std::ptrdiff_t>(offset));
            Bytes part(Below(40000));
            const uint64_t from = Offset();
            const size_t count = file->Read(part.data(), part.size(), from);
            const size_t available = from < expected.size() ? std::min<size_t>(part.size(), expected.size() - from) : 0;
            Check(count == available && std::equal(part.begin(), part.begin() + static_cast<std::ptrdiff_t>(count),
                                                   expected.begin() + static_cast<std::ptrdiff_t>(std::min<size_t>(from, expected.size()))),
                  "read a part of " + path);
            break;
        }
        case 5:
            if (is_file)
            {
                const uint64_t size = Offset();
                Check(parent_dir->GetFile(name)->Resize(size), "resize " + path);
                model[path].bytes.resize(size);
            }
            break;
        case 6:
            Check(parent_dir->DeleteFile(name) == is_file, "delete " + path);
            if (is_file)
            {
                model.erase(path);
            }
            break;
        case 7:
        {
            const bool is_directory = entry != model.end() && !is_file;
            Check(parent_dir->DeleteSubdirectoryRecursive(name) == is_directory, "delete directory " + path);
            if (is_directory)
            {
                EraseBelow(model, path);
            }
            break;
        }
        case 8:
        {
            const std::string new_name(1, static_cast<char>('a' + Below(3)));
            const std::string target = parent.empty() ? new_name : parent + "/" + new_name;
            if (entry == model.end())
            {
                break;
            }
            const bool possible = target == path || !model.contains(target);
            const bool renamed = is_file ? parent_dir->GetFile(name)->Rename(new_name) : parent_dir->GetSubdirectory(name)->Rename(new_name);
            Check(renamed == possible, "rename " + path + " to " + target);
            if (possible && target != path)
            {
                Contents moved;
                for (const auto & [key, value] : model)
                {
                    if (key == path || key.starts_with(path + "/"))
                    {
                        moved[target + key.substr(path.size())] = value;
                    }
                }
                EraseBelow(model, path);
                model.merge(moved);
            }
            break;
        }
        }
        if (m_files.size() > 20)
        {
            m_files.erase(m_files.begin());
        }
    }

    uint64_t Offset()
    {
        // Close to the edges of the blocks as often as not.
        return Below(2) == 0 ? Below(70000) : Below(5) * 0x4000 + (Below(2) == 0 ? 0 : Below(5));
    }

    void CommitOne()
    {
        const uint32_t which = Below(3);
        if (which == 2)
        {
            Check(FileSys::CommitSaves({{m_dirs[0], m_dirs[1], m_dirs[0]}}), "commit of both");
            m_committed[0] = m_model[0];
            m_committed[1] = m_model[1];
        }
        else
        {
            Check(FileSys::CommitSaves({{m_dirs[which]}}), "commit");
            m_committed[which] = m_model[which];
        }
        Compare("after a commit");
        if (Below(2) == 0)
        {
            CheckHost();
        }
    }

    void CheckHost()
    {
        m_nand.store->ApplyCommits();
        Compare("with its host files");
        Check(m_nand.OnDisk(SaveA) == m_committed[0] && m_nand.OnDisk(SaveB) == m_committed[1], "host files in round " + std::to_string(m_round));
    }

    void StoppedCommit()
    {
        FileSys::save_journal_step = &StopByThrow;
        g_steps_left = static_cast<int>(Below(40));
        bool stopped = false;
        try
        {
            FileSys::CommitSaves({{m_dirs[0], m_dirs[1]}});
            m_nand.store->ApplyCommits();
        }
        catch (const Stopped &)
        {
            stopped = true;
        }
        m_files.clear();
        m_dirs[0].reset();
        m_dirs[1].reset();
        for (int again = 0; again < 2; ++again)
        {
            g_steps_left = static_cast<int>(Below(30));
            m_nand.Restart();
            try
            {
                m_nand.store->Recover();
            }
            catch (const Stopped &)
            {
            }
        }
        FileSys::save_journal_step = nullptr;
        g_steps_left = -1;
        m_nand.Restart();
        m_nand.store->Recover();
        const Contents a = m_nand.OnDisk(SaveA);
        const Contents b = m_nand.OnDisk(SaveB);
        const bool is_new = a == m_model[0] && b == m_model[1];
        Check(is_new || (stopped && a == m_committed[0] && b == m_committed[1]), "saves after a stop in round " + std::to_string(m_round));
        if (is_new)
        {
            m_committed[0] = m_model[0];
            m_committed[1] = m_model[1];
        }
        else
        {
            m_model[0] = m_committed[0];
            m_model[1] = m_committed[1];
        }
        Reopen();
    }

    Nand m_nand;
    std::mt19937 m_random;
    int m_round = 0;
    VirtualDir m_dirs[2];
    Contents m_model[2];
    Contents m_committed[2];
    // Handles that stay open over commits, renames and deletes, like those of a game.
    std::vector<VirtualFile> m_files;
};

void Bench(const fs::path & path)
{
    Nand nand(path);
    nand.Restart();
    const VirtualDir a = nand.Open(SaveA);
    const auto measure = [&](const char * name, int files, size_t size, size_t written) {
        for (int file = 0; file < files; ++file)
        {
            Put(a, "f" + std::to_string(file), Pattern(size, 1));
        }
        nand.Commit({a});
        std::vector<double> times;
        std::vector<double> host_times;
        for (int run = 0; run < 40; ++run)
        {
            const Bytes bytes = Pattern(written, static_cast<uint8_t>(run));
            for (int file = 0; file < files; ++file)
            {
                a->GetFile("f" + std::to_string(file))->Write(bytes.data(), bytes.size(), 0);
            }
            const auto start = std::chrono::steady_clock::now();
            FileSys::CommitSaves({{a}});
            times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            nand.store->ApplyCommits();
            host_times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
        std::sort(times.begin(), times.end());
        std::sort(host_times.begin(), host_times.end());
        std::printf("%-34s commit: median %6.2f ms, 95 %% %6.2f ms   host files: median %6.2f ms\n", name, times[times.size() / 2],
                    times[times.size() * 95 / 100], host_times[host_times.size() / 2]);
    };
    measure("no change", 0, 0, 0);
    measure("1 file, 4 KiB changed of 4 MiB", 1, 4 << 20, 4096);
    measure("1 file, 4 MiB changed", 1, 4 << 20, 4 << 20);
    measure("10 files, 64 KiB each", 10, 65536, 65536);
    measure("100 files, 4 KiB each", 100, 4096, 4096);
}

} // namespace

int main(int argc, char ** argv)
{
    if (argc == 4 && std::strcmp(argv[1], "child") == 0)
    {
        return Child(argv[2], std::atoi(argv[3]));
    }
    if (argc == 4 && std::strcmp(argv[1], "numbered") == 0)
    {
        return NumberedChild(argv[2], std::atoi(argv[3]));
    }
    const fs::path path = fs::temp_directory_path() / ("nxemu_save_test_" + std::to_string(std::random_device{}()));
    if (argc == 2 && std::strcmp(argv[1], "bench") == 0)
    {
        Bench(path);
    }
    else if (argc == 4 && std::strcmp(argv[1], "random") == 0)
    {
        g_context = std::string("random, seed ") + argv[2];
        Random(path / "random", static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 0))).Run(std::atoi(argv[3]));
    }
    else
    {
        const uint32_t seed = argc > 1 ? static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 0)) : 1;
        GuestView(path / "view");
        ChangedBeforeApplied(path / "changed");
        Background(path / "thread");
        DroppedWithoutCommit(path / "dropped");
        ChangesInAState(path / "changes");
        DirectoriesInAState(path / "directories");
        EmptyNamesInAState(path / "empty_names");
        HostNames(path / "names");
        RootStays(path / "root");
        EveryStop(path / "stops");
        EndedProcess(fs::absolute(argv[0]).string(), path / "process");
        EndedWithThread(fs::absolute(argv[0]).string(), path / "process_thread");
        HostFileBusy(path / "busy");
        DamagedJournals(path / "damaged");
        CompressedFiles(path / "compressed");
        Existing(path / "existing");
        Backups(path / "backups");
        BackupRules(path / "rules");
        TwoProcesses(path / "two");
        g_context = "random, seed " + std::to_string(seed);
        Random(path / "random", seed).Run(3000);
    }
    std::error_code ignored;
    fs::remove_all(path, ignored);
    std::printf(g_failures == 0 ? "save transactions: OK\n" : "save transactions: %d failures\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
