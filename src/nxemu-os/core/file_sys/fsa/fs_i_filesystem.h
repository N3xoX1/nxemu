// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <vector>

#include "core/file_sys/errors.h"
#include "core/file_sys/fs_filesystem.h"
#include "core/file_sys/fs_path.h"
#include "core/hle/result.h"
#include "core/hle/service/filesystem/filesystem.h"
#include <nxemu-module-spec/system_loader.h>
#include <yuzu_common/fs/filesystem_interfaces.h>

namespace FileSys::Fsa {

class IFile;
class IDirectory;

enum class QueryId : uint32_t {
    SetConcatenationFileAttribute = 0,
    UpdateMac = 1,
    IsSignedSystemPartitionOnSdCardValid = 2,
    QueryUnpreparedFileInformation = 3,
};

class IFileSystem 
{
public:
    explicit IFileSystem(IVirtualDirectoryPtr && backend_) : 
        backend{std::move(backend_)} 
    {
    }
    
    virtual ~IFileSystem()
    {
    }

    Result CreateFile(const Path & path, int64_t size, CreateOption option)
    {
        R_UNLESS(size >= 0, ResultOutOfRange);
        R_RETURN(this->DoCreateFile(path, size, static_cast<int>(option)));
    }

    Result CreateFile(const Path & path, int64_t size)
    {
        R_RETURN(this->CreateFile(path, size, CreateOption::None));
    }

    Result DeleteFile(const Path & path)
    {
        R_RETURN(this->DoDeleteFile(path));
    }

    Result CreateDirectory(const Path & path)
    {
        R_RETURN(this->DoCreateDirectory(path));
    }

    Result DeleteDirectory(const Path & path)
    {
        R_RETURN(this->DoDeleteDirectory(path));
    }

    Result DeleteDirectoryRecursively(const Path & path)
    {
        R_RETURN(this->DoDeleteDirectoryRecursively(path));
    }

    Result RenameFile(const Path & old_path, const Path & new_path)
    {
        R_RETURN(this->DoRenameFile(old_path, new_path));
    }

    Result RenameDirectory(const Path & old_path, const Path & new_path)
    {
        R_RETURN(this->DoRenameDirectory(old_path, new_path));
    }

    Result GetEntryType(DirectoryEntryType * out, const Path & path)
    {
        R_RETURN(this->DoGetEntryType(out, path));
    }

    Result OpenFile(IVirtualFile ** out_file, const Path & path, VirtualFileOpenMode mode)
    {
        R_UNLESS(out_file != nullptr, ResultNullptrArgument);
        R_UNLESS(((uint32_t)mode & (uint32_t)VirtualFileOpenMode::ReadWrite) != 0, ResultInvalidOpenMode);
        R_UNLESS(((uint32_t)mode & ~(uint32_t)VirtualFileOpenMode::All) == 0, ResultInvalidOpenMode);
        R_RETURN(this->DoOpenFile(out_file, path, mode));
    }

    Result OpenDirectory(IVirtualDirectory ** out_dir, const Path & path, OpenDirectoryMode mode)
    {
        R_UNLESS(out_dir != nullptr, ResultNullptrArgument);
        R_UNLESS(static_cast<uint64_t>(mode & OpenDirectoryMode::All) != 0, ResultInvalidOpenMode);
        R_UNLESS(static_cast<uint64_t>(mode & ~(OpenDirectoryMode::All | OpenDirectoryMode::NotRequireFileSize)) == 0, ResultInvalidOpenMode);
        R_RETURN(this->DoOpenDirectory(out_dir, path, mode));
    }

    Result Commit()
    {
        R_RETURN(this->DoCommit({}));
    }

    // The changes of all of them, or of none.
    Result CommitWith(std::span<IFileSystem * const> others)
    {
        std::vector<IVirtualDirectory *> directories;
        for (const IFileSystem * const other : others)
        {
            directories.push_back(other->backend.Backing());
        }
        R_RETURN(this->DoCommit(directories));
    }

    Result GetFreeSpaceSize(int64_t * out, const Path & path)
    {
        UNIMPLEMENTED();
        R_SUCCEED();
    }

    Result GetTotalSpaceSize(int64_t * out, const Path & path)
    {
        UNIMPLEMENTED();
        R_SUCCEED();
    }

    Result CleanDirectoryRecursively(const Path & path)
    {
        R_RETURN(this->DoCleanDirectoryRecursively(path));
    }

    Result GetFileTimeStampRaw(VirtualFileTimeStampRaw* out, const Path& path)
    {
        R_UNLESS(out != nullptr, ResultNullptrArgument);
        R_RETURN(this->DoGetFileTimeStampRaw(out, path));
    }

    Result QueryEntry(char * dst, size_t dst_size, const char * src, size_t src_size, QueryId query, const Path & path)
    {
        R_RETURN(this->DoQueryEntry(dst, dst_size, src, src_size, query, path));
    }

    // These aren't accessible as commands
    Result CommitProvisionally(int64_t counter)
    {
        UNIMPLEMENTED();
        R_SUCCEED();
    }

    Result Rollback()
    {
        UNIMPLEMENTED();
        R_SUCCEED();
    }

    Result Flush()
    {
        UNIMPLEMENTED();
        R_SUCCEED();
    }

private:
    Result DoCreateFile(const Path & path, int64_t size, int flags)
    {
        R_RETURN(backend.CreateFile(path.GetString(), size));
    }

    Result DoDeleteFile(const Path& path)
    {
        R_RETURN(backend.DeleteFile(path.GetString()));
    }

    Result DoCreateDirectory(const Path & path)
    {
        R_RETURN(backend.CreateDirectory(path.GetString()));
    }

    Result DoDeleteDirectory(const Path & path)
    {
        R_RETURN(backend.DeleteDirectory(path.GetString()));
    }

    Result DoDeleteDirectoryRecursively(const Path & path)
    {
        R_RETURN(backend.DeleteDirectoryRecursively(path.GetString()));
    }

    Result DoRenameFile(const Path& old_path, const Path & new_path)
    {
        R_RETURN(backend.RenameFile(old_path.GetString(), new_path.GetString()));
    }

    Result DoRenameDirectory(const Path& old_path, const Path & new_path)
    {
        R_RETURN(backend.RenameDirectory(old_path.GetString(), new_path.GetString()));
    }

    Result DoGetEntryType(DirectoryEntryType* out, const Path & path)
    {
        R_RETURN(backend.GetEntryType(out, path.GetString()));
    }

    Result DoOpenFile(IVirtualFile ** out_file, const Path & path, VirtualFileOpenMode mode)
    {
        R_RETURN(backend.OpenFile(out_file, path.GetString(), mode));
    }

    Result DoOpenDirectory(IVirtualDirectory ** out_directory, const Path & path, OpenDirectoryMode mode)
    {
        R_RETURN(backend.OpenDirectory(out_directory, path.GetString()));
    }

    Result DoCommit(std::span<IVirtualDirectory * const> others)
    {
        R_RETURN(backend.Commit(others));
    }

    Result DoGetFreeSpaceSize(int64_t * out, const Path & path)
    {
        UNIMPLEMENTED();
        R_SUCCEED();
    }

    Result DoGetTotalSpaceSize(int64_t * out, const Path & path)
    {
        UNIMPLEMENTED();
        R_SUCCEED();
    }

    Result DoCleanDirectoryRecursively(const Path & path)
    {
        R_RETURN(backend.CleanDirectoryRecursively(path.GetString()));
    }

    Result DoGetFileTimeStampRaw(VirtualFileTimeStampRaw* out, const Path& path)
    {
        R_RETURN(backend.GetFileTimeStampRaw(out, path.GetString()));
    }

    Result DoQueryEntry(char * dst, size_t dst_size, const char * src, size_t src_size, QueryId query, const Path & path)
    {
        UNIMPLEMENTED();
        R_SUCCEED();
    }

    Service::FileSystem::VfsDirectoryServiceWrapper backend;
};

} // namespace FileSys::Fsa
