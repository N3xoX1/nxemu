// NXDB archive reader: 7z archives (LZMA2 solid, PPMd, ARM64 filter) list and extract like zips, a symbolic link or
// a damaged stream is refused, and OpenArchive tells 7z from zip by the signature.
#include "fixtures_7z.h"
#include <nxemu-core/nxdb/nxdb_7z.h>
#include <nxemu-core/nxdb/nxdb_zip.h>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <algorithm>
#include <map>

namespace
{
int g_failures = 0;

void Check(bool ok, const std::string & what, const std::string & detail = {})
{
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(), detail.empty() ? "" : ": ", detail.c_str());
    g_failures += ok ? 0 : 1;
}

template <size_t N> std::filesystem::path Write(const std::filesystem::path & dir, const char * name, const uint8_t (&bytes)[N])
{
    const std::filesystem::path path = dir / name;
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(bytes), N);
    return path;
}

std::string Read(const std::filesystem::path & path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

std::string Expected(const std::string & name)
{
    if (name == "mod/exefs/main.nxpatch")
    {
        return "@nxpatch\n@version 1.4.3\n";
    }
    if (name == "mod/romfs/Data/a.txt")
    {
        std::string text;
        for (int i = 0; i < 300; i++)
        {
            text += "Hyrule ";
        }
        return text + "\n";
    }
    return name == "readme.txt" ? "readme\n" : "";
}

void CheckArchive(const std::filesystem::path & dir, const std::filesystem::path & archive, bool hasReadme)
{
    const std::string label = archive.stem().string();
    std::string error;
    std::unique_ptr<Nxdb::ArchiveReader> reader = Nxdb::OpenArchive(archive, error);
    Check(reader != nullptr && dynamic_cast<Nxdb::SevenZipReader *>(reader.get()) != nullptr, label + ": opened as 7z", error);
    if (reader == nullptr)
    {
        return;
    }
    std::map<std::string, bool> files;
    for (const Nxdb::ZipEntry & entry : reader->Entries())
    {
        files[entry.name] = entry.directory;
    }
    Check(files.count("mod/romfs/Data") == 1 && files["mod/romfs/Data"], label + ": directories listed");
    Check(files.count("readme.txt") == (hasReadme ? 1u : 0u), label + ": top-level file listed");
    size_t extracted = 0;
    // Out of order: a solid block decoded once is reused, an earlier file of it still comes out right
    std::vector<Nxdb::ZipEntry> entries = reader->Entries();
    std::reverse(entries.begin(), entries.end());
    for (const Nxdb::ZipEntry & entry : entries)
    {
        if (entry.directory)
        {
            continue;
        }
        const std::filesystem::path to = dir / label / entry.name;
        const bool ok = reader->Extract(entry, to, error);
        Check(ok && Read(to) == Expected(entry.name), label + ": " + entry.name, error);
        extracted++;
    }
    Check(extracted == (hasReadme ? 4u : 3u), label + ": every file extracted");
}
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_nxdb_archives";
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);

    Check(Nxdb::Is7z(k7z_lzma2, sizeof(k7z_lzma2)) && !Nxdb::Is7z(reinterpret_cast<const uint8_t *>("PK\3\4zip"), 7), "7z signature");
    CheckArchive(dir, Write(dir, "lzma2.7z", k7z_lzma2), true);
    CheckArchive(dir, Write(dir, "ppmd.7z", k7z_ppmd), false);
    CheckArchive(dir, Write(dir, "arm64.7z", k7z_arm64), false);

    std::string error;
    Check(Nxdb::OpenArchive(Write(dir, "symlink.7z", k7z_symlink), error) == nullptr && error.find("unsupported file type") != std::string::npos,
          "symbolic link refused", error);

    error.clear();
    std::unique_ptr<Nxdb::ArchiveReader> corrupt = Nxdb::OpenArchive(Write(dir, "corrupt.7z", k7z_corrupt), error);
    bool refused = corrupt == nullptr;
    for (const Nxdb::ZipEntry & entry : corrupt == nullptr ? std::vector<Nxdb::ZipEntry>{} : corrupt->Entries())
    {
        if (!entry.directory && entry.size != 0 && !corrupt->Extract(entry, dir / "corrupt" / entry.name, error))
        {
            refused = true;
        }
    }
    Check(refused, "damaged stream refused", error);

    error.clear();
    const std::filesystem::path notArchive = dir / "text.zip";
    std::ofstream(notArchive) << "not an archive";
    Check(Nxdb::OpenArchive(notArchive, error) == nullptr, "neither zip nor 7z refused", error);

    std::filesystem::remove_all(dir, ec);
    std::printf("%s\n", g_failures == 0 ? "all passed" : "FAILURES");
    return g_failures == 0 ? 0 : 1;
}
