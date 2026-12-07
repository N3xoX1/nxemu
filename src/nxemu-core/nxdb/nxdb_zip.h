#pragma once
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// Reads the archives NXDB installs. Zip: stored or deflated entries, no encryption, no zip64. 7z (nxdb_7z.h): what
// the LZMA SDK decodes, no encryption. Every name is checked:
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
    uint32_t index = 0; // a 7z archive's file index
};

// An archive NXDB installs from: its entries, and the extraction of one of them with its CRC checked
class ArchiveReader
{
public:
    virtual ~ArchiveReader() = default;
    virtual const std::vector<ZipEntry> & Entries() const = 0;
    virtual bool Extract(const ZipEntry & entry, const std::filesystem::path & destination, std::string & error) = 0;
};

class ZipReader : public ArchiveReader
{
public:
    ZipReader() = default;
    ~ZipReader() override;
    ZipReader(const ZipReader &) = delete;
    ZipReader & operator=(const ZipReader &) = delete;

    bool Open(const std::filesystem::path & path, std::string & error);
    const std::vector<ZipEntry> & Entries() const override { return m_entries; }
    bool Extract(const ZipEntry & entry, const std::filesystem::path & destination, std::string & error) override;

private:
    bool Seek(uint64_t offset);

    FILE * m_file = nullptr;
    uint64_t m_size = 0;
    std::vector<ZipEntry> m_entries;
};

// True when a zip entry name is a safe relative path.
bool SafeEntryName(const std::string & name);

// Opens a zip or a 7z archive, told apart by their signature.
std::unique_ptr<ArchiveReader> OpenArchive(const std::filesystem::path & path, std::string & error);
}
