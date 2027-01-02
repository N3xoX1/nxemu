// SPDX-License-Identifier: GPL-2.0-or-later
// A database of 100 Miis, the most it can hold, is valid and must not be erased when it is loaded.
// The index found for a Mii is the one that gives this Mii back.

#include <cstdio>
#include <filesystem>

#include "core/hle/service/mii/mii_database_manager.h"
#include "core/hle/service/mii/types/store_data.h"
#include "yuzu_common/fs/file.h"
#include "yuzu_common/fs/path_util.h"

using namespace Service::Mii;

int main() {
    int failures{};
    const auto check{[&](bool ok, const char* label) {
        if (!ok) {
            ++failures;
            std::printf("FAIL: %s\n", label);
        }
    }};
    const std::filesystem::path root{std::filesystem::temp_directory_path() / "nxemu_test_mii_database"};
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "system/save/8000000000000030");
    Common::FS::SetYuzuPath(Common::FS::YuzuPath::NANDDir, root);
    if (Common::FS::GetYuzuPath(Common::FS::YuzuPath::NANDDir) != root) {
        std::printf("FAIL: the test would use the saves of the user\n");
        return 1;
    }

    NintendoFigurineDatabase database{};
    database.CleanDatabase();
    for (std::size_t i = 0; i < MaxDatabaseLength; ++i) {
        StoreData mii{};
        mii.BuildRandom(Age::All, Gender::All, Race::All);
        database.Add(mii);
    }
    DatabaseManager manager;
    check(manager.MountSaveData().IsSuccess(), "the save opens");
    {
        const Common::FS::IOFile file{root / "system/save/8000000000000030/MiiDatabase.dat",
                                      Common::FS::FileAccessMode::Write, Common::FS::FileType::BinaryFile};
        check(file.Write(database) == 1, "the database is written");
    }
    DatabaseSessionMetadata metadata{};
    bool is_broken{};
    check(manager.Initialize(metadata, is_broken).IsSuccess() && !is_broken, "the database loads");
    check(manager.GetCount(metadata) == MaxDatabaseLength, "a full database keeps its Miis");
    for (uint32_t i = 0; i < manager.GetCount(metadata); ++i) {
        StoreData mii{};
        manager.Get(mii, i, metadata);
        uint32_t index{~0U};
        check(manager.FindIndex(metadata, index, mii.GetCreateId()).IsSuccess() && index == i,
              "the index of a Mii is its position");
    }
    std::filesystem::remove_all(root);
    if (failures == 0) {
        std::printf("Mii database: all checks passed\n");
    }
    return failures == 0 ? 0 : 1;
}
