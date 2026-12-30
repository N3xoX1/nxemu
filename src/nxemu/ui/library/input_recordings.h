#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// The recorded inputs of each game: files in a folder of the game, named after the time they were made.
// The user can rename them.
namespace InputRecordings
{
struct Entry
{
    std::filesystem::path path;
    std::string name; // the date, or the name that the user gave
    bool hasState;    // it began in a running game, whose state is next to it
};

constexpr size_t kListed = 10;

std::filesystem::path Directory(uint64_t programId);
std::filesystem::path NewFile(uint64_t programId);
std::filesystem::path StateFile(const std::filesystem::path & recording);
std::vector<Entry> List(uint64_t programId); // newest first, at most kListed
} // namespace InputRecordings
