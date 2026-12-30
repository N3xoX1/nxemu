#include "nxdb_7z.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>
#include <unordered_set>

extern "C"
{
#include "7z.h"
#include "7zAlloc.h"
#include "7zCrc.h"
}

namespace Nxdb
{
namespace
{
constexpr uint8_t kSignature[6] = {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C};
constexpr uint32_t kMaxEntries = 8192;
constexpr uint64_t kMaxExpandedBytes = 4ull << 30; // as for zip archives
constexpr uint64_t kMaxBlockBytes = 1ull << 30;    // a solid block is decoded in memory
constexpr size_t kLookSize = 1 << 18;
constexpr uint32_t kUnixExtension = 0x8000;           // the high 16 bits of the attributes hold a unix mode
constexpr uint32_t kWindowsReparsePoint = 0x400;      // a Windows link
constexpr uint32_t kWindowsDirectory = 0x10;

std::once_flag g_crcTable;
const ISzAlloc g_alloc = {SzAlloc, SzFree};
const ISzAlloc g_allocTemp = {SzAllocTemp, SzFreeTemp};

std::string AsciiLower(const std::string & text)
{
    std::string out = text;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

FILE * OpenFile(const std::filesystem::path & path, bool write)
{
#ifdef _WIN32
    return _wfopen(path.c_str(), write ? L"wb" : L"rb");
#else
    return std::fopen(path.c_str(), write ? "wb" : "rb");
#endif
}

// UTF-16 file name to UTF-8; false on a lone surrogate
bool Utf16ToUtf8(const std::vector<UInt16> & name, std::string & out)
{
    out.clear();
    for (size_t i = 0; i < name.size() && name[i] != 0; i++)
    {
        uint32_t c = name[i];
        if (c >= 0xD800 && c <= 0xDBFF)
        {
            if (i + 1 >= name.size() || name[i + 1] < 0xDC00 || name[i + 1] > 0xDFFF)
            {
                return false;
            }
            c = 0x10000 + ((c - 0xD800) << 10) + (name[++i] - 0xDC00);
        }
        else if (c >= 0xDC00 && c <= 0xDFFF)
        {
            return false;
        }
        if (c == '\\')
        {
            c = '/'; // archives made on Windows may use either separator
        }
        if (c < 0x80)
        {
            out += static_cast<char>(c);
        }
        else if (c < 0x800)
        {
            out += static_cast<char>(0xC0 | c >> 6);
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
        else if (c < 0x10000)
        {
            out += static_cast<char>(0xE0 | c >> 12);
            out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
        else
        {
            out += static_cast<char>(0xF0 | c >> 18);
            out += static_cast<char>(0x80 | (c >> 12 & 0x3F));
            out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return true;
}

// The archive file as the SDK's seekable stream; vt first so the SDK's pointer is the stream's
struct FileStream
{
    ISeekInStream vt;
    FILE * file = nullptr;
};

SRes StreamRead(ISeekInStreamPtr p, void * buf, size_t * size)
{
    FILE * file = reinterpret_cast<const FileStream *>(p)->file;
    const size_t wanted = *size;
    *size = wanted == 0 ? 0 : std::fread(buf, 1, wanted, file);
    return *size == wanted || std::feof(file) ? SZ_OK : SZ_ERROR_READ;
}

SRes StreamSeek(ISeekInStreamPtr p, Int64 * pos, ESzSeek origin)
{
    FILE * file = reinterpret_cast<const FileStream *>(p)->file;
    const int whence = origin == SZ_SEEK_SET ? SEEK_SET : origin == SZ_SEEK_CUR ? SEEK_CUR : SEEK_END;
#ifdef _WIN32
    if (_fseeki64(file, *pos, whence) != 0)
    {
        return SZ_ERROR_READ;
    }
    *pos = _ftelli64(file);
#else
    if (fseeko(file, static_cast<off_t>(*pos), whence) != 0)
    {
        return SZ_ERROR_READ;
    }
    *pos = ftello(file);
#endif
    return *pos < 0 ? SZ_ERROR_READ : SZ_OK;
}
}

struct SevenZipReader::State
{
    FileStream file;
    CLookToRead2 look = {};
    CSzArEx db = {};
    std::vector<Byte> lookBuffer = std::vector<Byte>(kLookSize);
    bool dbOpen = false;
    // The last decoded solid block, kept for the next files of the same block
    UInt32 blockIndex = 0xFFFFFFFF;
    Byte * outBuffer = nullptr;
    size_t outBufferSize = 0;
};

bool Is7z(const uint8_t * header, size_t size)
{
    return size >= sizeof(kSignature) && std::memcmp(header, kSignature, sizeof(kSignature)) == 0;
}

SevenZipReader::SevenZipReader() :
    m_state(std::make_unique<State>())
{
}

SevenZipReader::~SevenZipReader()
{
    if (m_state->outBuffer != nullptr)
    {
        ISzAlloc_Free(&g_alloc, m_state->outBuffer);
    }
    if (m_state->dbOpen)
    {
        SzArEx_Free(&m_state->db, &g_alloc);
    }
    if (m_state->file.file != nullptr)
    {
        std::fclose(m_state->file.file);
    }
}

bool SevenZipReader::Open(const std::filesystem::path & path, std::string & error)
{
    std::call_once(g_crcTable, [] { CrcGenerateTable(); });
    State & s = *m_state;
    s.file.file = OpenFile(path, false);
    if (s.file.file == nullptr)
    {
        error = "cannot read the archive";
        return false;
    }
    s.file.vt.Read = StreamRead;
    s.file.vt.Seek = StreamSeek;
    LookToRead2_CreateVTable(&s.look, False);
    s.look.buf = s.lookBuffer.data();
    s.look.bufSize = s.lookBuffer.size();
    s.look.realStream = &s.file.vt;
    LookToRead2_INIT(&s.look);
    SzArEx_Init(&s.db);
    s.dbOpen = true;
    const SRes res = SzArEx_Open(&s.db, &s.look.vt, &g_alloc, &g_allocTemp);
    if (res != SZ_OK)
    {
        error = res == SZ_ERROR_UNSUPPORTED ? "7z archive uses an unsupported method or encryption" : "7z archive damaged";
        return false;
    }
    if (s.db.NumFiles > kMaxEntries)
    {
        error = "7z archive has too many entries";
        return false;
    }
    std::unordered_set<std::string> seenPaths;
    uint64_t totalExpanded = 0;
    std::vector<UInt16> name;
    for (UInt32 i = 0; i < s.db.NumFiles; i++)
    {
        ZipEntry entry;
        entry.index = i;
        entry.directory = SzArEx_IsDir(&s.db, i) != 0;
        entry.size = SzArEx_GetFileSize(&s.db, i);
        entry.compressedSize = entry.size;
        name.assign(SzArEx_GetFileNameUtf16(&s.db, i, nullptr), 0);
        SzArEx_GetFileNameUtf16(&s.db, i, name.data());
        if (!Utf16ToUtf8(name, entry.name))
        {
            error = "7z archive has an invalid file name";
            return false;
        }
        while (!entry.name.empty() && entry.name.back() == '/')
        {
            entry.name.pop_back();
        }
        if (SzBitWithVals_Check(&s.db.Attribs, i))
        {
            const uint32_t attrib = s.db.Attribs.Vals[i];
            const uint32_t modeType = (attrib & kUnixExtension) != 0 ? (attrib >> 16) & 0170000u : 0;
            if ((attrib & kWindowsReparsePoint) != 0 || (modeType != 0 && modeType != (entry.directory ? 0040000u : 0100000u)))
            {
                error = "unsupported file type in the archive: " + entry.name;
                return false;
            }
            entry.directory = entry.directory || (attrib & kWindowsDirectory) != 0;
        }
        if (entry.directory && entry.size != 0)
        {
            error = "7z directory entry has data: " + entry.name;
            return false;
        }
        if (entry.size > kMaxExpandedBytes - totalExpanded)
        {
            error = "7z archive expands beyond the size limit";
            return false;
        }
        totalExpanded += entry.size;
        const UInt32 folder = s.db.FileToFolder[i];
        if (folder != 0xFFFFFFFF && SzAr_GetFolderUnpackSize(&s.db.db, folder) > kMaxBlockBytes)
        {
            error = "7z archive has a solid block too large to unpack: " + entry.name;
            return false;
        }
        if (!entry.name.empty() && !SafeEntryName(entry.name))
        {
            error = "unsafe path in the archive: " + entry.name;
            return false;
        }
        if (!entry.name.empty() && !seenPaths.insert(AsciiLower(entry.name)).second)
        {
            error = "conflicting path in the archive: " + entry.name;
            return false;
        }
        if (!entry.name.empty())
        {
            m_entries.push_back(std::move(entry));
        }
    }
    return true;
}

bool SevenZipReader::Extract(const ZipEntry & entry, const std::filesystem::path & destination, std::string & error)
{
    State & s = *m_state;
    size_t offset = 0, processed = 0;
    // Checks the file's CRC (and the block's) when the archive records them
    const SRes res = SzArEx_Extract(&s.db, &s.look.vt, entry.index, &s.blockIndex, &s.outBuffer, &s.outBufferSize, &offset, &processed,
                                    &g_alloc, &g_allocTemp);
    if (res != SZ_OK || processed != entry.size)
    {
        error = res == SZ_ERROR_MEM ? "not enough memory to unpack " + entry.name : "7z entry damaged: " + entry.name;
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(destination.parent_path(), ec);
    FILE * out = OpenFile(destination, true);
    if (out == nullptr)
    {
        error = "cannot write " + destination.filename().string();
        return false;
    }
    bool ok = processed == 0 || std::fwrite(s.outBuffer + offset, 1, processed, out) == processed;
    ok = std::fclose(out) == 0 && ok;
    if (!ok)
    {
        std::filesystem::remove(destination, ec);
        error = "cannot write " + destination.filename().string();
        return false;
    }
    return true;
}
}
