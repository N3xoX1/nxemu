// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "nxemu/ui/library/save_states.h"
#include "yuzu_common/fs/path_util.h"

namespace
{

constexpr uint64_t Game = 0x0100000000001000;
int failures = 0;

void Check(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAILED: %s\n", what);
        ++failures;
    }
}

void Write(const char * name, size_t size)
{
    std::ofstream(SaveStates::Directory(Game) / name, std::ios::binary) << std::string(size, 'x');
}

// The times of the states that are left, newest first
std::vector<int64_t> Left()
{
    std::vector<int64_t> times;
    for (const SaveStates::Entry & state : SaveStates::List(Game))
    {
        times.push_back(state.time);
    }
    return times;
}

} // namespace

int main()
{
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "nxemu_test_save_states";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    Common::FS::SetYuzuPath(Common::FS::YuzuPath::YuzuDir, root);
    std::filesystem::create_directories(SaveStates::Directory(Game));

    for (const char * name : {"1.nxstate", "2.nxstate", "3.nxstate", "4.nxstate", "5.nxstate", "6.nxstate", "7.nxstate"})
    {
        Write(name, 100);
    }
    Write("my boss fight.nxstate", 100);

    SaveStates::RemoveOld(Game);
    Check(Left() == std::vector<int64_t>{7, 6, 5, 4, 3}, "the newest states stay");
    SaveStates::RemoveOld(Game, 300);
    Check(Left() == std::vector<int64_t>{7, 6, 5}, "older states go when they take too much space");
    Write("8.nxstate", 1000);
    SaveStates::RemoveOld(Game, 300);
    Check(Left() == std::vector<int64_t>{8}, "the newest state stays, whatever its size");
    Check(std::filesystem::exists(SaveStates::Directory(Game) / "my boss fight.nxstate"), "a state that the user renamed stays");

    std::filesystem::remove_all(root);
    return failures == 0 ? 0 : 1;
}
