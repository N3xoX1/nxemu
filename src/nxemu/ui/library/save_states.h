#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <vector>

// The save states of each game: files in a folder of the game, named after the time they were made.
namespace SaveStates
{
struct Entry
{
    std::filesystem::path path;
    int64_t time; // Unix time
};

constexpr size_t kKept = 5;
constexpr uint64_t kKeptBytes = 4ULL << 30; // A state of a large game takes 1 GiB

std::filesystem::path Directory(uint64_t programId);
std::filesystem::path NewFile(uint64_t programId);
std::vector<Entry> List(uint64_t programId); // newest first, at most kKept
// Keeps the newest state, and up to kKept of them while they take keptBytes at most.
void RemoveOld(uint64_t programId, uint64_t keptBytes = kKeptBytes);
} // namespace SaveStates
