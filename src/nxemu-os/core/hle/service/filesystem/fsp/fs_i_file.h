// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include "core/file_sys/fsa/fs_i_file.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/service.h"

namespace SaveState {
class Archive;
}

class IVirtualFilePtr;

namespace Service::FileSystem {

// Counts guest changes to files and directories, so shutdown can wait for a save to settle.
inline std::atomic<uint64_t> g_file_system_write_count{0};

inline void NoteFileSystemWrite() {
    g_file_system_write_count.fetch_add(1, std::memory_order_relaxed);
}

inline uint64_t GetFileSystemWriteCount() {
    return g_file_system_write_count.load(std::memory_order_relaxed);
}

class IFile final : public ServiceFramework<IFile>
{
public:
    explicit IFile(Core::System & system_, IVirtualFilePtr && file_);

    // It has nothing that changes after it is made.
    void Serialize(SaveState::Archive&) {}

private:
    std::unique_ptr<FileSys::Fsa::IFile> backend;
    void ReadWithTiming(HLERequestContext& ctx);

    Result Read(FileSys::ReadOption option, Out<int64_t> out_size, int64_t offset, const OutBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> out_buffer, int64_t size);
    Result Write(const InBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> buffer, FileSys::WriteOption option, int64_t offset, int64_t size);
    Result Flush();
    Result SetSize(int64_t size);
    Result GetSize(Out<int64_t> out_size);
};

} // namespace Service::FileSystem
