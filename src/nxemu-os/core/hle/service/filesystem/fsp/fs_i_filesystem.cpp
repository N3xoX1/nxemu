// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/file_sys/errors.h"
#include "yuzu_common/string_util.h"
#include "yuzu_common/logging/log.h"
#include "core/file_sys/fssrv/fssrv_sf_path.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_directory.h"
#include "core/hle/service/filesystem/fsp/fs_i_file.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"

namespace Service::FileSystem {

IFileSystem::IFileSystem(Core::System & system_, IVirtualDirectoryPtr && dir_, SizeGetter size_getter_) : 
    ServiceFramework{system_, "IFileSystem"},
    backend{std::make_unique<FileSys::Fsa::IFileSystem>(std::move(dir_))},
    size_getter{std::move(size_getter_)} 
{
    static const FunctionInfo functions[] = {
        {0, D<&IFileSystem::CreateFile>, "CreateFile"},
        {1, D<&IFileSystem::DeleteFile>, "DeleteFile"},
        {2, D<&IFileSystem::CreateDirectory>, "CreateDirectory"},
        {3, D<&IFileSystem::DeleteDirectory>, "DeleteDirectory"},
        {4, D<&IFileSystem::DeleteDirectoryRecursively>, "DeleteDirectoryRecursively"},
        {5, D<&IFileSystem::RenameFile>, "RenameFile"},
        {6, D<&IFileSystem::RenameDirectory>, "RenameDirectory"},
        {7, D<&IFileSystem::GetEntryType>, "GetEntryType"},
        {8, D<&IFileSystem::OpenFile>, "OpenFile"},
        {9, D<&IFileSystem::OpenDirectory>, "OpenDirectory"},
        {10, D<&IFileSystem::Commit>, "Commit"},
        {11, D<&IFileSystem::GetFreeSpaceSize>, "GetFreeSpaceSize"},
        {12, D<&IFileSystem::GetTotalSpaceSize>, "GetTotalSpaceSize"},
        {13, D<&IFileSystem::CleanDirectoryRecursively>, "CleanDirectoryRecursively"},
        {14, D<&IFileSystem::GetFileTimeStampRaw>, "GetFileTimeStampRaw"},
        {15, nullptr, "QueryEntry"},
        {16, D<&IFileSystem::GetFileSystemAttribute>, "GetFileSystemAttribute"},
    };
    RegisterHandlers(functions);
}

Result IFileSystem::CreateFile(const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path, int32_t option, int64_t size)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. file={}, option=0x{:X}, size=0x{:08X}", path->str, option, size);
    NoteFileSystemWrite();

    R_RETURN(backend->CreateFile(FileSys::Path(path->str), size));
}

Result IFileSystem::DeleteFile(const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. file={}", path->str);
    NoteFileSystemWrite();

    R_RETURN(backend->DeleteFile(FileSys::Path(path->str)));
}

Result IFileSystem::CreateDirectory(const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. directory={}", path->str);
    NoteFileSystemWrite();

    R_RETURN(backend->CreateDirectory(FileSys::Path(path->str)));
}

Result IFileSystem::DeleteDirectory(const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. directory={}", path->str);
    NoteFileSystemWrite();

    R_RETURN(backend->DeleteDirectory(FileSys::Path(path->str)));
}

Result IFileSystem::DeleteDirectoryRecursively(const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. directory={}", path->str);
    NoteFileSystemWrite();

    R_RETURN(backend->DeleteDirectoryRecursively(FileSys::Path(path->str)));
}

Result IFileSystem::CleanDirectoryRecursively(const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. Directory: {}", path->str);
    NoteFileSystemWrite();

    R_RETURN(backend->CleanDirectoryRecursively(FileSys::Path(path->str)));
}

Result IFileSystem::RenameFile(const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> old_path, const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> new_path)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*old_path), FileSys::ResultTooLongPath);
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*new_path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. file '{}' to file '{}'", old_path->str, new_path->str);
    NoteFileSystemWrite();

    R_RETURN(backend->RenameFile(FileSys::Path(old_path->str), FileSys::Path(new_path->str)));
}

Result IFileSystem::RenameDirectory(const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> old_path, const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> new_path)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*old_path), FileSys::ResultTooLongPath);
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*new_path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. directory '{}' to directory '{}'", old_path->str, new_path->str);
    NoteFileSystemWrite();

    R_RETURN(backend->RenameDirectory(FileSys::Path(old_path->str), FileSys::Path(new_path->str)));
}

Result IFileSystem::OpenFile(OutInterface<IFile> out_interface, const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path, uint32_t mode)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. file={}, mode={}", path->str, mode);

    IVirtualFilePtr vfs_file;
    R_TRY(backend->OpenFile(vfs_file.GetAddressForSet(), FileSys::Path(path->str).GetString(), static_cast<VirtualFileOpenMode>(mode)));

    *out_interface = std::make_shared<IFile>(system, std::move(vfs_file));
    R_SUCCEED();
}

Result IFileSystem::OpenDirectory(OutInterface<IDirectory> out_interface, const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path, uint32_t mode)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. directory={}, mode={}", path->str, mode);

    IVirtualDirectoryPtr vfs_dir;
    R_TRY(backend->OpenDirectory(vfs_dir.GetAddressForSet(), FileSys::Path(path->str), static_cast<FileSys::OpenDirectoryMode>(mode)));

    *out_interface = std::make_shared<IDirectory>(system, std::move(vfs_dir), static_cast<FileSys::OpenDirectoryMode>(mode));
    R_SUCCEED();
}

Result IFileSystem::GetEntryType(Out<uint32_t> out_type, const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. file={}", path->str);

    FileSys::DirectoryEntryType vfs_entry_type{};
    R_TRY(backend->GetEntryType(&vfs_entry_type, FileSys::Path(path->str)));

    *out_type = static_cast<uint32_t>(vfs_entry_type);
    R_SUCCEED();
}

Result IFileSystem::Commit()
{
    LOG_DEBUG(Service_FS, "called");
    NoteFileSystemWrite();

    R_RETURN(backend->Commit());
}

Result IFileSystem::CommitWith(std::span<const std::shared_ptr<IFileSystem>> others)
{
    NoteFileSystemWrite();

    std::vector<FileSys::Fsa::IFileSystem *> backends;
    for (const std::shared_ptr<IFileSystem> & other : others)
    {
        backends.push_back(other->backend.get());
    }
    R_RETURN(backend->CommitWith(backends));
}

Result IFileSystem::GetFreeSpaceSize(Out<int64_t> out_size, const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called");

    *out_size = static_cast<int64_t>(size_getter.get_free_size());
    R_SUCCEED();
}

Result IFileSystem::GetTotalSpaceSize(Out<int64_t> out_size, const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called");

    *out_size = static_cast<int64_t>(size_getter.get_total_size());
    R_SUCCEED();
}

Result IFileSystem::GetFileTimeStampRaw(Out<VirtualFileTimeStampRaw> out_timestamp, const InLargeData<FileSys::Sf::Path, BufferAttr_HipcPointer> path)
{
    R_UNLESS(FileSys::Sf::Path::IsTerminated(*path), FileSys::ResultTooLongPath);
    LOG_DEBUG(Service_FS, "called. file={}", path->str);

    R_RETURN(backend->GetFileTimeStampRaw(out_timestamp.Get(), FileSys::Path(path->str)));
}

Result IFileSystem::GetFileSystemAttribute(Out<FileSys::FileSystemAttribute> out_attribute)
{
    LOG_WARNING(Service_FS, "(STUBBED) called");

    constexpr int32_t kEntryNameLengthMax = 0x80;
    constexpr int32_t kPathLengthMax = 0x300;

    FileSys::FileSystemAttribute attribute{};

    attribute.dir_entry_name_length_max_defined = true;
    attribute.file_entry_name_length_max_defined = true;
    attribute.dir_path_name_length_max_defined = true;
    attribute.file_path_name_length_max_defined = true;

    attribute.utf16_create_dir_path_len_max_defined = true;
    attribute.utf16_delete_dir_path_len_max_defined = true;
    attribute.utf16_rename_src_dir_path_len_max_defined = true;
    attribute.utf16_rename_dest_dir_path_len_max_defined = true;
    attribute.utf16_open_dir_path_len_max_defined = true;

    attribute.utf16_dir_entry_name_length_max_defined = true;
    attribute.utf16_file_entry_name_length_max_defined = true;
    attribute.utf16_dir_path_name_length_max_defined = true;
    attribute.utf16_file_path_name_length_max_defined = true;

    attribute.dir_entry_name_length_max = kEntryNameLengthMax;
    attribute.file_entry_name_length_max = kEntryNameLengthMax;
    attribute.dir_path_name_length_max = kPathLengthMax;
    attribute.file_path_name_length_max = kPathLengthMax;

    attribute.utf16_create_dir_path_length_max = kPathLengthMax;
    attribute.utf16_delete_dir_path_length_max = kPathLengthMax;
    attribute.utf16_rename_src_dir_path_length_max = kPathLengthMax;
    attribute.utf16_rename_dest_dir_path_length_max = kPathLengthMax;
    attribute.utf16_open_dir_path_length_max = kPathLengthMax;

    attribute.utf16_dir_entry_name_length_max = kEntryNameLengthMax;
    attribute.utf16_file_entry_name_length_max = kEntryNameLengthMax;
    attribute.utf16_dir_path_name_length_max = kPathLengthMax;
    attribute.utf16_file_path_name_length_max = kPathLengthMax;

    *out_attribute = attribute;
    R_SUCCEED();
}

} // namespace Service::FileSystem
