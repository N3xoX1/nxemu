#pragma once
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

// Reads the zip archives NXDB installs: stored or deflated entries, no encryption, no zip64. Every name is checked:
// no absolute path, no "..", no drive; the CRC of each extracted file is checked.
namespace Nxdb
{
struct ZipEntry
{
    std::string name; // '/' separated
    uint64_t size = 0;
    uint64_t compressedSize = 0;
    uint64_t localHeader = 0;
    uint32_t crc = 0;
    uint16_t method = 0;
    bool directory = false;
};

class ZipReader
{
public:
    ZipReader() = default;
    ~ZipReader();
    ZipReader(const ZipReader &) = delete;
    ZipReader & operator=(const ZipReader &) = delete;

    bool Open(const std::filesystem::path & path, std::string & error);
    const std::vector<ZipEntry> & Entries() const { return m_entries; }
    bool Extract(const ZipEntry & entry, const std::filesystem::path & destination, std::string & error);

private:
    bool Seek(uint64_t offset);

    FILE * m_file = nullptr;
    uint64_t m_size = 0;
    std::vector<ZipEntry> m_entries;
};

// True when a zip entry name is a safe relative path.
bool SafeEntryName(const std::string & name);
}
