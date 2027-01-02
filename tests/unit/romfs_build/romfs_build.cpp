// SPDX-License-Identifier: GPL-2.0-or-later
// The RomFS that is built for a game with mods, read the way the console does: a file is found by the
// hash of its name, whose bytes are unsigned (romfs_dev.c of libnx), also when the name is not ASCII.
// Empty files stay before the file they share an offset with, so nothing hides its contents.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/file_sys/fsmitm_romfsbuild.h"
#include "core/file_sys/vfs/vfs_vector.h"

namespace {
unsigned failures{};

void Check(bool ok, const std::string& label) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", label.c_str());
    }
}

std::vector<uint8_t> Contents(size_t index) {
    return std::vector<uint8_t>(index % 3 == 0 ? 20 + index % 50 : 0, static_cast<uint8_t>(index + 1));
}

template <typename T>
T Read(const std::vector<uint8_t>& image, uint64_t offset) {
    T value{};
    if (offset + sizeof(T) <= image.size()) {
        std::memcpy(&value, image.data() + offset, sizeof(T));
    }
    return value;
}

// The offset in the file table of a file of the root directory, or -1
int64_t Find(const std::vector<uint8_t>& image, const std::string& name) {
    const uint64_t hash_table{Read<uint64_t>(image, 0x28)};
    const uint64_t buckets{Read<uint64_t>(image, 0x30) / sizeof(uint32_t)};
    const uint64_t file_table{Read<uint64_t>(image, 0x38)};
    uint32_t hash{123456789}; // The root directory is at offset 0
    for (const char c : name) {
        hash = (hash >> 5) | (hash << 27);
        hash ^= static_cast<unsigned char>(c);
    }
    uint32_t entry{Read<uint32_t>(image, hash_table + hash % buckets * sizeof(uint32_t))};
    while (entry != 0xFFFFFFFF) {
        const uint64_t at{file_table + entry};
        const uint32_t size{Read<uint32_t>(image, at + 0x1C)};
        if (at + 0x20 + size > image.size()) {
            return -1;
        }
        if (name == std::string(reinterpret_cast<const char*>(image.data() + at + 0x20), size)) {
            return static_cast<int64_t>(at);
        }
        entry = Read<uint32_t>(image, at + 0x18);
    }
    return -1;
}
} // namespace

int main() {
    std::vector<std::string> names;
    std::vector<FileSys::VirtualFile> files;
    for (size_t i = 0; i < 1500; ++i) {
        std::string name{(i % 2 == 0 ? "donn\xC3\xA9" "es_" : "data_") + std::to_string(i)};
        files.push_back(std::make_shared<FileSys::VectorVfsFile>(Contents(i), name));
        names.push_back(std::move(name));
    }
    FileSys::RomFSBuildContext context{std::make_shared<FileSys::VectorVfsDirectory>(files)};
    const std::vector<std::pair<uint64_t, FileSys::VirtualFile>> parts{context.Build()};

    std::vector<uint8_t> image;
    uint64_t end{};
    for (const auto& [offset, file] : parts) {
        Check(offset >= end, "part at " + std::to_string(offset) + " starts before the end of the last one");
        end = offset + file->GetSize();
        image.resize(end);
        file->Read(image.data() + offset, file->GetSize(), 0);
    }
    for (size_t i = 0; i < names.size(); ++i) {
        const int64_t entry{Find(image, names[i])};
        Check(entry >= 0, "file " + std::to_string(i) + " is found by its name");
        if (entry < 0) {
            continue;
        }
        const std::vector<uint8_t> expected{Contents(i)};
        const uint64_t offset{Read<uint64_t>(image, 0x48) + Read<uint64_t>(image, entry + 8)};
        const uint64_t size{Read<uint64_t>(image, entry + 16)};
        Check(size == expected.size() && offset + size <= image.size() &&
                  std::memcmp(image.data() + offset, expected.data(), size) == 0,
              "file " + std::to_string(i) + " has its contents");
    }
    if (failures == 0) {
        std::printf("RomFS build: all checks passed\n");
    }
    return failures == 0 ? 0 : 1;
}
