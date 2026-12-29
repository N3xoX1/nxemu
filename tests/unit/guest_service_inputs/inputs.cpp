// SPDX-License-Identifier: GPL-2.0-or-later
// What a game can hand to services: an avatar that is not an image, a time buffer without room, and
// cache storages with an index.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "common/stb.h"
#include "core/hle/service/psc/time/time_zone.h"
#include "nxemu-loader/core/file_sys/romfs.h"
#include "nxemu-loader/core/file_sys/save_transaction.h"
#include "nxemu-loader/core/file_sys/savedata_factory.h"
#include "nxemu-loader/core/file_sys/vfs/vfs_real.h"
#include "yuzu_common/logging/log.h"

// vfs_types.cpp refers to it, and no test opens a RomFS
FileSys::VirtualDir FileSys::ExtractRomFS(VirtualFile) {
    return nullptr;
}

namespace {
#include "avatar.inc"

void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

void TestAvatar() {
    std::vector<std::uint8_t> empty;
    Check(!SanitizeJPEGImageSize(empty), "an empty file is not an avatar");
    std::vector<std::uint8_t> text(4096, 'x');
    Check(!SanitizeJPEGImageSize(text), "text is not an avatar");

    const std::vector<std::uint8_t> pixels(64 * 32 * 3, 0x80);
    std::vector<std::uint8_t> image;
    Check(stbi_write_jpg_to_func(JPGToMemory, &image, 64, 32, 3, pixels.data(), 90) != 0, "write a small image");
    std::vector<std::uint8_t> truncated(image.begin(), image.begin() + 16);
    Check(!SanitizeJPEGImageSize(truncated), "a truncated header is not an avatar");
    Check(SanitizeJPEGImageSize(image), "a small image is an avatar");
    int width = 0, height = 0, channels = 0;
    Check(stbi_info_from_memory(image.data(), static_cast<int>(image.size()), &width, &height, &channels) != 0
              && width == 256 && height == 256,
          "an avatar is resized to 256x256");
}

void TestPosixTime() {
    using namespace Service::PSC::Time;
    TimeZone time_zone;
    Tz::Rule utc{};
    utc.typecnt = 1;
    const CalendarTime calendar{.year = 1970, .month = 1, .day = 2, .hour = 0, .minute = 0, .second = 5};
    std::uint32_t count = 0;
    // The buffer has no room: nothing may be written, not even next to it
    std::vector<std::int64_t> guard(1, -1);
    Check(time_zone.ToPosixTime(count, std::span<std::int64_t>{guard}.first(0), 0, calendar, utc) == ResultInvalidArgument, "an empty buffer is refused");
    Check(guard[0] == -1, "nothing is written to an empty buffer");
    std::vector<std::int64_t> times(1, -1);
    // The size the caller states is larger than the buffer
    Check(time_zone.ToPosixTime(count, times, 2, calendar, utc) == ResultSuccess && count == 1 && times[0] == 86405, "one time fits");
}

void TestCacheStorage() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / fmt::format("nxemu_cache_storage_{}", static_cast<const void*>(&root));
    fs::create_directories(root);
    {
        FileSys::RealVfsFilesystem vfs;
        const FileSys::VirtualDir directory = vfs.OpenDirectory(root.string(), VirtualFileOpenMode::ReadWrite);
        Check(directory != nullptr, "open the save directory");
        FileSys::SaveDataFactory factory{0x0100000000010000, directory};
        SaveDataAttribute attribute{};
        attribute.type = SaveDataType::Cache;
        for (const std::uint16_t index : {0, 1, 8}) {
            attribute.index = index;
            const FileSys::VirtualDir storage = factory.Open(SaveDataSpaceId::User, attribute);
            Check(storage != nullptr, "open a cache storage");
            Check(storage->GetFiles().empty() && storage->GetSubdirectories().empty(), "a new cache storage holds nothing of the others");
            Check(storage->CreateFile("songs") != nullptr, "write to a cache storage");
            Check(FileSys::CommitSaves(std::span{&storage, 1}), "commit a cache storage");
        }
    }
    Check(fs::exists(root / "user/save/cache/0100000000010000"), "the first cache storage keeps its folder");
    fs::remove_all(root);
}
} // namespace

int main() {
    TestAvatar();
    TestPosixTime();
    TestCacheStorage();
    std::puts("guest service inputs: OK");
}
