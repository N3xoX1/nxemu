// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "yuzu_common/fs/file.h"

namespace FileSys
{

// Copies of a save: zip files with the files as the guest wrote them, for other emulators and older
// versions, too. All of these throw if they fail.

struct SaveBackup
{
    // Of the file, which is the time of the copy.
    std::string name;
    uint64_t size;
    std::filesystem::file_time_type time;
    // The path of the save it is of, for the lists of SaveStore.
    std::string save{};
};

// Of each save. The oldest makes room for a new one.
constexpr size_t MaxSaveBackups = 10;

void WriteSaveZip(const std::filesystem::path & save, const std::filesystem::path & zip);

// Adds a copy to `directory`, unless the save has no file or is the same as in the last one.
void BackUpSave(const std::filesystem::path & save, const std::filesystem::path & directory);

// Copies the files as they are, for a save that BackUpSave cannot read. Not in the list of copies.
void SetAsideSave(const std::filesystem::path & save, const std::filesystem::path & directory);

// Newest first.
std::vector<SaveBackup> ListSaveBackups(const std::filesystem::path & directory);

// Compresses the files that are not yet, one by one. Stopped anywhere, each is whole, in one form or the other.
void CompressSave(const std::filesystem::path & save);

class SaveZipReader
{
public:
    explicit SaveZipReader(const std::filesystem::path & zip);
    ~SaveZipReader();

    SaveZipReader(const SaveZipReader &) = delete;
    SaveZipReader & operator=(const SaveZipReader &) = delete;

    struct Entry
    {
        std::string path;
        bool is_directory = false;
        uint64_t size = 0;
        bool operator==(const Entry &) const = default;
    };
    std::vector<Entry> Entries();
    std::string Comment();

    // on_entry with the path below the save, then on_data for each part of a file.
    void Read(const std::function<void(const std::string & path, bool is_directory, uint64_t size)> & on_entry,
              const std::function<void(uint64_t offset, std::span<const uint8_t> data)> & on_data);

private:
    Entry Current();
    template <typename Visitor>
    void Visit(const Visitor & visitor);

    Common::FS::IOFile m_file;
    void * m_zip = nullptr;
};

} // namespace FileSys
