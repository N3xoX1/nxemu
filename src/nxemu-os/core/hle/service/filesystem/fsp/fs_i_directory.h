// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/file_sys/fsa/fs_i_directory.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/service.h"
#include <nxemu-module-spec/system_loader.h>

namespace SaveState {
class Archive;
}

namespace FileSys
{
struct DirectoryEntry;
}

namespace Service::FileSystem
{

class IDirectory final : public ServiceFramework<IDirectory>
{
public:
    explicit IDirectory(Core::System & system_, IVirtualDirectoryPtr && directory_, FileSys::OpenDirectoryMode mode);

    void Serialize(SaveState::Archive& ar);

private:
    std::unique_ptr<FileSys::Fsa::IDirectory> backend;

    Result Read(Out<int64_t> out_count, const OutArray<FileSys::DirectoryEntry, BufferAttr_HipcMapAlias> out_entries);
    Result GetEntryCount(Out<int64_t> out_count);
};

} // namespace Service::FileSystem
