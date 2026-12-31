// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/file_sys/save_backup.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <stdexcept>
#include <system_error>

#include "common/cityhash.h"
#include "core/file_sys/save_file.h"
#include "core/file_sys/savedata_factory.h"
#include "ioapi.h"
#include "module_common/log.h"
#include "unzip.h"
#include "yuzu_common/fs/fs_util.h"
#include "zip.h"

namespace FileSys
{

namespace
{

namespace fs = std::filesystem;
using Common::FS::FileAccessMode;
using Common::FS::IOFile;

constexpr size_t BufferSize = 0x10000;
constexpr size_t MaxNameSize = 0x1000;
constexpr uLong Utf8Names = 1 << 11;
constexpr std::string_view FingerprintPrefix = "NXEmu save 1 ";

[[noreturn]] void Fail(const char * operation, const fs::path & path)
{
    throw std::runtime_error(std::string(operation) + " " + Common::FS::PathToUTF8String(path));
}

// minizip opens files by a name that is not UTF-8 on Windows, so it gets one that is open.
voidpf ZCALLBACK ZipOpen(voidpf opaque, const void *, int)
{
    return opaque;
}

uLong ZCALLBACK ZipRead(voidpf, voidpf stream, void * data, uLong size)
{
    return static_cast<uLong>(static_cast<IOFile *>(stream)->ReadSpan(std::span{static_cast<uint8_t *>(data), size}));
}

uLong ZCALLBACK ZipWrite(voidpf, voidpf stream, const void * data, uLong size)
{
    return static_cast<uLong>(static_cast<IOFile *>(stream)->WriteSpan(std::span{static_cast<const uint8_t *>(data), size}));
}

ZPOS64_T ZCALLBACK ZipTell(voidpf, voidpf stream)
{
    return static_cast<ZPOS64_T>(static_cast<IOFile *>(stream)->Tell());
}

long ZCALLBACK ZipSeek(voidpf, voidpf stream, ZPOS64_T offset, int origin)
{
    const Common::FS::SeekOrigin from = origin == ZLIB_FILEFUNC_SEEK_CUR   ? Common::FS::SeekOrigin::CurrentPosition
                                        : origin == ZLIB_FILEFUNC_SEEK_END ? Common::FS::SeekOrigin::End
                                                                           : Common::FS::SeekOrigin::SetOrigin;
    return static_cast<IOFile *>(stream)->Seek(static_cast<int64_t>(offset), from) ? 0 : -1;
}

int ZCALLBACK ZipClose(voidpf, voidpf)
{
    return 0;
}

int ZCALLBACK ZipError(voidpf, voidpf)
{
    return 0;
}

zlib_filefunc64_def ZipFunctions(IOFile & file)
{
    return {ZipOpen, ZipRead, ZipWrite, ZipTell, ZipSeek, ZipClose, ZipError, &file};
}

struct HostEntry
{
    std::string path; // below the save, with '/'
    fs::path host;
    bool is_directory;
};

// In the order of their paths, so a directory is before what is in it.
std::vector<HostEntry> ListSave(const fs::path & save)
{
    std::vector<HostEntry> entries;
    for (const fs::directory_entry & entry : fs::recursive_directory_iterator(save))
    {
        const std::u8string relative = entry.path().lexically_relative(save).generic_u8string();
        const std::string path(relative.begin(), relative.end());
        const bool is_directory = entry.is_directory();
        if (!is_directory && (!entry.is_regular_file() || path == GetSaveDataSizeFileName() ||
                              Common::FS::PathToUTF8String(entry.path().filename()) == SaveStagingName))
        {
            continue;
        }
        entries.push_back({path, entry.path(), is_directory});
    }
    std::sort(entries.begin(), entries.end(), [](const HostEntry & a, const HostEntry & b) { return a.path < b.path; });
    return entries;
}

template <typename Visitor>
void ReadAll(SaveFileReader & file, const fs::path & path, const Visitor & visitor)
{
    std::vector<uint8_t> buffer(BufferSize);
    for (uint64_t offset = 0; offset < file.Size(); offset += buffer.size())
    {
        const std::span<uint8_t> part = std::span{buffer}.first(static_cast<size_t>(std::min<uint64_t>(buffer.size(), file.Size() - offset)));
        if (!file.Read(part, offset))
        {
            if (file.IsDamaged())
            {
                throw DamagedSaveFile("Damaged save file " + Common::FS::PathToUTF8String(path));
            }
            Fail("Read", path);
        }
        visitor(part);
    }
}

// Of the paths, sizes and bytes of a save. The CRCs of a zip file do not tell two saves apart: a file that
// ends with its own CRC, as some games write them, has the same one whatever is in it.
class SaveFingerprint
{
public:
    void AddEntry(const HostEntry & entry, uint64_t size)
    {
        const std::array<uint64_t, 2> kind{entry.is_directory ? 1U : 0U, size};
        AddBytes({reinterpret_cast<const uint8_t *>(entry.path.data()), entry.path.size()});
        AddBytes({reinterpret_cast<const uint8_t *>(kind.data()), sizeof(kind)});
    }

    // In the parts that ReadAll gives.
    void AddBytes(std::span<const uint8_t> bytes)
    {
        m_hash = Common::CityHash128WithSeed(reinterpret_cast<const char *>(bytes.data()), bytes.size(), m_hash);
    }

    std::string Text() const
    {
        return fmt::format("{}{:016x}{:016x}", FingerprintPrefix, m_hash[0], m_hash[1]);
    }

private:
    std::array<uint64_t, 2> m_hash{};
};

std::tm LocalTime(std::time_t time)
{
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &time);
#else
    localtime_r(&time, &local);
#endif
    return local;
}

bool SameAsBackup(const std::vector<HostEntry> & entries, const fs::path & zip)
{
    std::vector<SaveZipReader::Entry> last;
    std::string fingerprint;
    try
    {
        SaveZipReader reader(zip);
        fingerprint = reader.Comment();
        last = reader.Entries();
    }
    catch (const std::exception & error)
    {
        LOG_WARNING(Service_FS, "Could not read the last copy of a save: {}", error.what());
        return false;
    }
    if (last.size() != entries.size() || !fingerprint.starts_with(FingerprintPrefix))
    {
        return false;
    }
    std::sort(last.begin(), last.end(), [](const SaveZipReader::Entry & a, const SaveZipReader::Entry & b) { return a.path < b.path; });
    // The contents last, for they have to be read.
    for (size_t i = 0; i < entries.size(); ++i)
    {
        if (last[i].path != entries[i].path || last[i].is_directory != entries[i].is_directory ||
            (!entries[i].is_directory && last[i].size != SaveFileReader(entries[i].host, true).Size()))
        {
            return false;
        }
    }
    SaveFingerprint now;
    for (const HostEntry & entry : entries)
    {
        if (entry.is_directory)
        {
            now.AddEntry(entry, 0);
            continue;
        }
        SaveFileReader file(entry.host, true);
        now.AddEntry(entry, file.Size());
        ReadAll(file, entry.host, [&](std::span<const uint8_t> part) { now.AddBytes(part); });
    }
    return now.Text() == fingerprint;
}

void WriteZip(const std::vector<HostEntry> & entries, const fs::path & zip)
{
    struct Staging
    {
        fs::path path;
        ~Staging()
        {
            std::error_code ignored;
            fs::remove(path, ignored);
        }
    } staging{zip};
    staging.path += ".tmp";
    // Closed before it is removed.
    IOFile file(staging.path, FileAccessMode::Write);
    if (!file.IsOpen())
    {
        Fail("Create", staging.path);
    }
    struct Zip
    {
        zipFile handle;
        ~Zip()
        {
            if (handle != nullptr)
            {
                zipClose(handle, nullptr);
            }
        }
    };
    zlib_filefunc64_def functions = ZipFunctions(file);
    Zip archive{zipOpen2_64("", APPEND_STATUS_CREATE, nullptr, &functions)};
    if (archive.handle == nullptr)
    {
        Fail("Create", staging.path);
    }
    const std::tm now = LocalTime(std::time(nullptr));
    zip_fileinfo info{};
    info.tmz_date = {now.tm_sec, now.tm_min, now.tm_hour, now.tm_mday, now.tm_mon, now.tm_year + 1900};
    SaveFingerprint fingerprint;
    for (const HostEntry & entry : entries)
    {
        const std::string name = entry.is_directory ? entry.path + '/' : entry.path;
        std::unique_ptr<SaveFileReader> contents;
        if (!entry.is_directory)
        {
            contents = std::make_unique<SaveFileReader>(entry.host, true);
        }
        fingerprint.AddEntry(entry, contents ? contents->Size() : 0);
        const bool zip64 = contents && contents->Size() >= 0xF0000000;
        if (zipOpenNewFileInZip4_64(archive.handle, name.c_str(), &info, nullptr, 0, nullptr, 0, nullptr, entry.is_directory ? 0 : Z_DEFLATED,
                                    Z_BEST_SPEED, 0, -MAX_WBITS, DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY, nullptr, 0, 0, Utf8Names, zip64) != ZIP_OK)
        {
            Fail("Write", staging.path);
        }
        if (contents)
        {
            ReadAll(*contents, entry.host, [&](std::span<const uint8_t> part) {
                fingerprint.AddBytes(part);
                if (zipWriteInFileInZip(archive.handle, part.data(), static_cast<unsigned>(part.size())) != ZIP_OK)
                {
                    Fail("Write", staging.path);
                }
            });
        }
        if (zipCloseFileInZip(archive.handle) != ZIP_OK)
        {
            Fail("Write", staging.path);
        }
    }
    const bool complete = zipClose(archive.handle, fingerprint.Text().c_str()) == ZIP_OK;
    archive.handle = nullptr;
    if (!complete || !file.Commit())
    {
        Fail("Write", staging.path);
    }
    file.Close();
    fs::rename(staging.path, zip);
}

// For a new copy, by the local time.
fs::path NewCopy(const fs::path & directory, std::string_view extension)
{
    const std::tm now = LocalTime(std::time(nullptr));
    const std::string time = fmt::format("{:04}-{:02}-{:02} {:02}-{:02}-{:02}", now.tm_year + 1900, now.tm_mon + 1, now.tm_mday, now.tm_hour,
                                         now.tm_min, now.tm_sec);
    fs::path copy = directory / fmt::format("{}{}", time, extension);
    for (int number = 2; fs::exists(copy); ++number)
    {
        copy = directory / fmt::format("{} ({}){}", time, number, extension);
    }
    return copy;
}

struct ZipFile
{
    fs::path path;
    fs::file_time_type time;
};

// Newest first. By their time stamps, for the local time in the names can go back.
std::vector<ZipFile> ListZips(const fs::path & directory)
{
    std::vector<ZipFile> zips;
    std::error_code error;
    for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
    {
        std::error_code entry_error;
        if (it->path().extension() == ".zip" && it->is_regular_file(entry_error))
        {
            const fs::file_time_type time = it->last_write_time(entry_error);
            if (!entry_error)
            {
                zips.push_back({it->path(), time});
            }
        }
    }
    std::sort(zips.begin(), zips.end(), [](const ZipFile & a, const ZipFile & b) { return a.time > b.time; });
    return zips;
}

} // namespace

void WriteSaveZip(const fs::path & save, const fs::path & zip)
{
    WriteZip(ListSave(save), zip);
}

void BackUpSave(const fs::path & save, const fs::path & directory)
{
    const std::vector<HostEntry> entries = ListSave(save);
    if (std::all_of(entries.begin(), entries.end(), [](const HostEntry & entry) { return entry.is_directory; }))
    {
        return;
    }
    std::vector<ZipFile> zips = ListZips(directory);
    if (!zips.empty() && SameAsBackup(entries, zips.front().path))
    {
        return;
    }
    fs::create_directories(directory);
    const fs::path zip = NewCopy(directory, ".zip");
    WriteZip(entries, zip);
    // The newest, even if the clock was set back.
    if (!zips.empty() && fs::last_write_time(zip) <= zips.front().time)
    {
        // FAT keeps an even number of seconds.
        fs::last_write_time(zip, zips.front().time + std::chrono::seconds(2));
    }

    zips = ListZips(directory);
    for (size_t i = MaxSaveBackups; i < zips.size(); ++i)
    {
        std::error_code ignored;
        fs::remove(zips[i].path, ignored);
    }
}

void SetAsideSave(const fs::path & save, const fs::path & directory)
{
    fs::create_directories(directory);
    const fs::path copy = NewCopy(directory, ".damaged");
    try
    {
        fs::copy(save, copy, fs::copy_options::recursive);
    }
    catch (...)
    {
        std::error_code ignored;
        fs::remove_all(copy, ignored);
        throw;
    }
}

std::vector<SaveBackup> ListSaveBackups(const fs::path & directory)
{
    std::vector<SaveBackup> backups;
    for (const auto & [zip, time] : ListZips(directory))
    {
        std::error_code error;
        const uint64_t size = fs::file_size(zip, error);
        if (!error)
        {
            backups.push_back({Common::FS::PathToUTF8String(zip.filename()), size, time});
        }
    }
    return backups;
}

void CompressSave(const fs::path & save)
{
    for (const HostEntry & entry : ListSave(save))
    {
        if (entry.is_directory)
        {
            continue;
        }
        SaveFileReader old(entry.host, true);
        if (old.IsCompressed() || old.Size() == 0)
        {
            continue;
        }
        SaveFileWriter writer(entry.host, old.Size(), old.Size());
        const fs::path & staging = writer.Finish();
        {
            // Nothing else can tell later that it went wrong here.
            SaveFileReader made(staging, true);
            uint64_t offset = 0;
            std::vector<uint8_t> same(BufferSize);
            ReadAll(old, entry.host, [&](std::span<const uint8_t> part) {
                const std::span<uint8_t> check = std::span{same}.first(part.size());
                if (made.Size() != old.Size() || !made.Read(check, offset) || !std::equal(part.begin(), part.end(), check.begin()))
                {
                    Fail("Compress", entry.host);
                }
                offset += part.size();
            });
        }
        const fs::file_time_type modified = fs::last_write_time(entry.host);
        old.Close();
        std::error_code ignored;
        fs::permissions(entry.host, fs::perms::owner_write, fs::perm_options::add, ignored);
        fs::rename(staging, entry.host);
        // Some games show when a file was saved.
        fs::last_write_time(entry.host, modified, ignored);
    }
}

SaveZipReader::SaveZipReader(const fs::path & zip) :
    m_file(zip, FileAccessMode::Read)
{
    zlib_filefunc64_def functions = ZipFunctions(m_file);
    m_zip = m_file.IsOpen() ? unzOpen2_64("", &functions) : nullptr;
    if (m_zip == nullptr)
    {
        Fail("Open", zip);
    }
}

SaveZipReader::~SaveZipReader()
{
    if (m_zip != nullptr)
    {
        unzClose(m_zip);
    }
}

SaveZipReader::Entry SaveZipReader::Current()
{
    unz_file_info64 info{};
    std::string name(MaxNameSize, '\0');
    if (unzGetCurrentFileInfo64(m_zip, &info, name.data(), static_cast<uLong>(name.size()), nullptr, 0, nullptr, 0) != UNZ_OK ||
        info.size_filename > name.size())
    {
        throw std::runtime_error("Damaged zip file");
    }
    name.resize(info.size_filename);
    const bool is_directory = name.ends_with('/');
    if (is_directory)
    {
        name.pop_back();
    }
    return {std::move(name), is_directory, info.uncompressed_size};
}

template <typename Visitor>
void SaveZipReader::Visit(const Visitor & visitor)
{
    int result = unzGoToFirstFile(m_zip);
    for (; result == UNZ_OK; result = unzGoToNextFile(m_zip))
    {
        visitor(Current());
    }
    if (result != UNZ_END_OF_LIST_OF_FILE)
    {
        throw std::runtime_error("Damaged zip file");
    }
}

std::vector<SaveZipReader::Entry> SaveZipReader::Entries()
{
    std::vector<Entry> entries;
    Visit([&](Entry entry) { entries.push_back(std::move(entry)); });
    return entries;
}

std::string SaveZipReader::Comment()
{
    unz_global_info64 info{};
    if (unzGetGlobalInfo64(m_zip, &info) != UNZ_OK)
    {
        throw std::runtime_error("Damaged zip file");
    }
    std::string comment(info.size_comment, '\0');
    if (unzGetGlobalComment(m_zip, comment.data(), static_cast<uLong>(comment.size())) != static_cast<int>(comment.size()))
    {
        throw std::runtime_error("Damaged zip file");
    }
    return comment;
}

void SaveZipReader::Read(const std::function<void(const std::string & path, bool is_directory, uint64_t size)> & on_entry,
                         const std::function<void(uint64_t offset, std::span<const uint8_t> data)> & on_data)
{
    // Fails if the end of the file is missing, which is all that the comment is for here.
    static_cast<void>(Comment());
    std::vector<uint8_t> buffer(BufferSize);
    Visit([&](const Entry & entry) {
        on_entry(entry.path, entry.is_directory, entry.size);
        if (entry.is_directory)
        {
            return;
        }
        uint64_t offset = 0;
        int count = unzOpenCurrentFile(m_zip);
        while (count >= 0 && (count = unzReadCurrentFile(m_zip, buffer.data(), static_cast<unsigned>(buffer.size()))) > 0)
        {
            on_data(offset, std::span{buffer}.first(static_cast<size_t>(count)));
            offset += static_cast<uint64_t>(count);
        }
        // This also checks the CRC.
        if (unzCloseCurrentFile(m_zip) != UNZ_OK || count != 0 || offset != entry.size)
        {
            throw std::runtime_error("Damaged zip file at " + entry.path);
        }
    });
}

} // namespace FileSys
