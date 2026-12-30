// SPDX-License-Identifier: GPL-2.0-or-later

// Reads past the end of in-memory files and of compressed NCA sections count only what they wrote:
// - vfs: vector, array, static and offset (window) files read nothing at or past their end. Before,
//   size - offset wrapped: the vector and array files copied from past their buffer, the static file
//   counted the whole length, and a window read the file after it (for a RomFS file, the next files).
//   Writes that would wrap offset + length are refused; a zero-length write still grows the file.
// - compressed: a malformed entry table can map an uncompressed entry past the end of its data
//   storage. The read was counted in full with the rest of the buffer never written; it now fails.
//   A read longer than what is left of a section counts only what is left.
// - integrity: a read across the end of a verified section clears what is left of the caller's buffer
//   and nothing after it. Before, it cleared up to the end of the hash block.
// Build with AddressSanitizer to see the old out-of-bounds copies. An optional argument runs only the
// section of that name.

#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "core/file_sys/fssystem/fssystem_bucket_tree.h"
#include "core/file_sys/fssystem/fssystem_compressed_storage.h"
#include "core/file_sys/fssystem/fssystem_integrity_verification_storage.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_offset.h"
#include "core/file_sys/vfs/vfs_static.h"
#include "core/file_sys/vfs/vfs_vector.h"

namespace {
unsigned failures{};
void Check(bool ok, const std::string& label) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", label.c_str());
    }
}

std::vector<uint8_t> Pattern(size_t size) {
    std::vector<uint8_t> data(size);
    for (size_t i = 0; i < size; ++i) {
        data[i] = static_cast<uint8_t>(i * 7 + 1);
    }
    return data;
}

void Vfs() {
    std::vector<uint8_t> out(64, 0xEE);
    {
        FileSys::VectorVfsFile file{Pattern(16)};
        Check(file.Read(out.data(), 8, 12) == 4, "vector: read across the end counts what is left");
        Check(file.Read(out.data(), 8, 16) == 0, "vector: read at the end reads nothing");
        Check(file.Read(out.data(), 8, 1000) == 0, "vector: read past the end reads nothing");
        Check(file.ReadBytes(8, 1000).empty(), "vector: ReadBytes past the end is empty");
        const uint8_t byte{0x42};
        Check(file.Write(&byte, 1, std::numeric_limits<size_t>::max()) == 0,
              "vector: a write whose end wraps is refused");
        Check(file.GetSize() == 16, "vector: a refused write leaves the size");
        Check(file.Write(nullptr, 0, 32) == 0 && file.GetSize() == 32,
              "vector: a zero-length write at 32 grows the file to 32");
    }
    {
        const std::array<uint8_t, 16> bytes{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        FileSys::ArrayVfsFile<16> file{bytes};
        Check(file.Read(out.data(), 8, 12) == 4, "array: read across the end counts what is left");
        Check(file.Read(out.data(), 8, 1000) == 0, "array: read past the end reads nothing");
    }
    {
        FileSys::StaticVfsFile file{0xAB, 16};
        Check(file.Read(out.data(), 8, 12) == 4, "static: read across the end counts what is left");
        Check(file.Read(out.data(), 8, 1000) == 0, "static: read past the end reads nothing");
        Check(file.ReadBytes(8, 1000).empty(), "static: ReadBytes past the end is empty");
    }
    {
        // A 16-byte window at 16 of a 64-byte file, as a RomFS file is in its RomFS.
        const auto backing{std::make_shared<FileSys::VectorVfsFile>(Pattern(64))};
        FileSys::OffsetVfsFile window{backing, 16, 16};
        std::fill(out.begin(), out.end(), uint8_t{0xEE});
        Check(window.Read(out.data(), 8, 12) == 4 && out[0] == static_cast<uint8_t>(28 * 7 + 1),
              "window: read across its end counts what is left");
        std::fill(out.begin(), out.end(), uint8_t{0xEE});
        Check(window.Read(out.data(), 8, 20) == 0 && out[0] == 0xEE,
              "window: read past its end reads nothing (not the file after it)");
        Check(window.ReadBytes(8, 20).empty(), "window: ReadBytes past its end is empty");
    }
}

using FileSys::BucketTree;
using FileSys::CompressedStorage;
using FileSys::CompressionType;

Result FillWithFirstByte(void* dst, size_t dst_size, const void* src, size_t src_size) {
    std::memset(dst, src_size != 0 ? *static_cast<const uint8_t*>(src) : 0, dst_size);
    return ResultSuccess;
}

FileSys::DecompressorFunction GetDecompressor(CompressionType type) {
    return type == CompressionType::Lz4 ? &FillWithFirstByte : nullptr;
}

// A compressed section over `data`, `end` bytes once decompressed, with one bucket tree node.
std::shared_ptr<CompressedStorage> MakeSection(const std::vector<CompressedStorage::Entry>& entries,
                                               std::vector<uint8_t> data, int64_t end) {
    const int32_t count{static_cast<int32_t>(entries.size())};
    std::vector<uint8_t> node(static_cast<size_t>(CompressedStorage::QueryNodeStorageSize(count)));
    std::vector<uint8_t> table(static_cast<size_t>(CompressedStorage::QueryEntryStorageSize(count)));
    const BucketTree::NodeHeader offset_header{0, 1, end};
    const int64_t first_entry_set{0};
    std::memcpy(node.data(), &offset_header, sizeof(offset_header));
    std::memcpy(node.data() + sizeof(offset_header), &first_entry_set, sizeof(first_entry_set));
    const BucketTree::NodeHeader entry_header{0, count, end};
    std::memcpy(table.data(), &entry_header, sizeof(entry_header));
    std::memcpy(table.data() + sizeof(entry_header), entries.data(),
                entries.size() * sizeof(CompressedStorage::Entry));
    auto storage{std::make_shared<CompressedStorage>()};
    const Result result{storage->Initialize(
        std::make_shared<FileSys::VectorVfsFile>(std::move(data)),
        std::make_shared<FileSys::VectorVfsFile>(std::move(node)),
        std::make_shared<FileSys::VectorVfsFile>(std::move(table)), count, 0x10000, 0xA0000,
        &GetDecompressor, 0x4000, 0x4000, 32)};
    if (result.IsError()) {
        return nullptr;
    }
    return storage;
}

void Compressed() {
    // One uncompressed entry over 0x1000 bytes of data, in a section whose table claims 1 MiB.
    {
        const std::vector<uint8_t> data{Pattern(0x1000)};
        const auto section{MakeSection({{0, 0, CompressionType::None, 0x1000}}, data, 0x100000)};
        Check(section != nullptr, "uncompressed section opens");
        if (section) {
            std::vector<uint8_t> out(0x10000, 0xEE);
            Check(section->Read(out.data(), 0x800, 0x400) == 0x800 &&
                      std::memcmp(out.data(), data.data() + 0x400, 0x800) == 0,
                  "read inside the data");
            Check(section->Read(out.data(), out.size(), 0) == 0,
                  "read running past the data is refused, not counted in full");
            Check(section->Read(out.data(), 0x1000, 0x8000) == 0,
                  "read wholly past the data is refused");
        }
    }
    // An LZ4 block, then an uncompressed entry whose range runs past the data: the pooled path.
    {
        std::vector<uint8_t> data{Pattern(0x800)};
        data[0] = 0x31;
        const auto section{MakeSection(
            {{0, 0, CompressionType::Lz4, 0x100}, {0x10000, 0x100, CompressionType::None, 0x10000}},
            data, 0x20000)};
        Check(section != nullptr, "mixed section opens");
        if (section) {
            std::vector<uint8_t> out(0x20000, 0xEE);
            Check(section->Read(out.data(), 0x10000, 0) == 0x10000 && out[0xFFFF] == 0x31,
                  "LZ4 block reads");
            Check(section->Read(out.data(), 0x10400, 0) == 0x10400 &&
                      std::memcmp(out.data() + 0x10000, data.data() + 0x100, 0x400) == 0,
                  "pooled read of both entries inside the data");
            Check(section->Read(out.data(), out.size(), 0) == 0,
                  "pooled read of both entries past the data is refused");
        }
    }
    // A read longer than what is left of a valid section.
    {
        const std::vector<uint8_t> data{Pattern(0x1000)};
        const auto section{MakeSection({{0, 0, CompressionType::None, 0x1000}}, data, 0x1000)};
        Check(section != nullptr, "exact section opens");
        if (section) {
            std::vector<uint8_t> out(0x2000, 0xEE);
            Check(section->Read(out.data(), out.size(), 0x800) == 0x800 && out[0x800] == 0xEE,
                  "read past the section's end counts what is left");
            Check(section->Read(out.data(), out.size(), 0x1000) == 0,
                  "read at the section's end reads nothing");
        }
    }
}

void Integrity() {
    constexpr int64_t BLOCK{0x4000};
    const std::vector<uint8_t> data{Pattern(0x5000)};
    FileSys::IntegrityVerificationStorage storage;
    storage.Initialize(std::make_shared<FileSys::VectorVfsFile>(std::vector<uint8_t>(0x40)),
                       std::make_shared<FileSys::VectorVfsFile>(data), BLOCK, BLOCK, true);
    std::vector<uint8_t> out(0x4000, 0xEE);
    Check(storage.Read(out.data(), 0x200, 0x4F00) == 0x100, "integrity: read across the end counts the data");
    Check(std::memcmp(out.data(), data.data() + 0x4F00, 0x100) == 0, "integrity: the data is read");
    Check(out[0x100] == 0 && out[0x1FF] == 0, "integrity: the rest of the buffer is cleared");
    Check(out[0x200] == 0xEE && out.back() == 0xEE, "integrity: nothing is written after the buffer");
    Check(storage.Read(out.data(), 0x200, 0x4000) == 0x200, "integrity: a read inside the data is whole");
}
} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const auto run{[&](const char* name, void (*section)()) {
        if (argc < 2 || std::strcmp(argv[1], name) == 0) {
            try {
                section();
            } catch (const std::exception& e) {
                Check(false, std::string{name} + " threw: " + e.what());
            }
        }
    }};
    run("vfs", Vfs);
    run("compressed", Compressed);
    run("integrity", Integrity);
    if (failures != 0) {
        std::printf("fs bounds: %u failures\n", failures);
        return 1;
    }
    std::printf("fs bounds: all checks passed\n");
    return 0;
}
