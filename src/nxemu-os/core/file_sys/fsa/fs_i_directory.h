// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>

#include "core/file_sys/errors.h"
#include "core/file_sys/fs_directory.h"
#include "core/file_sys/fs_file.h"
#include "core/file_sys/fs_filesystem.h"
#include "core/hle/result.h"
#include "common/state_archive.h"
#include <nxemu-module-spec/system_loader.h>
#include <cstdint>
#include <yuzu_common/fs/filesystem_interfaces.h>

namespace FileSys::Fsa
{

class IDirectory
{
public:
    explicit IDirectory(IVirtualDirectoryPtr && backend_, OpenDirectoryMode mode) :
        backend(std::move(backend_))
    {
        // TODO(DarkLordZach): Verify that this is the correct behavior.
        // Build entry index now to save time later.
        if (True(mode & OpenDirectoryMode::Directory))
        {
            IVirtualDirectoryListPtr subdirectories(backend->GetSubdirectories());
            BuildEntryIndex(subdirectories);
        }
        if (True(mode & OpenDirectoryMode::File))
        {
            IVirtualFileListPtr files(backend->GetFiles());
            BuildEntryIndex(files);
        }
    }
    virtual ~IDirectory()
    {
    }

    Result Read(int64_t * out_count, DirectoryEntry * out_entries, int64_t max_entries)
    {
        R_UNLESS(out_count != nullptr, ResultNullptrArgument);
        if (max_entries == 0)
        {
            *out_count = 0;
            R_SUCCEED();
        }
        R_UNLESS(out_entries != nullptr, ResultNullptrArgument);
        R_UNLESS(max_entries > 0, ResultInvalidArgument);
        R_RETURN(this->DoRead(out_count, out_entries, max_entries));
    }

    Result GetEntryCount(int64_t * out)
    {
        R_UNLESS(out != nullptr, ResultNullptrArgument);
        R_RETURN(this->DoGetEntryCount(out));
    }

    void Serialize(Common::StateArchive & ar)
    {
        ar(next_entry_index);
        next_entry_index = std::min<uint64_t>(next_entry_index, entries.size());
    }

private:
    Result DoRead(int64_t * out_count, DirectoryEntry * out_entries, int64_t max_entries)
    {
        const uint64_t actual_entries = std::min(static_cast<uint64_t>(max_entries), entries.size() - next_entry_index);
        const uint8_t * begin = reinterpret_cast<uint8_t *>(entries.data() + next_entry_index);
        const uint8_t * end = reinterpret_cast<uint8_t *>(entries.data() + next_entry_index + actual_entries);
        const auto range_size = static_cast<std::size_t>(std::distance(begin, end));

        next_entry_index += actual_entries;
        *out_count = actual_entries;

        std::memcpy(out_entries, begin, range_size);

        R_SUCCEED();
    }

    Result DoGetEntryCount(int64_t * out)
    {
        *out = entries.size() - next_entry_index;
        R_SUCCEED();
    }

    void BuildEntryIndex(IVirtualDirectoryListPtr & new_data)
    {
        uint32_t new_data_size = new_data->GetSize();
        if (new_data_size == 0)
        {
            return;
        }
        entries.reserve(entries.size() + new_data_size);

        for (uint32_t i = 0; i < new_data_size; i++)
        {
            IVirtualDirectoryPtr new_entry(new_data->GetItem(i));
            entries.emplace_back(new_entry->GetName(), static_cast<int8_t>(DirectoryEntryType::Directory), 0);
        }
    }

    void BuildEntryIndex(IVirtualFileListPtr & new_data)
    {
        uint32_t new_data_size = new_data->GetSize();
        if (new_data_size == 0)
        {
            return;
        }
        entries.reserve(entries.size() + new_data_size);

        for (uint32_t i = 0; i < new_data_size; i++)
        {
            IVirtualFilePtr new_entry(new_data->GetItem(i));
            entries.emplace_back(new_entry->GetName(), static_cast<int8_t>(DirectoryEntryType::File), new_entry->GetSize());
        }
    }

    IVirtualDirectoryPtr backend;
    std::vector<DirectoryEntry> entries;
    uint64_t next_entry_index = 0;
};

} // namespace FileSys::Fsa
