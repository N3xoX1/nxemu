// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/file_sys/save_journal.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#include "common/cityhash.h"
#include "common/durable_file.h"
#include "core/file_sys/save_file.h"
#include "module_common/log.h"
#include "yuzu_common/fs/file.h"
#include "yuzu_common/fs/fs_util.h"

namespace FileSys
{

namespace
{

namespace fs = std::filesystem;
using Common::FS::FileAccessMode;
using Common::FS::FileShareFlag;
using Common::FS::FileType;
using Common::FS::IOFile;

constexpr std::array<char, 8> Magic{'N', 'X', 'S', 'A', 'V', 'E', '0', '1'};
constexpr std::string_view Extension = ".journal";
constexpr size_t MaxPathSize = 0x1000;
constexpr size_t MaxDataSize = 0x100000;

enum class RecordKind : uint32_t
{
    Save = 1,
    EraseFile = 2,
    EraseDirectory = 3,
    MakeDirectory = 4,
    File = 5, // first: bytes kept, second: size
    Data = 6, // first: offset, second: byte count. The bytes follow.
    End = 7,  // first: hash of all that is before
};

struct RecordHeader
{
    RecordKind kind;
    uint32_t path_size;
    uint64_t first;
    uint64_t second;
};
static_assert(sizeof(RecordHeader) == 24);

struct Record
{
    RecordHeader header{};
    std::string path;
    std::vector<uint8_t> data;
};

void Step()
{
    if (save_journal_step != nullptr)
    {
        save_journal_step();
    }
}

uint64_t Hash(const void * data, size_t size, uint64_t seed)
{
    return size == 0 ? seed : Common::CityHash64WithSeed(static_cast<const char *>(data), size, seed);
}

fs::path HostPath(const fs::path & root, std::string_view path)
{
    return root / fs::path{Common::FS::ToU8String(path)};
}

// The file is ours, but a damaged one must not reach files outside of the saves.
bool IsInside(std::string_view path, std::string_view save)
{
    if (!path.starts_with(save) || (path.size() > save.size() && path[save.size()] != '/'))
    {
        return false;
    }
    const fs::path relative{Common::FS::ToU8String(path)};
    return !relative.empty() && relative.is_relative() && !relative.has_root_name() &&
           std::none_of(relative.begin(), relative.end(), [](const fs::path & part) { return part == ".."; });
}

class SaveJournalReader
{
public:
    explicit SaveJournalReader(const fs::path & path) :
        m_file(path, FileAccessMode::Read, FileType::BinaryFile, FileShareFlag::ShareReadWrite)
    {
        if (!m_file.IsOpen())
        {
            // It may well be whole.
            throw std::runtime_error("Open " + Common::FS::PathToUTF8String(path));
        }
        std::array<char, Magic.size()> magic{};
        if (!Read(magic.data(), magic.size()) || magic != Magic)
        {
            m_failed = true;
        }
    }

    // False at the end and on an error.
    bool Next(Record & record)
    {
        const uint64_t hash = m_hash;
        if (m_failed || m_ended || !Read(&record.header, sizeof(record.header)))
        {
            m_failed = !m_ended;
            return false;
        }
        const RecordHeader & header = record.header;
        const uint64_t data_size = header.kind == RecordKind::Data ? header.second : 0;
        if (header.kind < RecordKind::Save || header.kind > RecordKind::End || header.path_size > MaxPathSize || data_size > MaxDataSize)
        {
            m_failed = true;
            return false;
        }
        if (header.kind == RecordKind::End)
        {
            m_ended = header.path_size == 0 && header.first == hash;
            m_failed = !m_ended;
            return false;
        }
        record.path.resize(header.path_size);
        record.data.resize(static_cast<size_t>(data_size));
        m_failed = !Read(record.path.data(), record.path.size()) || !Read(record.data.data(), record.data.size());
        return !m_failed;
    }

    // Every record was read and they are those that were written.
    bool Complete() const
    {
        return m_ended;
    }

private:
    bool Read(void * data, size_t size)
    {
        if (m_file.ReadSpan(std::span{static_cast<uint8_t *>(data), size}) != size)
        {
            return false;
        }
        m_hash = Hash(data, size, m_hash);
        return true;
    }

    IOFile m_file;
    uint64_t m_hash = 0;
    bool m_failed = false;
    bool m_ended = false;
};

// False if the journal cannot be trusted. Nothing is changed.
bool Check(const fs::path & path, std::vector<std::string> & saves)
{
    SaveJournalReader reader(path);
    Record record;
    uint64_t file_size = 0;
    bool in_file = false;
    while (reader.Next(record))
    {
        const RecordHeader & header = record.header;
        if (header.kind == RecordKind::Save)
        {
            saves.push_back(record.path);
        }
        if (header.kind == RecordKind::Data)
        {
            if (!in_file || header.first > file_size || header.second > file_size - header.first)
            {
                return false;
            }
            continue;
        }
        if (saves.empty() || !IsInside(record.path, saves.back()))
        {
            return false;
        }
        in_file = header.kind == RecordKind::File;
        if (in_file)
        {
            file_size = header.second;
            if (header.first > file_size)
            {
                return false;
            }
        }
    }
    return reader.Complete();
}

[[noreturn]] void Fail(const char * operation, const fs::path & path)
{
    throw std::runtime_error(std::string(operation) + " " + Common::FS::PathToUTF8String(path));
}

void SyncDirectory([[maybe_unused]] const fs::path & path)
{
#ifndef _WIN32
    const int directory = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory >= 0)
    {
        (void)::fsync(directory);
        ::close(directory);
    }
#endif
}

// After a power cut a part of a save in the host files needs the whole journal.
void SyncJournal(const fs::path & path)
{
    IOFile file(path, FileAccessMode::Append, FileType::BinaryFile, FileShareFlag::ShareReadWrite);
    if (!file.IsOpen() || !file.Commit())
    {
        Fail("Flush", path);
    }
    SyncDirectory(path.parent_path());
}

class SaveJournalReplay
{
public:
    SaveJournalReplay(const fs::path & root, const ReplaceSaveFile & replace) :
        m_root(root),
        m_replace(replace)
    {
    }

    void Apply(const fs::path & journal)
    {
        SaveJournalReader reader(journal);
        Record record;
        bool skip = false;
        while (reader.Next(record))
        {
            if (record.header.kind == RecordKind::Save)
            {
                CloseFile();
                m_save = record.path;
                // Its owner deleted the whole save since.
                skip = !fs::is_directory(HostPath(m_root, record.path));
            }
            else if (!skip)
            {
                ApplyRecord(record);
            }
        }
        CloseFile();
        if (!reader.Complete())
        {
            Fail("Read", journal);
        }
        // Created and removed names are only on disk once their directory is.
        for (const fs::path & directory : m_directories)
        {
            SyncDirectory(directory);
        }
    }

private:
    void ApplyRecord(const Record & record)
    {
        const RecordHeader & header = record.header;
        if (header.kind == RecordKind::Data)
        {
            Step();
            if (m_writer)
            {
                m_writer->Write(header.first, record.data);
                return;
            }
            if (!m_file.Seek(static_cast<int64_t>(header.first)) ||
                m_file.WriteSpan(std::span<const uint8_t>{record.data}) != record.data.size())
            {
                Fail("Write", m_file.GetPath());
            }
            return;
        }

        CloseFile();
        Step();
        const fs::path path = HostPath(m_root, record.path);
        switch (header.kind)
        {
        case RecordKind::EraseFile:
            if (fs::is_regular_file(path))
            {
                MakeWritable(path);
                fs::remove(path);
            }
            break;
        case RecordKind::EraseDirectory:
            if (fs::is_directory(path))
            {
                fs::remove_all(path);
            }
            break;
        case RecordKind::MakeDirectory:
            fs::create_directories(path);
            break;
        case RecordKind::File:
            OpenFile(path, header.first, header.second);
            break;
        default:
            break;
        }
        m_directories.insert(path.parent_path());
    }

    static void MakeWritable(const fs::path & path)
    {
        std::error_code ignored;
        fs::permissions(path, fs::perms::owner_write, fs::perm_options::add, ignored);
    }

    void OpenFile(const fs::path & path, uint64_t keep, uint64_t size)
    {
        if (fs::exists(path))
        {
            MakeWritable(path);
        }
        // As a whole, for a compressed file cannot be changed in place.
        if (IsCompressedSave(m_save))
        {
            m_writer.emplace(path, keep, size);
            m_target = path;
            return;
        }
        if (!fs::exists(path))
        {
            const IOFile created(path, FileAccessMode::Write);
        }
        m_file.Open(path, FileAccessMode::ReadWrite);
        if (!m_file.IsOpen())
        {
            Fail("Open", path);
        }
        // Through `keep`: the bytes from there to `size` must read as zero.
        const uint64_t current = m_file.GetSize();
        if ((current > keep && !m_file.SetSize(keep)) || (std::min(current, keep) != size && !m_file.SetSize(size)))
        {
            Fail("Resize", path);
        }
    }

    void CloseFile()
    {
        if (m_writer)
        {
            Step();
            const fs::path & staging = m_writer->Finish();
            Step();
            m_replace(m_save, staging, m_target);
            m_writer.reset();
            return;
        }
        if (!m_file.IsOpen())
        {
            return;
        }
        Step();
        const bool written = m_file.Commit();
        const fs::path path = m_file.GetPath();
        m_file.Close();
        if (!written)
        {
            Fail("Flush", path);
        }
    }

    const fs::path m_root;
    const ReplaceSaveFile & m_replace;
    std::string m_save;
    IOFile m_file;
    // In its place for a file that is compressed.
    std::optional<SaveFileWriter> m_writer;
    fs::path m_target;
    std::set<fs::path> m_directories;
};

std::vector<fs::path> ListJournals(const fs::path & directory)
{
    std::vector<fs::path> journals;
    if (fs::exists(directory))
    {
        for (const fs::directory_entry & entry : fs::directory_iterator(directory))
        {
            if (entry.path().extension() == Extension)
            {
                journals.push_back(entry.path());
            }
        }
    }
    // The names have a fixed width.
    std::sort(journals.begin(), journals.end());
    return journals;
}

} // namespace

SaveJournalWriter::SaveJournalWriter(const std::filesystem::path & directory)
{
    uint64_t number = 1;
    const std::vector<fs::path> journals = ListJournals(directory);
    if (!journals.empty())
    {
        const std::string last = Common::FS::PathToUTF8String(journals.back().stem());
        std::from_chars(last.data(), last.data() + last.size(), number, 16);
        ++number;
    }
    m_target = directory / (fmt::format("{:016x}", number) + std::string(Extension));
    Step();
    m_file = Common::DurableFile::CreateStaging(m_target, m_staging);
    // The records are small.
    std::setvbuf(m_file, nullptr, _IOFBF, 0x40000);
    try
    {
        Append(Magic.data(), Magic.size());
    }
    catch (...)
    {
        std::fclose(m_file);
        throw;
    }
}

SaveJournalWriter::~SaveJournalWriter()
{
    if (m_file != nullptr)
    {
        std::fclose(m_file);
    }
    if (!m_staging.empty())
    {
        std::error_code ignored;
        fs::remove(m_staging, ignored);
    }
}

void SaveJournalWriter::AddSave(std::string_view save)
{
    Record(static_cast<uint32_t>(RecordKind::Save), save, 0, 0);
}

void SaveJournalWriter::EraseFile(std::string_view path)
{
    Record(static_cast<uint32_t>(RecordKind::EraseFile), path, 0, 0);
}

void SaveJournalWriter::EraseDirectory(std::string_view path)
{
    Record(static_cast<uint32_t>(RecordKind::EraseDirectory), path, 0, 0);
}

void SaveJournalWriter::MakeDirectory(std::string_view path)
{
    Record(static_cast<uint32_t>(RecordKind::MakeDirectory), path, 0, 0);
}

void SaveJournalWriter::WriteFile(std::string_view path, uint64_t keep, uint64_t size)
{
    Record(static_cast<uint32_t>(RecordKind::File), path, keep, size);
}

void SaveJournalWriter::WriteData(uint64_t offset, std::span<const uint8_t> data)
{
    while (!data.empty())
    {
        const std::span<const uint8_t> part = data.first(std::min(data.size(), MaxDataSize));
        Record(static_cast<uint32_t>(RecordKind::Data), {}, offset, part.size());
        Append(part.data(), part.size());
        offset += part.size();
        data = data.subspan(part.size());
    }
}

void SaveJournalWriter::Finish()
{
    Record(static_cast<uint32_t>(RecordKind::End), {}, m_hash, 0);
    Step();
    std::FILE * const file = std::exchange(m_file, nullptr);
    Common::DurableFile::Close(file);
    Step();
    // Not flushed here, for the guest waits: ReplaySaveJournals does it before it changes a host file.
    fs::rename(m_staging, m_target);
    m_staging.clear();
    Step();
}

void SaveJournalWriter::Record(uint32_t kind, std::string_view path, uint64_t first, uint64_t second)
{
    if (path.size() > MaxPathSize)
    {
        throw std::length_error("Save path too long");
    }
    const RecordHeader header{static_cast<RecordKind>(kind), static_cast<uint32_t>(path.size()), first, second};
    Append(&header, sizeof(header));
    Append(path.data(), path.size());
}

void SaveJournalWriter::Append(const void * data, size_t size)
{
    Common::DurableFile::Write(m_file, data, size);
    m_hash = Hash(data, size, m_hash);
}

std::shared_ptr<void> LockSaveJournals(const std::filesystem::path & directory)
{
    std::shared_ptr<void> lock =
        std::make_shared<Common::DurableFile::FileLock>(directory / "lock", Common::DurableFile::FileLock::Mode::Wait);
    std::vector<fs::path> unfinished;
    std::error_code error;
    for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
    {
        // "<journal>.tmp.*", see DurableFile::StagingName.
        if (Common::FS::PathToUTF8String(it->path().filename()).find(".tmp.") != std::string::npos)
        {
            unfinished.push_back(it->path());
        }
    }
    for (const fs::path & path : unfinished)
    {
        fs::remove(path, error);
    }
    return lock;
}

bool HasSaveJournals(const std::filesystem::path & directory)
{
    return !ListJournals(directory).empty();
}

SaveReplayResult ReplaySaveJournals(const std::filesystem::path & directory, const std::filesystem::path & root, const ReplaceSaveFile & replace)
{
    SaveReplayResult result;
    std::set<std::string, std::less<>> & blocked = result.blocked;
    for (const fs::path & journal : ListJournals(directory))
    {
        std::vector<std::string> saves;
        const std::string name = Common::FS::PathToUTF8String(journal);
        // The later ones go with it: a save must be as it was at one of its commits.
        if (result.damaged || !Check(journal, saves))
        {
            // It was whole when it got its name, so a power cut or the disk took a part of it. A journal
            // is flushed before it is applied, so after a power cut its saves are as they were before.
            LOG_ERROR(Service_FS, "Save journal {} is damaged, its changes are lost", name);
            fs::path damaged = journal;
            damaged += ".damaged";
            fs::rename(journal, damaged);
            result.damaged = true;
            continue;
        }
        try
        {
            // A later commit cannot go before an earlier one of the same save.
            if (std::none_of(saves.begin(), saves.end(), [&](const std::string & save) { return blocked.contains(save); }))
            {
                SyncJournal(journal);
                SaveJournalReplay(root, replace).Apply(journal);
                Step();
                fs::remove(journal);
                Step();
                continue;
            }
        }
        catch (const std::exception & error)
        {
            LOG_ERROR(Service_FS, "Save journal {} could not be applied, it will be tried again: {}", name, error.what());
        }
        blocked.insert(saves.begin(), saves.end());
    }
    return result;
}

} // namespace FileSys
