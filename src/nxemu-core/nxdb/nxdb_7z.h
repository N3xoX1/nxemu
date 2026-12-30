#pragma once
#include "nxdb_zip.h"

// Reads the 7z archives some mod authors ship (LZMA SDK in external/lzma): the same checks as the zip reader (safe
// names, no links, size limits) and each file's CRC. A solid block is decoded whole in memory, so its size is capped.
namespace Nxdb
{
class SevenZipReader : public ArchiveReader
{
public:
    SevenZipReader();
    ~SevenZipReader() override;
    SevenZipReader(const SevenZipReader &) = delete;
    SevenZipReader & operator=(const SevenZipReader &) = delete;

    bool Open(const std::filesystem::path & path, std::string & error);
    const std::vector<ZipEntry> & Entries() const override { return m_entries; }
    bool Extract(const ZipEntry & entry, const std::filesystem::path & destination, std::string & error) override;

private:
    struct State;
    std::unique_ptr<State> m_state;
    std::vector<ZipEntry> m_entries;
};

// True when the file starts with the 7z signature
bool Is7z(const uint8_t * header, size_t size);
}
