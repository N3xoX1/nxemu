// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/file_sys/save_transaction.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <utility>
#include <vector>

#include "common/state_archive.h"
#include "common/uuid.h"
#include "core/file_sys/save_file.h"
#include "core/file_sys/savedata_factory.h"
#include "core/file_sys/vfs/backing_read_traffic.h"
#include "core/file_sys/vfs/vfs.h"
#include "module_common/log.h"
#include "yuzu_common/fs/fs_util.h"

namespace FileSys
{

namespace fs = std::filesystem;

namespace
{

constexpr uint64_t BlockSize = 0x4000;
// The console refuses more than the journal of the save holds, a few tens of MiB for most games.
constexpr uint64_t MaxMemory = 0x40000000;
constexpr unsigned MaxDepth = 32;

struct Block
{
    std::unique_ptr<uint8_t[]> bytes;
    // Not changed since the last commit.
    bool committed = false;
};

// Two names the host file system takes for the same file must be the same file here too.
std::string Fold(std::string_view path)
{
    std::string folded(path);
#if defined(_WIN32) || defined(__APPLE__) || defined(ANDROID)
    std::transform(folded.begin(), folded.end(), folded.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
#endif
    return folded;
}

std::string Join(std::string_view directory, std::string_view name)
{
    std::string path(directory);
    if (!path.empty())
    {
        path += '/';
    }
    return path.append(name);
}

uint64_t Now()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

// The first name of `path`, removed from it. Empty at the end.
std::string_view NextName(std::string_view & path)
{
    const size_t begin = std::min(path.find_first_not_of("\\/"), path.size());
    path.remove_prefix(begin);
    const std::string_view name = path.substr(0, path.find_first_of("\\/"));
    path.remove_prefix(name.size());
    return name;
}

// A commit is only refused before its journal is written, so a name the host cannot have is refused
// when the guest gives it.
bool IsHostName(std::string_view name)
{
    // '\\' is a separator for the guest and for Windows: a zip file can have it inside a name.
    if (name.empty() || name == "." || name == ".." || name == SaveStagingName || name.size() > 255 ||
        name.find_first_of(std::string_view("\\\0", 2)) != std::string_view::npos)
    {
        return false;
    }
#ifdef _WIN32
    if (name.back() == '.' || name.back() == ' ' || name.find_first_of("<>:\"|?*") != std::string_view::npos ||
        std::any_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; }))
    {
        return false;
    }
    const std::string stem = Fold(name.substr(0, name.find('.')));
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
        (stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) && stem[3] >= '0' && stem[3] <= '9'))
    {
        return false;
    }
#endif
    return true;
}

bool IsHostPath(const fs::path & path, [[maybe_unused]] bool is_directory)
{
#ifdef _WIN32
    // MAX_PATH. A directory must have room for an 8.3 name.
    return path.native().size() < (is_directory ? 260 - 12 : 260);
#else
    return path.native().size() < 4096;
#endif
}

} // namespace

bool IsSavePath(const fs::path & save, std::string_view relative, bool is_directory)
{
    if (!IsHostName(relative.substr(relative.rfind('/') + 1)))
    {
        return false;
    }
    try
    {
        return IsHostPath(save / fs::path{Common::FS::ToU8String(relative)}, is_directory);
    }
    catch (const std::exception &)
    {
        // Not UTF-8.
        return false;
    }
}

struct SaveNode
{
    std::string name;
    std::weak_ptr<SaveNode> parent;
    bool is_directory = false;
    // When the guest changed it, if that is not in the host file yet.
    uint64_t modified = 0;
    // Since the last commit.
    bool changed = false;

    // Directory: by folded name.
    std::map<std::string, std::shared_ptr<SaveNode>, std::less<>> children;

    // File: where a block is not in `blocks`, the first `kept` bytes are those of the host file `base`
    // and the others are zero.
    std::optional<std::string> base;
    uint64_t base_size = 0;
    uint64_t kept = 0;
    uint64_t size = 0;
    // The host file that the last commit makes of it, until that is there. `kept` as above.
    struct CommittedFile
    {
        std::string path;
        uint64_t size;
        uint64_t kept;
    };
    std::optional<CommittedFile> committed;
    // A journal that may still be applied changes the host file.
    bool in_journal = false;
    std::map<uint64_t, Block> blocks;
    std::unique_ptr<SaveFileReader> reader;
    uint32_t users = 0;
};

class SaveFile final : public VfsFile
{
public:
    SaveFile(std::shared_ptr<SaveTransaction> save, std::shared_ptr<SaveNode> node) :
        m_save(std::move(save)),
        m_node(std::move(node))
    {
        ++m_node->users;
    }

    ~SaveFile() override
    {
        std::scoped_lock lock(m_save->m_mutex);
        if (--m_node->users == 0)
        {
            m_node->reader.reset();
        }
    }

    std::string GetName() const override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return m_node->name;
    }

    std::size_t GetSize() const override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return static_cast<std::size_t>(m_node->size);
    }

    bool Resize(std::size_t new_size) override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return m_save->Resize(m_node, new_size);
    }

    VirtualDir GetContainingDirectory() const override;

    bool IsWritable() const override
    {
        return true;
    }

    bool IsReadable() const override
    {
        return true;
    }

    std::size_t Read(uint8_t * data, std::size_t length, std::size_t offset) const override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return m_save->Read(m_node, {data, length}, offset);
    }

    std::size_t Write(const uint8_t * data, std::size_t length, std::size_t offset) override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return m_save->Write(m_node, {data, length}, offset);
    }

    bool Rename(std::string_view name) override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return m_save->Rename(m_node, name);
    }

private:
    const std::shared_ptr<SaveTransaction> m_save;
    const std::shared_ptr<SaveNode> m_node;
};

class SaveDirectory final : public VfsDirectory
{
public:
    SaveDirectory(std::shared_ptr<SaveTransaction> save, std::shared_ptr<SaveNode> node) :
        m_save(std::move(save)),
        m_node(std::move(node))
    {
    }

    VirtualFile GetFileRelative(std::string_view path) const override
    {
        std::scoped_lock lock(m_save->m_mutex);
        const std::shared_ptr<SaveNode> node = m_save->Find(m_node, path);
        return node && !node->is_directory ? std::make_shared<SaveFile>(m_save, node) : nullptr;
    }

    VirtualDir GetDirectoryRelative(std::string_view path) const override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return Directory(m_save->Find(m_node, path));
    }

    VirtualFile GetFile(std::string_view name) const override
    {
        return GetFileRelative(name);
    }

    VirtualDir GetSubdirectory(std::string_view name) const override
    {
        return GetDirectoryRelative(name);
    }

    std::vector<VirtualFile> GetFiles() const override
    {
        std::scoped_lock lock(m_save->m_mutex);
        std::vector<VirtualFile> files;
        for (const auto & [key, node] : m_node->children)
        {
            if (!node->is_directory)
            {
                files.push_back(std::make_shared<SaveFile>(m_save, node));
            }
        }
        return files;
    }

    std::vector<VirtualDir> GetSubdirectories() const override
    {
        std::scoped_lock lock(m_save->m_mutex);
        std::vector<VirtualDir> directories;
        for (const auto & [key, node] : m_node->children)
        {
            if (node->is_directory)
            {
                directories.push_back(Directory(node));
            }
        }
        return directories;
    }

    FileTimeStampRaw GetFileTimeStamp(std::string_view path) const override
    {
        std::scoped_lock lock(m_save->m_mutex);
        const std::shared_ptr<SaveNode> node = m_save->Find(m_node, path);
        if (!node)
        {
            return {};
        }
        FileTimeStampRaw time{.created = node->modified, .accessed = node->modified, .modified = node->modified};
        const std::string host = node->is_directory ? m_save->RelativePath(*node) : node->base.value_or(std::string{});
        if (!host.empty() && m_save->m_host_directory)
        {
            const FileTimeStampRaw host_time = m_save->m_host_directory->GetFileTimeStamp(host);
            if (host_time.created != 0)
            {
                time.created = host_time.created;
                time.accessed = std::max(host_time.accessed, node->modified);
                time.modified = std::max(host_time.modified, node->modified);
            }
        }
        return time;
    }

    bool IsWritable() const override
    {
        return true;
    }

    bool IsReadable() const override
    {
        return true;
    }

    std::string GetName() const override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return m_node->name;
    }

    VirtualDir GetParentDirectory() const override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return Directory(m_node->parent.lock());
    }

    // Both take a path, like those of a host directory.
    VirtualDir CreateSubdirectory(std::string_view path) override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return Directory(m_save->AddDirectory(m_node, path));
    }

    VirtualDir CreateDirectoryRelative(std::string_view path) override
    {
        return CreateSubdirectory(path);
    }

    VirtualFile CreateFile(std::string_view name) override
    {
        std::scoped_lock lock(m_save->m_mutex);
        const std::shared_ptr<SaveNode> node = m_save->AddFile(m_node, name);
        return node ? std::make_shared<SaveFile>(m_save, node) : nullptr;
    }

    bool DeleteSubdirectory(std::string_view name) override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return m_save->Remove(m_node, name, true, false);
    }

    bool DeleteSubdirectoryRecursive(std::string_view name) override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return m_save->Remove(m_node, name, true, true);
    }

    bool DeleteFile(std::string_view name) override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return m_save->Remove(m_node, name, false, false);
    }

    bool Rename(std::string_view name) override
    {
        std::scoped_lock lock(m_save->m_mutex);
        return m_save->Rename(m_node, name);
    }

    std::shared_ptr<SaveTransaction> GetSaveTransaction() const override
    {
        return m_save;
    }

private:
    VirtualDir Directory(std::shared_ptr<SaveNode> node) const
    {
        return node && node->is_directory ? std::make_shared<SaveDirectory>(m_save, std::move(node)) : nullptr;
    }

    const std::shared_ptr<SaveTransaction> m_save;
    const std::shared_ptr<SaveNode> m_node;
};

VirtualDir SaveFile::GetContainingDirectory() const
{
    std::scoped_lock lock(m_save->m_mutex);
    std::shared_ptr<SaveNode> parent = m_node->parent.lock();
    return parent ? std::make_shared<SaveDirectory>(m_save, std::move(parent)) : nullptr;
}

SaveTransaction::SaveTransaction(SaveStore & store, std::string path, VirtualDir host) :
    m_store(store),
    m_path(std::move(path)),
    m_compressed(IsCompressedSave(m_path)),
    m_host_directory(std::move(host)),
    m_host(m_store.HostRoot() / fs::path{Common::FS::ToU8String(m_path)}),
    m_root(std::make_shared<SaveNode>())
{
    m_root->is_directory = true;
    m_root->name = Common::FS::PathToUTF8String(m_host.filename());
    Load(m_root, m_host, 0);
    Committed(0);
    Applied();
}

SaveTransaction::~SaveTransaction()
{
    if (m_dirty)
    {
        LOG_WARNING(Service_FS, "Save {} was closed without a commit, its last changes are dropped", m_path);
    }
}

void SaveTransaction::Load(const NodePtr & directory, const fs::path & host, unsigned depth)
{
    if (depth > MaxDepth)
    {
        throw std::runtime_error("Too many levels of directories");
    }
    for (const fs::directory_entry & entry : fs::directory_iterator(host))
    {
        const NodePtr node = std::make_shared<SaveNode>();
        node->name = Common::FS::PathToUTF8String(entry.path().filename());
        node->parent = directory;
        node->is_directory = entry.is_directory();
        if (node->is_directory)
        {
            Load(node, entry.path(), depth + 1);
        }
        else if (entry.is_regular_file() && node->name != SaveStagingName && (depth != 0 || node->name != GetSaveDataSizeFileName()))
        {
            node->size = m_compressed ? SaveFileReader(entry.path(), true).Size() : entry.file_size();
        }
        else
        {
            continue;
        }
        directory->children.emplace(Fold(node->name), node);
    }
}

bool SaveTransaction::IsAttached(const NodePtr & node) const
{
    NodePtr current = node;
    while (current && current != m_root)
    {
        current = current->parent.lock();
    }
    return current != nullptr;
}

std::string SaveTransaction::RelativePath(const SaveNode & node) const
{
    const NodePtr parent = node.parent.lock();
    return parent ? Join(RelativePath(*parent), node.name) : std::string{};
}

fs::path SaveTransaction::HostPath(std::string_view relative) const
{
    return m_host / fs::path{Common::FS::ToU8String(relative)};
}

bool SaveTransaction::CanCreate(std::string_view relative, bool is_directory) const
{
    return IsSavePath(m_host, relative, is_directory);
}

bool SaveTransaction::CanMove(const SaveNode & node, const std::string & relative) const
{
    return CanCreate(relative, node.is_directory) && std::all_of(node.children.begin(), node.children.end(), [&](const auto & child) {
        return CanMove(*child.second, Join(relative, child.second->name));
    });
}

SaveTransaction::NodePtr SaveTransaction::Find(const NodePtr & directory, std::string_view path) const
{
    NodePtr node = directory;
    for (std::string_view name = NextName(path); node && !name.empty(); name = NextName(path))
    {
        const auto child = node->children.find(Fold(name));
        node = child == node->children.end() ? nullptr : child->second;
    }
    return node;
}

void SaveTransaction::Touch(SaveNode & node)
{
    node.modified = Now();
    node.changed = true;
    m_dirty = true;
}

bool SaveTransaction::IsInFile(std::string_view path) const
{
    for (size_t end = path.find('/'); end != std::string_view::npos; end = path.find('/', end + 1))
    {
        const NodePtr node = Find(m_root, path.substr(0, end));
        if (node && !node->is_directory)
        {
            return true;
        }
    }
    return false;
}

SaveTransaction::NodePtr SaveTransaction::AddDirectory(const NodePtr & directory, std::string_view path)
{
    if (!IsAttached(directory))
    {
        return nullptr;
    }
    NodePtr node = directory;
    for (std::string_view name = NextName(path); !name.empty(); name = NextName(path))
    {
        const auto child = node->children.find(Fold(name));
        if (child != node->children.end())
        {
            node = child->second;
            if (!node->is_directory)
            {
                return nullptr;
            }
            continue;
        }
        if (!CanCreate(Join(RelativePath(*node), name), true))
        {
            return nullptr;
        }
        const NodePtr created = std::make_shared<SaveNode>();
        created->name = name;
        created->parent = node;
        created->is_directory = true;
        Touch(*created);
        node->children.emplace(Fold(name), created);
        node = created;
    }
    return node;
}

SaveTransaction::NodePtr SaveTransaction::AddFile(const NodePtr & directory, std::string_view name)
{
    if (!IsAttached(directory))
    {
        return nullptr;
    }
    const auto child = directory->children.find(Fold(name));
    if (child != directory->children.end())
    {
        return !child->second->is_directory && Resize(child->second, 0) ? child->second : nullptr;
    }
    if (name.find_first_of("\\/") != std::string_view::npos || !CanCreate(Join(RelativePath(*directory), name), false))
    {
        return nullptr;
    }
    const NodePtr created = std::make_shared<SaveNode>();
    created->name = name;
    created->parent = directory;
    Touch(*created);
    directory->children.emplace(Fold(name), created);
    return created;
}

bool SaveTransaction::Remove(const NodePtr & directory, std::string_view name, bool is_directory, bool recursive)
{
    const auto child = directory->children.find(Fold(name));
    if (!IsAttached(directory) || child == directory->children.end())
    {
        return false;
    }
    const NodePtr node = child->second;
    if (node->is_directory != is_directory || (!recursive && !node->children.empty()))
    {
        return false;
    }
    // Files that are still open lose their contents. The console refuses to delete those.
    CloseReaders(*node);
    Visit(node, {}, [this](const NodePtr & removed, const std::string &) { DropBlocks(*removed); });
    DropBlocks(*node);
    node->parent.reset();
    directory->children.erase(child);
    Touch(*directory);
    return true;
}

bool SaveTransaction::Rename(const NodePtr & node, std::string_view name)
{
    const NodePtr parent = node->parent.lock();
    if (!parent || !IsAttached(parent) || name.find_first_of("\\/") != std::string_view::npos)
    {
        return false;
    }
    const auto existing = parent->children.find(Fold(name));
    if ((existing != parent->children.end() && existing->second != node) || !CanMove(*node, Join(RelativePath(*parent), name)))
    {
        return false;
    }
    parent->children.erase(Fold(node->name));
    node->name = name;
    parent->children.emplace(Fold(name), node);
    Touch(*parent);
    return true;
}

void SaveTransaction::CloseReaders(SaveNode & node)
{
    node.reader.reset();
    for (const auto & [key, child] : node.children)
    {
        CloseReaders(*child);
    }
}

bool SaveTransaction::ReadHost(SaveNode & file, std::span<uint8_t> data, uint64_t offset)
{
    if (!file.base)
    {
        return data.empty();
    }
    if (!file.reader)
    {
        try
        {
            file.reader = std::make_unique<SaveFileReader>(HostPath(*file.base), m_compressed);
        }
        catch (const std::exception & error)
        {
            LOG_ERROR(Service_FS, "Could not read save {}: {}", m_path, error.what());
            return false;
        }
    }
    const bool complete = file.reader->Read(data, offset);
    if (complete)
    {
        backing_read_traffic.bytes[static_cast<uint32_t>(StorageReadDomain::Nand)] += data.size();
    }
    else
    {
        LOG_ERROR(Service_FS, "Could not read {} bytes at {} of {} in save {}", data.size(), offset, *file.base, m_path);
        file.reader.reset();
    }
    return complete;
}

size_t SaveTransaction::Read(const NodePtr & file, std::span<uint8_t> data, uint64_t offset)
{
    if (!IsAttached(file) || offset >= file->size)
    {
        return 0;
    }
    data = data.first(static_cast<size_t>(std::min<uint64_t>(data.size(), file->size - offset)));
    size_t done = 0;
    while (done < data.size())
    {
        const uint64_t position = offset + done;
        auto block = file->blocks.lower_bound(position / BlockSize);
        size_t count = data.size() - done;
        if (block != file->blocks.end() && block->first == position / BlockSize)
        {
            const uint64_t inside = position % BlockSize;
            count = static_cast<size_t>(std::min<uint64_t>(count, BlockSize - inside));
            std::memcpy(data.data() + done, block->second.bytes.get() + inside, count);
            done += count;
            continue;
        }
        if (block != file->blocks.end())
        {
            count = static_cast<size_t>(std::min<uint64_t>(count, block->first * BlockSize - position));
        }
        const std::span<uint8_t> part = data.subspan(done, count);
        const size_t from_host = position < file->kept ? static_cast<size_t>(std::min<uint64_t>(count, file->kept - position)) : 0;
        if (from_host != 0 && !ReadHost(*file, part.first(from_host), position))
        {
            return done;
        }
        std::memset(part.data() + from_host, 0, count - from_host);
        done += count;
    }
    return done;
}

size_t SaveTransaction::Write(const NodePtr & file, std::span<const uint8_t> data, uint64_t offset)
{
    if (!IsAttached(file) || data.empty() || offset > static_cast<uint64_t>(INT64_MAX) - data.size())
    {
        return 0;
    }
    size_t done = 0;
    while (done < data.size())
    {
        const uint64_t position = offset + done;
        const uint64_t begin = position / BlockSize * BlockSize;
        const uint64_t inside = position - begin;
        const size_t count = static_cast<size_t>(std::min<uint64_t>(data.size() - done, BlockSize - inside));
        auto block = file->blocks.find(position / BlockSize);
        if (block == file->blocks.end())
        {
            if (m_memory >= MaxMemory)
            {
                LOG_ERROR(Service_FS, "Save {} has too many changes without a commit", m_path);
                break;
            }
            std::unique_ptr<uint8_t[]> bytes = std::make_unique<uint8_t[]>(BlockSize);
            const uint64_t from_host = file->kept > begin ? std::min(BlockSize, file->kept - begin) : 0;
            const bool replaces_all = inside == 0 && count >= from_host;
            if (!replaces_all && !ReadHost(*file, {bytes.get(), static_cast<size_t>(from_host)}, begin))
            {
                break;
            }
            block = file->blocks.emplace(position / BlockSize, Block{std::move(bytes)}).first;
            m_memory += BlockSize;
        }
        std::memcpy(block->second.bytes.get() + inside, data.data() + done, count);
        block->second.committed = false;
        done += count;
    }
    if (done != 0)
    {
        file->size = std::max(file->size, offset + done);
        Touch(*file);
    }
    return done;
}

bool SaveTransaction::Resize(const NodePtr & file, uint64_t size)
{
    if (!IsAttached(file) || size > static_cast<uint64_t>(INT64_MAX))
    {
        return false;
    }
    if (size < file->size)
    {
        auto block = file->blocks.lower_bound(size / BlockSize);
        if (block != file->blocks.end() && block->first == size / BlockSize && size % BlockSize != 0)
        {
            std::memset(block->second.bytes.get() + size % BlockSize, 0, static_cast<size_t>(BlockSize - size % BlockSize));
            ++block;
        }
        while (block != file->blocks.end())
        {
            block = file->blocks.erase(block);
            m_memory -= BlockSize;
        }
        file->kept = std::min(file->kept, size);
        if (file->committed)
        {
            file->committed->kept = std::min(file->committed->kept, size);
        }
    }
    if (size != file->size)
    {
        file->size = size;
        Touch(*file);
    }
    return true;
}

void SaveTransaction::DropBlocks(SaveNode & file)
{
    m_memory -= file.blocks.size() * BlockSize;
    file.blocks.clear();
}

// The host file it comes from is about to change or go away.
bool SaveTransaction::KeepInMemory(const NodePtr & file)
{
    for (uint64_t begin = 0; begin < file->kept; begin += BlockSize)
    {
        if (file->blocks.contains(begin / BlockSize))
        {
            continue;
        }
        std::unique_ptr<uint8_t[]> bytes = std::make_unique<uint8_t[]>(BlockSize);
        if (!ReadHost(*file, {bytes.get(), static_cast<size_t>(std::min(BlockSize, file->kept - begin))}, begin))
        {
            return false;
        }
        file->blocks.emplace(begin / BlockSize, Block{std::move(bytes)});
        m_memory += BlockSize;
    }
    file->reader.reset();
    file->base.reset();
    file->base_size = 0;
    file->kept = 0;
    return true;
}

template <typename Visitor>
void SaveTransaction::Visit(const NodePtr & directory, const std::string & prefix, const Visitor & visitor) const
{
    for (const auto & [key, node] : directory->children)
    {
        const std::string path = Join(prefix, node->name);
        visitor(node, path);
        Visit(node, path, visitor);
    }
}

void SaveChange::Serialize(Common::StateArchive & ar)
{
    ar(kind, path, data);
}

std::vector<SaveChange> SaveTransaction::Changes()
{
    std::vector<SaveChange> changes;
    HostPaths current;
    Visit(m_root, {}, [&](const NodePtr & node, const std::string & path) { current.emplace(Fold(path), HostEntry{path, node->is_directory}); });
    // What is in a directory goes before it.
    for (const auto & [key, committed] : std::views::reverse(m_committed_paths))
    {
        const HostPaths::const_iterator now = current.find(key);
        if (now == current.end() || now->second.is_directory != committed.is_directory)
        {
            changes.push_back({committed.is_directory ? SaveChange::Kind::RemovedDirectory : SaveChange::Kind::RemovedFile, committed.path, {}});
        }
    }
    uint64_t size = 0;
    Visit(m_root, {}, [&](const NodePtr & node, const std::string & path) {
        if (node->is_directory)
        {
            const HostPaths::const_iterator committed = m_committed_paths.find(Fold(path));
            if (committed == m_committed_paths.end() || !committed->second.is_directory)
            {
                changes.push_back({SaveChange::Kind::Directory, path, {}});
            }
            return;
        }
        const std::optional<std::string> committed = node->committed ? std::optional(node->committed->path) : node->base;
        if (!node->changed && committed == path && m_committed_paths.contains(Fold(path)))
        {
            return;
        }
        size += node->size;
        if (size > MaxMemory)
        {
            throw Common::StateError("The game has too many changes in its save data");
        }
        SaveChange & change = changes.emplace_back(SaveChange{SaveChange::Kind::File, path, std::vector<uint8_t>(static_cast<size_t>(node->size))});
        if (Read(node, change.data, 0) != change.data.size())
        {
            throw Common::StateError("The save data of the game cannot be read");
        }
    });
    return changes;
}

// The game may have committed more since the state was saved. That stays: only the files that the state names
// are replaced, and only they and the empty directories that it names are removed.
bool SaveTransaction::Change(const std::vector<SaveChange> & changes)
{
    return std::ranges::all_of(changes, [this](const SaveChange & change) {
        const size_t name_start = change.path.rfind('/') + 1;
        const std::string_view name = std::string_view(change.path).substr(name_start);
        const NodePtr old = Find(m_root, change.path);
        const bool is_directory = change.kind == SaveChange::Kind::RemovedDirectory || change.kind == SaveChange::Kind::Directory;
        if (change.kind == SaveChange::Kind::RemovedFile || change.kind == SaveChange::Kind::RemovedDirectory)
        {
            if (old && old != m_root)
            {
                Remove(old->parent.lock(), old->name, is_directory, false);
            }
            return true;
        }
        if (name.empty())
        {
            return false;
        }
        // What the state replaced was removed above. So what is in the way is newer.
        if ((old && old->is_directory != is_directory) || IsInFile(change.path))
        {
            LOG_WARNING(Service_FS, "Save {} has something newer in the place of {}, which the save state has", m_path, change.path);
            return true;
        }
        const NodePtr parent = AddDirectory(m_root, std::string_view(change.path).substr(0, name_start));
        if (is_directory)
        {
            return parent && AddDirectory(parent, name) != nullptr;
        }
        const NodePtr file = parent ? AddFile(parent, name) : nullptr;
        return file && Write(file, change.data, 0) == change.data.size();
    });
}

bool SaveTransaction::Prepare()
{
    if (!m_dirty)
    {
        return false;
    }
    Visit(m_root, {}, [this](const NodePtr & node, const std::string & path) {
        if (node->base && Fold(*node->base) != Fold(path) && !KeepInMemory(node))
        {
            throw std::runtime_error("Could not read " + *node->base);
        }
    });
    return true;
}

void SaveTransaction::WriteTo(SaveJournalWriter & journal)
{
    HostPaths current;
    Visit(m_root, {}, [&](const NodePtr & node, const std::string & path) { current.emplace(Fold(path), HostEntry{path, node->is_directory}); });

    journal.AddSave(m_path);
    std::set<std::string, std::less<>> erased;
    for (const auto & [key, host] : m_host_paths)
    {
        const auto now = current.find(key);
        if (now != current.end() && now->second.is_directory == host.is_directory)
        {
            continue;
        }
        if (host.is_directory)
        {
            erased.insert(key);
        }
        // A directory goes with what is in it.
        const size_t parent = key.rfind('/');
        if (parent != std::string::npos && erased.contains(std::string_view(key).substr(0, parent)))
        {
            continue;
        }
        if (host.is_directory)
        {
            journal.EraseDirectory(Join(m_path, host.path));
        }
        else
        {
            journal.EraseFile(Join(m_path, host.path));
        }
    }

    Visit(m_root, {}, [&](const NodePtr & node, const std::string & path) {
        if (node->is_directory)
        {
            // Not m_host_paths: an earlier journal may erase it.
            const auto committed = m_committed_paths.find(Fold(path));
            if (committed == m_committed_paths.end() || !committed->second.is_directory)
            {
                journal.MakeDirectory(Join(m_path, path));
            }
            return;
        }
        if (!node->in_journal && node->base && node->blocks.empty() && node->kept == node->base_size && node->size == node->base_size)
        {
            return;
        }
        node->in_journal = true;
        journal.WriteFile(Join(m_path, path), node->kept, node->size);
        for (const auto & [index, block] : node->blocks)
        {
            const uint64_t offset = index * BlockSize;
            journal.WriteData(offset, {block.bytes.get(), static_cast<size_t>(std::min(BlockSize, node->size - offset))});
        }
    });
}

void SaveTransaction::Committed(uint64_t commit)
{
    m_committed_paths.clear();
    Visit(m_root, {}, [this](const NodePtr & node, const std::string & path) {
        m_committed_paths.emplace(Fold(path), HostEntry{path, node->is_directory});
        node->changed = false;
        if (!node->is_directory)
        {
            node->committed = SaveNode::CommittedFile{path, node->size, node->size};
            for (auto & [index, block] : node->blocks)
            {
                block.committed = true;
            }
        }
    });
    for (const auto & [key, entry] : m_committed_paths)
    {
        m_host_paths.insert_or_assign(key, entry);
    }
    m_commit = commit;
    m_dirty = false;
}

void SaveTransaction::Applied()
{
    m_host_paths = m_committed_paths;
    Visit(m_root, {}, [this](const NodePtr & node, const std::string &) {
        if (!node->changed)
        {
            node->modified = 0;
        }
        if (!node->committed)
        {
            return;
        }
        node->reader.reset();
        m_memory -= BlockSize * std::erase_if(node->blocks, [](const auto & block) { return block.second.committed; });
        node->base = std::move(node->committed->path);
        node->base_size = node->committed->size;
        node->kept = node->committed->kept;
        node->committed.reset();
        node->in_journal = false;
    });
}

void SaveTransaction::Lost()
{
    Visit(m_root, {}, [](const NodePtr & node, const std::string &) { node->committed.reset(); });
    m_committed_paths.clear();
    m_dirty = true;
}

namespace
{
// Weak: the thread must have ended before the module is unloaded.
struct Registry
{
    std::mutex mutex;
    std::map<fs::path, std::weak_ptr<SaveStore>> stores;
};

Registry & Known()
{
    static Registry known;
    return known;
}

std::vector<std::shared_ptr<SaveStore>> KnownStores()
{
    std::vector<std::shared_ptr<SaveStore>> stores;
    std::scoped_lock lock(Known().mutex);
    for (const auto & [root, known] : Known().stores)
    {
        if (std::shared_ptr<SaveStore> store = known.lock())
        {
            stores.push_back(std::move(store));
        }
    }
    return stores;
}
} // namespace

void SaveStore::SerializeAllChanges(Common::StateArchive & ar)
{
    const std::vector<std::shared_ptr<SaveStore>> stores = KnownStores();
    ar.Expect(stores.size(), "folders of the save data");
    for (const std::shared_ptr<SaveStore> & store : stores)
    {
        store->SerializeChanges(ar);
    }
}

void SaveStore::ForgetAllChanges()
{
    for (const std::shared_ptr<SaveStore> & store : KnownStores())
    {
        store->ForgetChanges();
    }
}

void SaveStore::SerializeChanges(Common::StateArchive & ar)
{
    std::map<std::string, std::vector<SaveChange>, std::less<>> changes;
    std::scoped_lock lock(m_mutex);
    if (ar.IsSaving())
    {
        for (const auto & [path, open] : m_open)
        {
            const std::shared_ptr<SaveTransaction> save = open.lock();
            // Without a user its changes are dropped.
            if (!save || save->m_use.expired())
            {
                continue;
            }
            std::scoped_lock save_lock(save->m_mutex);
            if (save->m_dirty)
            {
                changes.emplace(path, save->Changes());
            }
        }
    }
    ar(changes);
    if (ar.IsLoading())
    {
        m_loaded_changes = std::move(changes);
    }
}

void SaveStore::ForgetChanges()
{
    std::scoped_lock lock(m_mutex);
    m_loaded_changes.clear();
}

std::shared_ptr<SaveStore> SaveStore::Get(const fs::path & root)
{
    std::scoped_lock lock(Known().mutex);
    std::weak_ptr<SaveStore> & known = Known().stores[root.lexically_normal()];
    std::shared_ptr<SaveStore> store = known.lock();
    if (!store)
    {
        store = std::make_shared<SaveStore>(root, true);
        known = store;
    }
    return store;
}

SaveStore::SaveStore(fs::path root, bool background) :
    m_root(std::move(root)),
    m_journals(m_root / "nxemu_save_journal"),
    m_backups(m_root / "nxemu_save_backups"),
    m_background(background)
{
}

SaveStore::~SaveStore()
{
    if (m_worker.joinable())
    {
        {
            std::scoped_lock lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_one();
        m_worker.join();
    }
}

void SaveStore::Work()
{
    std::unique_lock lock(m_mutex);
    while (true)
    {
        m_wake.wait(lock, [this] { return m_has_work || m_stop; });
        if (!m_has_work)
        {
            return;
        }
        m_has_work = false;
        lock.unlock();
        ApplyCommits();
        lock.lock();
    }
}

void SaveStore::Recover()
{
    ApplyCommits();
}

void SaveStore::ApplyCommits()
{
    std::scoped_lock lock(m_apply_mutex);
    Apply();
}

std::shared_ptr<void> SaveStore::LockJournals()
{
    // The two threads share it.
    std::shared_ptr<void> lock = m_process_lock.lock();
    if (!lock)
    {
        lock = LockSaveJournals(m_journals);
        m_process_lock = lock;
    }
    return lock;
}

// A replay and CompressSave write to a file of the same name in the save.
class SaveStore::HostFilesLock
{
public:
    explicit HostFilesLock(SaveStore & store) :
        m_store(store)
    {
        std::scoped_lock lock(m_store.m_mutex);
        fs::create_directories(m_store.m_journals);
        m_lock = m_store.LockJournals();
    }

    ~HostFilesLock()
    {
        std::scoped_lock lock(m_store.m_mutex);
        m_lock.reset();
    }

    HostFilesLock(const HostFilesLock &) = delete;
    HostFilesLock & operator=(const HostFilesLock &) = delete;

private:
    SaveStore & m_store;
    std::shared_ptr<void> m_lock;
};

std::optional<SaveReplayResult> SaveStore::Apply()
{
    std::optional<SaveReplayResult> result;
    std::set<std::shared_ptr<SaveTransaction>> waiting;
    std::shared_ptr<void> process_lock;
    uint64_t last_commit = 0;
    try
    {
        {
            std::scoped_lock lock(m_mutex);
            waiting = m_waiting;
            last_commit = m_commits;
            if (!HasSaveJournals(m_journals) && waiting.empty())
            {
                return SaveReplayResult{};
            }
            process_lock = LockJournals();
        }
        result = ReplaySaveJournals(m_journals, m_root, [this](const std::string & save, const fs::path & staging, const fs::path & target) {
            ReplaceHostFile(save, staging, target);
        });
    }
    catch (const std::exception & error)
    {
        LOG_ERROR(Service_FS, "Could not apply the last save commits, it will be tried again: {}", error.what());
    }

    std::scoped_lock lock(m_mutex);
    process_lock.reset();
    m_tried = last_commit;
    for (const std::shared_ptr<SaveTransaction> & save : waiting)
    {
        std::scoped_lock save_lock(save->m_mutex);
        // With a newer commit it is not known if that one was applied too.
        if (!result || result->blocked.contains(save->m_path) || save->m_commit > last_commit)
        {
            continue;
        }
        if (result->damaged)
        {
            save->Lost();
        }
        else
        {
            save->Applied();
        }
        m_waiting.erase(save);
    }
    return result;
}

VirtualDir SaveStore::Root(const std::shared_ptr<SaveTransaction> & save)
{
    std::shared_ptr<SaveTransaction::Use> use = save->m_use.lock();
    if (!use)
    {
        if (const std::map<std::string, std::vector<SaveChange>, std::less<>>::node_type loaded = m_loaded_changes.extract(save->m_path))
        {
            std::scoped_lock lock(save->m_mutex);
            if (!save->Change(loaded.mapped()))
            {
                LOG_ERROR(Service_FS, "Save {} cannot get the changes of the save state", save->m_path);
                return nullptr;
            }
        }
        use = std::make_shared<SaveTransaction::Use>(SaveTransaction::Use{shared_from_this(), save});
        save->m_use = use;
    }
    return std::make_shared<SaveDirectory>(std::shared_ptr<SaveTransaction>(use, save.get()), save->m_root);
}

VirtualDir SaveStore::OpenAgain(std::string_view path)
{
    std::erase_if(m_open, [](const auto & save) { return save.second.expired(); });
    const auto open = m_open.find(path);
    const std::shared_ptr<SaveTransaction> save = open == m_open.end() ? nullptr : open->second.lock();
    if (!save)
    {
        return nullptr;
    }
    if (save->m_use.expired())
    {
        std::scoped_lock lock(save->m_mutex);
        if (save->m_dirty)
        {
            // Its last user closed it without a commit.
            return nullptr;
        }
    }
    return Root(save);
}

VirtualDir SaveStore::Open(std::string_view path, const VirtualDir & host)
{
    {
        std::scoped_lock lock(m_mutex);
        if (VirtualDir directory = OpenAgain(path))
        {
            return directory;
        }
    }
    std::scoped_lock apply_lock(m_apply_mutex);
    const std::optional<SaveReplayResult> result = Apply();
    std::scoped_lock lock(m_mutex);
    if (VirtualDir directory = OpenAgain(path))
    {
        return directory;
    }
    if (!result || result->blocked.contains(path))
    {
        LOG_ERROR(Service_FS, "Save {} waits for a commit that cannot be applied", path);
        return nullptr;
    }
    try
    {
        const std::shared_ptr<SaveTransaction> save = std::make_shared<SaveTransaction>(*this, std::string(path), host);
        m_open.insert_or_assign(std::string(path), save);
        return Root(save);
    }
    catch (const std::exception & error)
    {
        LOG_ERROR(Service_FS, "Could not open save {}: {}", path, error.what());
        return nullptr;
    }
}

bool SaveStore::Commit(std::span<const std::shared_ptr<SaveTransaction>> saves)
{
    // The journals that wait take space, and each has the changes of those before it.
    constexpr uint64_t MaxWaiting = 4;
    bool wait = false;
    {
        std::scoped_lock lock(m_mutex);
        // The same save may be there twice.
        const std::set<std::shared_ptr<SaveTransaction>> unique(saves.begin(), saves.end());
        std::vector<std::unique_lock<std::mutex>> save_locks;
        for (const std::shared_ptr<SaveTransaction> & save : unique)
        {
            save_locks.emplace_back(save->m_mutex);
        }

        std::vector<SaveTransaction *> changed;
        try
        {
            for (const std::shared_ptr<SaveTransaction> & save : unique)
            {
                if (save->Prepare())
                {
                    changed.push_back(save.get());
                }
            }
            if (!changed.empty())
            {
                fs::create_directories(m_journals);
                const std::shared_ptr<void> process_lock = LockJournals();
                SaveJournalWriter journal(m_journals);
                for (SaveTransaction * const save : changed)
                {
                    save->WriteTo(journal);
                }
                journal.Finish();
            }
        }
        catch (const std::exception & error)
        {
            LOG_ERROR(Service_FS, "Could not commit save data: {}", error.what());
            return false;
        }

        // From here on it is committed, whatever happens to the host files.
        if (!changed.empty())
        {
            ++m_commits;
            for (SaveTransaction * const save : changed)
            {
                save->Committed(m_commits);
                m_waiting.insert(save->shared_from_this());
            }
        }
        if (m_waiting.empty() || !m_background)
        {
            return true;
        }
        wait = m_commits - m_tried > MaxWaiting;
        if (!wait)
        {
            if (!m_worker.joinable())
            {
                m_worker = std::thread(&SaveStore::Work, this);
            }
            m_has_work = true;
        }
    }
    if (wait)
    {
        ApplyCommits();
    }
    else
    {
        m_wake.notify_one();
    }
    return true;
}

fs::path SaveStore::HostPath(std::string_view path) const
{
    return m_root / fs::path{Common::FS::ToU8String(path)};
}

fs::path SaveStore::BackupDirectory(std::string_view path) const
{
    return m_backups / fs::path{Common::FS::ToU8String(path)};
}

void SaveStore::ReplaceHostFile(const std::string & save, const fs::path & staging, const fs::path & target)
{
    std::shared_ptr<SaveTransaction> transaction;
    {
        std::scoped_lock lock(m_mutex);
        const std::map<std::string, std::weak_ptr<SaveTransaction>, std::less<>>::iterator open = m_open.find(save);
        transaction = open == m_open.end() ? nullptr : open->second.lock();
    }
    if (!transaction)
    {
        fs::rename(staging, target);
        return;
    }
    // The guest reads the same bytes from the old file and the new: those that changed are in memory.
    std::scoped_lock save_lock(transaction->m_mutex);
    transaction->CloseReaders(*transaction->m_root);
    fs::rename(staging, target);
}

bool SaveStore::IsOpen(std::string_view path)
{
    std::scoped_lock lock(m_mutex);
    const std::map<std::string, std::weak_ptr<SaveTransaction>, std::less<>>::iterator open = m_open.find(path);
    return open != m_open.end() && !open->second.expired();
}

void SaveStore::Prepare(std::string_view path)
{
    if (!IsCompressedSave(path))
    {
        return;
    }
    std::scoped_lock apply_lock(m_apply_mutex);
    try
    {
        const HostFilesLock host_files_lock(*this);
        const std::optional<SaveReplayResult> result = Apply();
        if (!result || result->blocked.contains(path) || IsOpen(path))
        {
            return;
        }
        // In this order: a file is only touched once there is a copy that every emulator can read.
        BackUpSave(HostPath(path), BackupDirectory(path));
        CompressSave(HostPath(path));
    }
    catch (const std::exception & error)
    {
        LOG_ERROR(Service_FS, "Could not copy or compress save {}: {}", path, error.what());
    }
}

std::vector<SaveBackup> SaveStore::Backups(std::string_view path) const
{
    std::vector<SaveBackup> backups = ListSaveBackups(BackupDirectory(path));
    for (SaveBackup & backup : backups)
    {
        backup.save = path;
    }
    return backups;
}

std::vector<SaveBackup> SaveStore::GameBackups(uint64_t program_id, const uint8_t * user) const
{
    // The paths that SaveDataFactory::GetFullPath makes.
    const std::string title = fmt::format("{:016X}", program_id);
    const std::string new_title = fmt::format("{:016X}/0", program_id & ~uint64_t{0xFF});
    const std::string users = fmt::format("user/save/{:016X}", 0);
    const std::string new_users = "user/save/account";
    const std::string shared = fmt::format("{:032X}", 0);
    std::set<std::string> saves{Join("user/save/device", new_title), Join(Join(users, shared), title)};
    if (user != nullptr)
    {
        Common::UUID uuid;
        std::copy_n(user, uuid.uuid.size(), uuid.uuid.begin());
        std::array<uint64_t, 2> id{};
        std::memcpy(id.data(), user, sizeof(id));
        saves.insert(Join(Join(new_users, uuid.RawString()), new_title));
        saves.insert(Join(Join(users, fmt::format("{:016X}{:016X}", id[1], id[0])), title));
    }
    else
    {
        for (const auto & [directory, game] : {std::pair{new_users, new_title}, std::pair{users, title}})
        {
            std::error_code error;
            for (fs::directory_iterator it(BackupDirectory(directory), error), end; !error && it != end; it.increment(error))
            {
                saves.insert(Join(Join(directory, Common::FS::PathToUTF8String(it->path().filename())), game));
            }
        }
    }
    std::vector<SaveBackup> backups;
    for (const std::string & save : saves)
    {
        std::vector<SaveBackup> copies = Backups(save);
        std::move(copies.begin(), copies.end(), std::back_inserter(backups));
    }
    std::stable_sort(backups.begin(), backups.end(), [](const SaveBackup & a, const SaveBackup & b) { return a.time > b.time; });
    return backups;
}

bool SaveStore::Export(std::string_view path, const fs::path & zip)
{
    std::scoped_lock apply_lock(m_apply_mutex);
    try
    {
        const HostFilesLock host_files_lock(*this);
        const std::optional<SaveReplayResult> result = Apply();
        if (!IsCompressedSave(path) || !result || result->blocked.contains(path))
        {
            return false;
        }
        WriteSaveZip(HostPath(path), zip);
        return true;
    }
    catch (const std::exception & error)
    {
        LOG_ERROR(Service_FS, "Could not export save {}: {}", path, error.what());
        return false;
    }
}

bool SaveStore::Restore(std::string_view path, std::string_view backup)
{
    std::scoped_lock apply_lock(m_apply_mutex);
    const fs::path save = HostPath(path);
    try
    {
        const HostFilesLock host_files_lock(*this);
        const std::optional<SaveReplayResult> result = Apply();
        if (!IsCompressedSave(path) || !result || result->blocked.contains(path) || IsOpen(path))
        {
            return false;
        }
        // Read before the copy of the save as it is now: that one may take the place of the oldest.
        SaveZipReader zip(BackupDirectory(path) / fs::path{Common::FS::ToU8String(backup)});
        fs::create_directories(save);
        try
        {
            BackUpSave(save, BackupDirectory(path));
        }
        catch (const DamagedSaveFile & error)
        {
            // This may be why it is restored. After an error of the disk it stays: it may well be whole.
            LOG_WARNING(Service_FS, "The files of save {} are put aside as they are: {}", path, error.what());
            SetAsideSave(save, BackupDirectory(path));
        }

        std::scoped_lock lock(m_mutex);
        fs::create_directories(m_journals);
        const std::shared_ptr<void> process_lock = LockJournals();
        SaveJournalWriter journal(m_journals);
        journal.AddSave(path);
        for (const fs::directory_entry & entry : fs::directory_iterator(save))
        {
            const std::string name = Common::FS::PathToUTF8String(entry.path().filename());
            if (entry.is_directory())
            {
                journal.EraseDirectory(Join(path, name));
            }
            else if (name != GetSaveDataSizeFileName())
            {
                journal.EraseFile(Join(path, name));
            }
        }
        zip.Read(
            [&](const std::string & relative, bool is_directory, uint64_t size) {
                for (size_t end = relative.find('/'); end != std::string::npos; end = relative.find('/', end + 1))
                {
                    if (!IsSavePath(save, std::string_view(relative).substr(0, end), true))
                    {
                        throw std::runtime_error("Name not possible here: " + relative);
                    }
                }
                if (!IsSavePath(save, relative, is_directory))
                {
                    throw std::runtime_error("Name not possible here: " + relative);
                }
                const std::string target = Join(path, relative);
                if (is_directory)
                {
                    journal.MakeDirectory(target);
                    return;
                }
                if (const size_t slash = relative.rfind('/'); slash != std::string::npos)
                {
                    journal.MakeDirectory(Join(path, relative.substr(0, slash)));
                }
                journal.WriteFile(target, 0, size);
            },
            [&](uint64_t offset, std::span<const uint8_t> data) { journal.WriteData(offset, data); });
        journal.Finish();
    }
    catch (const std::exception & error)
    {
        LOG_ERROR(Service_FS, "Could not restore save {}: {}", path, error.what());
        return false;
    }
    // From here on it is restored, now or at the next start.
    Apply();
    return true;
}

bool CommitSaves(std::span<const VirtualDir> directories)
{
    std::vector<std::shared_ptr<SaveTransaction>> saves;
    SaveStore * store = nullptr;
    for (const VirtualDir & directory : directories)
    {
        const std::shared_ptr<SaveTransaction> save = directory ? directory->GetSaveTransaction() : nullptr;
        if (save)
        {
            store = &save->Store();
            saves.push_back(save);
        }
    }
    return !store || store->Commit(saves);
}

} // namespace FileSys
