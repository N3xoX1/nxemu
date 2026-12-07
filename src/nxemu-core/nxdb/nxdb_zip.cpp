#include "nxdb_zip.h"
#include "nxdb_7z.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <unordered_set>
#include <zlib.h>

namespace Nxdb
{
namespace
{
constexpr uint32_t kEndSignature = 0x06054b50;
constexpr uint32_t kCentralSignature = 0x02014b50;
constexpr uint32_t kLocalSignature = 0x04034b50;
constexpr size_t kEndSize = 22;
constexpr size_t kCentralSize = 46;
constexpr size_t kLocalSize = 30;
constexpr uint16_t kMaxEntries = 8192;
constexpr uint64_t kMaxExpandedBytes = 4ull << 30; // 4 GiB cap against zip bombs

uint16_t U16(const uint8_t * p)
{
    return static_cast<uint16_t>(p[0] | p[1] << 8);
}

uint32_t U32(const uint8_t * p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

std::string AsciiLower(const std::string & text)
{
    std::string out = text;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool IsWindowsReservedName(const std::string & component)
{
    const size_t dot = component.find('.');
    std::string stem = AsciiLower(dot == std::string::npos ? component : component.substr(0, dot));
    while (!stem.empty() && stem.back() == ' ')
    {
        stem.pop_back();
    }
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" || stem == "clock$" || stem == "conin$" || stem == "conout$")
    {
        return true;
    }
    if (stem.size() == 4 && (stem.compare(0, 3, "com") == 0 || stem.compare(0, 3, "lpt") == 0) && stem[3] >= '0' && stem[3] <= '9')
    {
        return true;
    }
    return false;
}

FILE * OpenFile(const std::filesystem::path & path, bool write)
{
#ifdef _WIN32
    return _wfopen(path.c_str(), write ? L"wb" : L"rb");
#else
    return std::fopen(path.c_str(), write ? "wb" : "rb");
#endif
}
}

bool SafeEntryName(const std::string & name)
{
    if (name.empty() || name.front() == '/' || name.find_first_of("\\:*?\"<>|") != std::string::npos)
    {
        return false;
    }
    for (unsigned char c : name)
    {
        if (c < 0x20 || c == 0x7F)
        {
            return false;
        }
    }
    size_t start = 0;
    while (start <= name.size())
    {
        size_t end = name.find('/', start);
        if (end == std::string::npos)
        {
            end = name.size();
        }
        const std::string part = name.substr(start, end - start);
        if (part.empty() || part == ".." || part == "." || part.back() == ' ' || part.back() == '.' || IsWindowsReservedName(part))
        {
            return false;
        }
        start = end + 1;
    }
    return true;
}

ZipReader::~ZipReader()
{
    if (m_file != nullptr)
    {
        std::fclose(m_file);
    }
}

bool ZipReader::Seek(uint64_t offset)
{
#ifdef _WIN32
    return _fseeki64(m_file, static_cast<int64_t>(offset), SEEK_SET) == 0;
#else
    return fseeko(m_file, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

bool ZipReader::Open(const std::filesystem::path & path, std::string & error)
{
    m_file = OpenFile(path, false);
    std::error_code ec;
    m_size = std::filesystem::file_size(path, ec);
    if (m_file == nullptr || ec || m_size < kEndSize)
    {
        error = "cannot read the archive";
        return false;
    }
    // The end record is in the last 64 KiB + 22 bytes (its comment is at most 65535 bytes).
    const uint64_t tail = std::min<uint64_t>(m_size, 65535 + kEndSize);
    std::vector<uint8_t> buffer(static_cast<size_t>(tail));
    if (!Seek(m_size - tail) || std::fread(buffer.data(), 1, buffer.size(), m_file) != buffer.size())
    {
        error = "cannot read the archive";
        return false;
    }
    const uint8_t * end = nullptr;
    for (size_t i = buffer.size() - kEndSize + 1; i-- > 0;)
    {
        if (U32(&buffer[i]) == kEndSignature)
        {
            end = &buffer[i];
            break;
        }
    }
    if (end == nullptr)
    {
        error = "not a zip archive";
        return false;
    }
    const uint16_t count = U16(end + 10);
    const uint32_t directorySize = U32(end + 12), directoryOffset = U32(end + 16);
    if (count == 0xFFFF || directoryOffset == 0xFFFFFFFF || uint64_t(directoryOffset) + directorySize > m_size)
    {
        error = "zip64 archives are not supported";
        return false;
    }
    if (count > kMaxEntries)
    {
        error = "zip archive has too many entries";
        return false;
    }
    std::vector<uint8_t> directory(directorySize);
    if (!Seek(directoryOffset) || std::fread(directory.data(), 1, directory.size(), m_file) != directory.size())
    {
        error = "cannot read the archive";
        return false;
    }
    std::unordered_set<uint32_t> localOffsets;
    std::unordered_set<std::string> seenPaths;
    uint64_t totalExpanded = 0;
    size_t at = 0;
    for (uint16_t i = 0; i < count; i++)
    {
        if (at + kCentralSize > directory.size() || U32(&directory[at]) != kCentralSignature)
        {
            error = "zip directory damaged";
            return false;
        }
        const uint8_t * h = &directory[at];
        const uint16_t flags = U16(h + 8), nameLength = U16(h + 28), extraLength = U16(h + 30), commentLength = U16(h + 32);
        const uint32_t externalAttr = U32(h + 38);
        if (at + kCentralSize + nameLength > directory.size())
        {
            error = "zip directory damaged";
            return false;
        }
        ZipEntry entry;
        entry.method = U16(h + 10);
        entry.crc = U32(h + 16);
        entry.compressedSize = U32(h + 20);
        entry.size = U32(h + 24);
        entry.localHeader = U32(h + 42);
        entry.name.assign(reinterpret_cast<const char *>(h + kCentralSize), nameLength);
        if ((flags & 1) != 0)
        {
            error = "encrypted zip entries are not supported";
            return false;
        }
        if (entry.compressedSize == 0xFFFFFFFF || entry.size == 0xFFFFFFFF || entry.localHeader == 0xFFFFFFFF)
        {
            error = "zip64 archives are not supported";
            return false;
        }
        entry.directory = !entry.name.empty() && entry.name.back() == '/';
        if (entry.directory)
        {
            entry.name.pop_back();
        }
        const uint32_t modeType = (externalAttr >> 16) & 0170000u;
        if (modeType != 0 && modeType != (entry.directory ? 0040000u : 0100000u))
        {
            error = "unsupported file type in the archive: " + entry.name;
            return false;
        }
        if (entry.directory && entry.size != 0)
        {
            error = "zip directory entry has data: " + entry.name;
            return false;
        }
        if (!entry.directory && entry.method == 0 && entry.compressedSize != entry.size)
        {
            error = "stored zip entry size mismatch: " + entry.name;
            return false;
        }
        if (!localOffsets.insert(static_cast<uint32_t>(entry.localHeader)).second)
        {
            error = "duplicate zip entry offset";
            return false;
        }
        if (entry.size > kMaxExpandedBytes - totalExpanded)
        {
            error = "zip archive expands beyond the size limit";
            return false;
        }
        totalExpanded += entry.size;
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
        if (!entry.directory && entry.method != 0 && entry.method != 8)
        {
            error = "unsupported compression in " + entry.name;
            return false;
        }
        if (!entry.name.empty())
        {
            m_entries.push_back(std::move(entry));
        }
        at += kCentralSize + nameLength + extraLength + commentLength;
    }
    return true;
}

bool ZipReader::Extract(const ZipEntry & entry, const std::filesystem::path & destination, std::string & error)
{
    uint8_t local[kLocalSize];
    if (!Seek(entry.localHeader) || std::fread(local, 1, kLocalSize, m_file) != kLocalSize || U32(local) != kLocalSignature)
    {
        error = "zip entry damaged: " + entry.name;
        return false;
    }
    const uint64_t dataStart = entry.localHeader + kLocalSize + U16(local + 26) + U16(local + 28);
    if (dataStart + entry.compressedSize > m_size || !Seek(dataStart))
    {
        error = "zip entry damaged: " + entry.name;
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
    std::vector<uint8_t> input(1 << 16), output(1 << 16);
    uint64_t remaining = entry.compressedSize, written = 0;
    uLong crc = crc32(0, nullptr, 0);
    bool ok = true;
    z_stream stream = {};
    if (entry.method == 8 && inflateInit2(&stream, -MAX_WBITS) != Z_OK)
    {
        ok = false;
    }
    int status = Z_OK;
    while (ok && remaining > 0)
    {
        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(remaining, input.size()));
        if (std::fread(input.data(), 1, chunk, m_file) != chunk)
        {
            ok = false;
            break;
        }
        remaining -= chunk;
        if (entry.method == 0)
        {
            crc = crc32(crc, input.data(), static_cast<uInt>(chunk));
            written += chunk;
            ok = std::fwrite(input.data(), 1, chunk, out) == chunk;
            continue;
        }
        stream.next_in = input.data();
        stream.avail_in = static_cast<uInt>(chunk);
        do
        {
            stream.next_out = output.data();
            stream.avail_out = static_cast<uInt>(output.size());
            status = inflate(&stream, Z_NO_FLUSH);
            if (status != Z_OK && status != Z_STREAM_END)
            {
                ok = false;
                break;
            }
            const size_t produced = output.size() - stream.avail_out;
            crc = crc32(crc, output.data(), static_cast<uInt>(produced));
            written += produced;
            if (written > entry.size || std::fwrite(output.data(), 1, produced, out) != produced)
            {
                ok = false;
                break;
            }
        } while (stream.avail_out == 0 && status != Z_STREAM_END);
    }
    if (entry.method == 8)
    {
        inflateEnd(&stream);
    }
    ok = std::fclose(out) == 0 && ok;
    if (!ok || written != entry.size || crc != entry.crc)
    {
        std::filesystem::remove(destination, ec);
        error = "zip entry damaged: " + entry.name;
        return false;
    }
    return true;
}

std::unique_ptr<ArchiveReader> OpenArchive(const std::filesystem::path & path, std::string & error)
{
    uint8_t header[8] = {};
    size_t read = 0;
    if (FILE * file = OpenFile(path, false); file != nullptr)
    {
        read = std::fread(header, 1, sizeof(header), file);
        std::fclose(file);
    }
    if (Is7z(header, read))
    {
        auto reader = std::make_unique<SevenZipReader>();
        return reader->Open(path, error) ? std::move(reader) : nullptr;
    }
    auto reader = std::make_unique<ZipReader>();
    return reader->Open(path, error) ? std::move(reader) : nullptr;
}
}
