// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>

namespace FileSys
{

// A commit of save data, written whole to one file before any save is touched. Once that file has its
// final name the commit is done: what is left is to apply it, now or at the next start. Applying it
// again, or after a part of it, gives the same files.
//
// Paths are UTF-8 with '/', relative to the directory given to the constructor.
class SaveJournalWriter
{
public:
    explicit SaveJournalWriter(const std::filesystem::path & directory);
    ~SaveJournalWriter();

    SaveJournalWriter(const SaveJournalWriter &) = delete;
    SaveJournalWriter & operator=(const SaveJournalWriter &) = delete;

    // The changes that follow are to this save, up to the next AddSave.
    void AddSave(std::string_view save);
    // These two do nothing if the path is now of the other kind, or gone.
    void EraseFile(std::string_view path);
    void EraseDirectory(std::string_view path);
    void MakeDirectory(std::string_view path);
    // Keeps the first `keep` bytes of the file if there is one, then sets its size. New bytes are zero.
    void WriteFile(std::string_view path, uint64_t keep, uint64_t size);
    // Part of the file of the last WriteFile.
    void WriteData(uint64_t offset, std::span<const uint8_t> data);

    // The commit is done when this returns, and stays if NXEmu stops. A power cut before the journal is
    // applied can take it back, as a whole.
    void Finish();

private:
    void Record(uint32_t kind, std::string_view path, uint64_t first, uint64_t second);
    void Append(const void * data, size_t size);

    std::filesystem::path m_target;
    std::filesystem::path m_staging;
    std::FILE * m_file = nullptr;
    uint64_t m_hash = 0;
};

struct SaveReplayResult
{
    // Saves with a journal that could not be applied: their files may hold a part of it, and must not be
    // read until it is.
    std::set<std::string, std::less<>> blocked;
    // One was damaged. It was put aside, with those after it.
    bool damaged = false;
};

// Puts `staging` in the place of `target`, a file of `save`. The files of the save are not to be open
// meanwhile: Windows would refuse it.
using ReplaceSaveFile = std::function<void(const std::string & save, const std::filesystem::path & staging, const std::filesystem::path & target)>;

// Applies the journals of `directory`, oldest first, and removes them. Throws if one cannot be read:
// then any save may wait for it.
SaveReplayResult ReplaySaveJournals(const std::filesystem::path & directory, const std::filesystem::path & root, const ReplaceSaveFile & replace);

// Keeps other processes away from the journals of `directory` for as long as it is held. Removes what
// a writer that was stopped before Finish left.
std::shared_ptr<void> LockSaveJournals(const std::filesystem::path & directory);

// Whether ReplaySaveJournals has something to do.
bool HasSaveJournals(const std::filesystem::path & directory);

// Tests: called before each change to a host file, to stop there.
inline void (*save_journal_step)() = nullptr;

} // namespace FileSys
