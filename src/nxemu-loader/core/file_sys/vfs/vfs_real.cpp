// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <utility>
#include "common/asserts.h"
#include "module_common/log.h"
#include "yuzu_common/fs/file.h"
#include "yuzu_common/fs/fs.h"
#include "yuzu_common/fs/path_util.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/backing_read_traffic.h"

// For FileTimeStampRaw
#include <sys/stat.h>

#ifdef _MSC_VER
#define stat _stat64
#endif

#ifdef ANDROID
#include "yuzu_common/fs/fs_android.h"
#endif

namespace FileSys {

namespace FS = Common::FS;

namespace {

// Windows can resolve case aliases and junctions to one file. Reuse the same
// cached handle instead of opening it twice with mutually exclusive write access.
std::string FileCacheKey(const std::string& path) {
#ifdef _WIN32
    std::error_code ec;
    const std::filesystem::path canonical = std::filesystem::canonical(std::filesystem::path{FS::ToU8String(path)}, ec);
    if (!ec) {
        return FS::PathToUTF8String(canonical);
    }
#endif
    return path;
}

constexpr size_t MaxOpenFiles = 512;

StorageReadDomain ReadDomainForPath(const std::string& path) {
    const std::filesystem::path file{FS::ToU8String(FileCacheKey(path))};
    const auto in_mount = [&](Common::FS::YuzuPath mount) {
        const std::string root_string = FS::GetYuzuPathString(mount);
        if (root_string.empty()) return false;
        const std::filesystem::path root{FS::ToU8String(FileCacheKey(root_string))};
        return std::mismatch(root.begin(), root.end(), file.begin(), file.end()).first == root.end();
    };
    if (in_mount(FS::YuzuPath::NANDDir)) return StorageReadDomain::Nand;
    if (in_mount(FS::YuzuPath::SDMCDir)) return StorageReadDomain::SdCard;
    return StorageReadDomain::Content;
}

constexpr FS::FileAccessMode ModeFlagsToFileAccessMode(VirtualFileOpenMode mode) {
    switch (mode) {
    case VirtualFileOpenMode::Read:
        return FS::FileAccessMode::Read;
    case VirtualFileOpenMode::Write:
    case VirtualFileOpenMode::ReadWrite:
    case VirtualFileOpenMode::AllowAppend:
    case VirtualFileOpenMode::All:
        return FS::FileAccessMode::ReadWrite;
    default:
        return {};
    }
}

// Joins a path relative to a directory. The path often comes from the game, so that ".." goes up
// to the directory and never out of it.
std::string JoinInside(const std::string& directory, std::string_view relative_path) {
    std::vector<std::string_view> components;
    for (const std::string_view component : FS::SplitPathComponents(relative_path)) {
        if (component == "..") {
            if (!components.empty()) {
                components.pop_back();
            }
        } else if (component != ".") {
            components.push_back(component);
        }
    }
    std::string path = directory;
    for (const std::string_view component : components) {
        path.append("/").append(component);
    }
    return FS::SanitizePath(path);
}

} // Anonymous namespace

RealVfsFilesystem::RealVfsFilesystem() : VfsFilesystem(nullptr) {}
RealVfsFilesystem::~RealVfsFilesystem() = default;

std::string RealVfsFilesystem::GetName() const {
    return "Real";
}

bool RealVfsFilesystem::IsReadable() const {
    return true;
}

bool RealVfsFilesystem::IsWritable() const {
    return true;
}

VfsEntryType RealVfsFilesystem::GetEntryType(std::string_view path_) const {
    const std::string path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    if (!FS::Exists(path)) {
        return VfsEntryType::None;
    }
    if (FS::IsDir(path)) {
        return VfsEntryType::Directory;
    }

    return VfsEntryType::File;
}

VirtualFile RealVfsFilesystem::OpenFileFromEntry(std::string_view path_, std::optional<uint64_t> size,
                                                 VirtualFileOpenMode perms) {
    const std::string path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    std::scoped_lock lk{list_lock};

    if (std::map<std::string, std::weak_ptr<VfsFile>, std::less<>>::iterator it = cache.find(path); it != cache.end()) {
        if (VirtualFile file = it->second.lock(); file) {
            return file;
        }
    }

    const std::string cache_key = FileCacheKey(path);
    if (cache_key != path) {
        if (std::map<std::string, std::weak_ptr<VfsFile>, std::less<>>::iterator it = cache.find(cache_key); it != cache.end()) {
            if (VirtualFile file = it->second.lock(); file) {
                return file;
            }
        }
    }

    if (!size && !FS::IsFile(path)) {
        return nullptr;
    }

    std::unique_ptr<FileReference> reference = std::make_unique<FileReference>();
    this->InsertReferenceIntoListLocked(*reference);

    std::shared_ptr<RealVfsFile> file = std::shared_ptr<RealVfsFile>(
        new RealVfsFile(*this, std::move(reference), path, perms, size));
    cache[cache_key] = file;

    return file;
}

VirtualFile RealVfsFilesystem::OpenFile(std::string_view path_, VirtualFileOpenMode perms) {
    return OpenFileFromEntry(path_, {}, perms);
}

VirtualFile RealVfsFilesystem::CreateFile(std::string_view path_, VirtualFileOpenMode perms) {
    const std::string path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    {
        std::scoped_lock lk{list_lock};
        cache.erase(FileCacheKey(path));
    }

    // Current usages of CreateFile expect to delete the contents of an existing file.
    if (FS::IsFile(path)) {
        FS::IOFile temp{path, FS::FileAccessMode::Write, FS::FileType::BinaryFile};

        if (!temp.IsOpen()) {
            return nullptr;
        }

        temp.Close();

        return OpenFile(path, perms);
    }

    if (!FS::NewFile(path)) {
        return nullptr;
    }

    return OpenFile(path, perms);
}

VirtualFile RealVfsFilesystem::CopyFile(std::string_view old_path_, std::string_view new_path_) {
    // Unused
    return nullptr;
}

VirtualFile RealVfsFilesystem::MoveFile(std::string_view old_path_, std::string_view new_path_) {
    const std::string old_path = FS::SanitizePath(old_path_, FS::DirectorySeparator::PlatformDefault);
    const std::string new_path = FS::SanitizePath(new_path_, FS::DirectorySeparator::PlatformDefault);
    {
        std::scoped_lock lk{list_lock};
        cache.erase(FileCacheKey(old_path));
        cache.erase(FileCacheKey(new_path));
    }
    if (!FS::RenameFile(old_path, new_path)) {
        return nullptr;
    }
    return OpenFile(new_path, VirtualFileOpenMode::ReadWrite);
}

bool RealVfsFilesystem::DeleteFile(std::string_view path_) {
    const std::string path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    {
        std::scoped_lock lk{list_lock};
        cache.erase(FileCacheKey(path));
    }
    return FS::RemoveFile(path);
}

VirtualDir RealVfsFilesystem::OpenDirectory(std::string_view path_, VirtualFileOpenMode perms) {
    const std::string path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    return std::shared_ptr<RealVfsDirectory>(new RealVfsDirectory(*this, path, perms));
}

VirtualDir RealVfsFilesystem::CreateDirectory(std::string_view path_, VirtualFileOpenMode perms) {
    const std::string path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    if (!FS::CreateDirs(path)) {
        return nullptr;
    }
    return std::shared_ptr<RealVfsDirectory>(new RealVfsDirectory(*this, path, perms));
}

VirtualDir RealVfsFilesystem::CopyDirectory(std::string_view old_path_,
                                            std::string_view new_path_) {
    // Unused
    return nullptr;
}

VirtualDir RealVfsFilesystem::MoveDirectory(std::string_view old_path_,
                                            std::string_view new_path_) {
    const std::string old_path = FS::SanitizePath(old_path_, FS::DirectorySeparator::PlatformDefault);
    const std::string new_path = FS::SanitizePath(new_path_, FS::DirectorySeparator::PlatformDefault);

    if (!FS::RenameDir(old_path, new_path)) {
        return nullptr;
    }
    return OpenDirectory(new_path, VirtualFileOpenMode::ReadWrite);
}

bool RealVfsFilesystem::DeleteDirectory(std::string_view path_) {
    const std::string path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    return FS::RemoveDirRecursively(path);
}

std::unique_lock<std::mutex> RealVfsFilesystem::RefreshReference(const std::string& path,
                                                                 VirtualFileOpenMode perms,
                                                                 FileReference& reference) {
    std::unique_lock lk{list_lock};

    // Temporarily remove from list.
    this->RemoveReferenceFromListLocked(reference);

    // Restore file if needed.
    if (!reference.file) {
        this->EvictSingleReferenceLocked();

        reference.file =
            FS::FileOpen(path, ModeFlagsToFileAccessMode(perms), FS::FileType::BinaryFile);
        if (reference.file) {
            num_open_files++;
        }
    }

    // Reinsert into list.
    this->InsertReferenceIntoListLocked(reference);

    return lk;
}

void RealVfsFilesystem::DropReference(std::unique_ptr<FileReference>&& reference) {
    std::scoped_lock lk{list_lock};

    // Remove from list.
    this->RemoveReferenceFromListLocked(*reference);

    this->CloseFileLocked(*reference);
}

bool RealVfsFilesystem::FlushFileLocked(FileReference& reference) {
    if (!reference.file || !std::exchange(reference.unflushed, false)) {
        return true;
    }
    const bool flushed = reference.file->Flush();
    return !reference.file->TakeError() && flushed;
}

void RealVfsFilesystem::CloseFileLocked(FileReference& reference) {
    if (!reference.file) {
        return;
    }
    // Closing would write out what the file still buffers, but not tell whether that worked.
    if (!this->FlushFileLocked(reference)) {
        reference.write_failed = true;
    }
    reference.file.reset();
    num_open_files--;
}

void RealVfsFilesystem::EvictSingleReferenceLocked() {
    if (num_open_files < MaxOpenFiles || open_references.empty()) {
        return;
    }

    // Get and remove from list.
    FileReference& reference = open_references.back();
    this->RemoveReferenceFromListLocked(reference);

    this->CloseFileLocked(reference);

    // Reinsert into closed list.
    this->InsertReferenceIntoListLocked(reference);
}

void RealVfsFilesystem::InsertReferenceIntoListLocked(FileReference& reference) {
    if (reference.file) {
        open_references.push_front(reference);
    } else {
        closed_references.push_front(reference);
    }
}

void RealVfsFilesystem::RemoveReferenceFromListLocked(FileReference& reference) {
    if (reference.file) {
        open_references.erase(open_references.iterator_to(reference));
    } else {
        closed_references.erase(closed_references.iterator_to(reference));
    }
}

RealVfsFile::RealVfsFile(RealVfsFilesystem& base_, std::unique_ptr<FileReference> reference_,
                         const std::string& path_, VirtualFileOpenMode perms_, std::optional<uint64_t> size_)
    : base(base_), reference(std::move(reference_)), path(path_),
      parent_path(FS::GetParentPath(path_)), path_components(FS::SplitPathComponentsCopy(path_)),
      size(size_), perms(perms_) {
    read_domain = ReadDomainForPath(path);
}

RealVfsFile::~RealVfsFile() {
    base.DropReference(std::move(reference));
}

std::string RealVfsFile::GetName() const {
#ifdef ANDROID
    if (path[0] != '/') {
        return FS::Android::GetFilename(path);
    }
#endif
    return path_components.empty() ? "" : std::string(path_components.back());
}

std::size_t RealVfsFile::GetSize() const {
    if (size) {
        return *size;
    }
    std::unique_lock<std::mutex> lk = base.RefreshReference(path, perms, *reference);
    return reference->file ? reference->file->GetSize() : 0;
}

bool RealVfsFile::Resize(std::size_t new_size) {
    size.reset();
    std::unique_lock<std::mutex> lk = base.RefreshReference(path, perms, *reference);
    return reference->file ? reference->file->SetSize(new_size) : false;
}

VirtualDir RealVfsFile::GetContainingDirectory() const {
    return base.OpenDirectory(parent_path, perms);
}

bool RealVfsFile::IsWritable() const {
    return ((uint32_t)perms & (uint32_t)VirtualFileOpenMode::Write) != 0;
}

bool RealVfsFile::IsReadable() const {
    return ((uint32_t)perms & (uint32_t)VirtualFileOpenMode::Read) != 0;
}

std::size_t RealVfsFile::Read(uint8_t* data, std::size_t length, std::size_t offset) const {
    std::unique_lock<std::mutex> lk = base.RefreshReference(path, perms, *reference);
    if (!reference->file || !reference->file->Seek(static_cast<int64_t>(offset))) {
        return 0;
    }
    const size_t bytes = reference->file->ReadSpan(std::span{data, length});
    backing_read_traffic.bytes[static_cast<std::uint32_t>(read_domain)] += bytes;
    return bytes;
}

std::size_t RealVfsFile::Write(const uint8_t* data, std::size_t length, std::size_t offset) {
    size.reset();
    std::unique_lock<std::mutex> lk = base.RefreshReference(path, perms, *reference);
    if (!reference->file || !reference->file->Seek(static_cast<int64_t>(offset))) {
        return 0;
    }
    reference->unflushed = true;
    return reference->file->WriteSpan(std::span{data, length});
}

bool RealVfsFile::Flush() {
    // A file that had to be closed was flushed then: it is not opened again for this.
    std::scoped_lock lk{base.list_lock};
    const bool flushed = base.FlushFileLocked(*reference);
    return !std::exchange(reference->write_failed, false) && flushed;
}

bool RealVfsFile::Rename(std::string_view name) {
    return base.MoveFile(path, parent_path + '/' + std::string(name)) != nullptr;
}

// TODO(DarkLordZach): MSVC would not let me combine the following two functions using 'if
// constexpr' because there is a compile error in the branch not used.

template <>
std::vector<VirtualFile> RealVfsDirectory::IterateEntries<RealVfsFile, VfsFile>() const {
    if (perms == VirtualFileOpenMode::AllowAppend) {
        return {};
    }

    std::vector<VirtualFile> out;

    const FS::DirEntryCallable callback = [this,
                                           &out](const std::filesystem::directory_entry& entry) {
        const std::string full_path_string = FS::PathToUTF8String(entry.path());

        out.emplace_back(base.OpenFileFromEntry(full_path_string, entry.file_size(), perms));

        return true;
    };

    FS::IterateDirEntries(path, callback, FS::DirEntryFilter::File);

    return out;
}

template <>
std::vector<VirtualDir> RealVfsDirectory::IterateEntries<RealVfsDirectory, VfsDirectory>() const {
    if (perms == VirtualFileOpenMode::AllowAppend) {
        return {};
    }

    std::vector<VirtualDir> out;

    const FS::DirEntryCallable callback = [this,
                                           &out](const std::filesystem::directory_entry& entry) {
        const std::string full_path_string = FS::PathToUTF8String(entry.path());

        out.emplace_back(base.OpenDirectory(full_path_string, perms));

        return true;
    };

    FS::IterateDirEntries(path, callback, FS::DirEntryFilter::Directory);

    return out;
}

RealVfsDirectory::RealVfsDirectory(RealVfsFilesystem& base_, const std::string& path_,
                                   VirtualFileOpenMode perms_)
    : base(base_), path(FS::RemoveTrailingSlash(path_)), parent_path(FS::GetParentPath(path)),
      path_components(FS::SplitPathComponentsCopy(path)), perms(perms_) {
    if (!FS::Exists(path) && (((uint32_t)perms & (uint32_t)VirtualFileOpenMode::Write) != 0)) {
        void(FS::CreateDirs(path));
    }
}

RealVfsDirectory::~RealVfsDirectory() = default;

VirtualFile RealVfsDirectory::GetFileRelative(std::string_view relative_path) const {
    const std::string full_path = JoinInside(path, relative_path);
    if (!FS::Exists(full_path) || FS::IsDir(full_path)) {
        return nullptr;
    }
    return base.OpenFile(full_path, perms);
}

VirtualDir RealVfsDirectory::GetDirectoryRelative(std::string_view relative_path) const {
    const std::string full_path = JoinInside(path, relative_path);
    if (!FS::Exists(full_path) || !FS::IsDir(full_path)) {
        return nullptr;
    }
    return base.OpenDirectory(full_path, perms);
}

VirtualFile RealVfsDirectory::GetFile(std::string_view name) const {
    return GetFileRelative(name);
}

VirtualDir RealVfsDirectory::GetSubdirectory(std::string_view name) const {
    return GetDirectoryRelative(name);
}

VirtualFile RealVfsDirectory::CreateFileRelative(std::string_view relative_path) {
    const std::string full_path = JoinInside(path, relative_path);
    if (!FS::CreateParentDirs(full_path)) {
        return nullptr;
    }
    return base.CreateFile(full_path, perms);
}

VirtualDir RealVfsDirectory::CreateDirectoryRelative(std::string_view relative_path) {
    const std::string full_path = JoinInside(path, relative_path);
    return base.CreateDirectory(full_path, perms);
}

bool RealVfsDirectory::DeleteSubdirectoryRecursive(std::string_view name) {
    const std::string full_path = JoinInside(path, name);
    // "..", "." and an empty name lead to this directory: it is not one of its own subdirectories.
    if (full_path == JoinInside(path, {})) {
        return false;
    }
    return base.DeleteDirectory(full_path);
}

std::vector<VirtualFile> RealVfsDirectory::GetFiles() const {
    return IterateEntries<RealVfsFile, VfsFile>();
}

FileTimeStampRaw RealVfsDirectory::GetFileTimeStamp(std::string_view path_) const {
    const std::string full_path = JoinInside(path, path_);
    const std::filesystem::path fs_path = std::filesystem::path{FS::ToU8String(full_path)};
    struct stat file_status;

#ifdef _WIN32
    const int stat_result = _wstat64(fs_path.c_str(), &file_status);
#else
    const int stat_result = stat(fs_path.c_str(), &file_status);
#endif

    if (stat_result != 0) {
        return {};
    }

    return {
        .created{static_cast<uint64_t>(file_status.st_ctime)},
        .accessed{static_cast<uint64_t>(file_status.st_atime)},
        .modified{static_cast<uint64_t>(file_status.st_mtime)},
    };
}

std::vector<VirtualDir> RealVfsDirectory::GetSubdirectories() const {
    return IterateEntries<RealVfsDirectory, VfsDirectory>();
}

bool RealVfsDirectory::IsWritable() const {
    return ((uint32_t)perms & (uint32_t)VirtualFileOpenMode::Write) != 0;
}

bool RealVfsDirectory::IsReadable() const {
    return ((uint32_t)perms & (uint32_t)VirtualFileOpenMode::Read) != 0;
}

std::string RealVfsDirectory::GetName() const {
    return path_components.empty() ? "" : std::string(path_components.back());
}

VirtualDir RealVfsDirectory::GetParentDirectory() const {
    if (path_components.size() <= 1) {
        return nullptr;
    }

    return base.OpenDirectory(parent_path, perms);
}

VirtualDir RealVfsDirectory::CreateSubdirectory(std::string_view name) {
    return base.CreateDirectory(JoinInside(path, name), perms);
}

VirtualFile RealVfsDirectory::CreateFile(std::string_view name) {
    return base.CreateFile(JoinInside(path, name), perms);
}

bool RealVfsDirectory::DeleteSubdirectory(std::string_view name) {
    const std::string full_path = JoinInside(path, name);
    if (full_path == JoinInside(path, {})) {
        return false;
    }
    return FS::RemoveDir(full_path);
}

bool RealVfsDirectory::DeleteFile(std::string_view name) {
    return base.DeleteFile(JoinInside(path, name));
}

bool RealVfsDirectory::Rename(std::string_view name) {
    const std::string new_name = (parent_path + '/').append(name);
    return FS::RenameDir(path, new_name);
}

std::string RealVfsDirectory::GetFullPath() const {
    std::string out = path;
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

std::map<std::string, VfsEntryType, std::less<>> RealVfsDirectory::GetEntries() const {
    if (perms == VirtualFileOpenMode::AllowAppend) {
        return {};
    }

    std::map<std::string, VfsEntryType, std::less<>> out;

    const FS::DirEntryCallable callback = [&out](const std::filesystem::directory_entry& entry) {
        const std::string filename = FS::PathToUTF8String(entry.path().filename());
        out.insert_or_assign(filename,
                             entry.is_directory() ? VfsEntryType::Directory : VfsEntryType::File);
        return true;
    };

    FS::IterateDirEntries(path, callback);

    return out;
}

} // namespace FileSys
