#pragma once

#include "core/file_sys/vfs/vfs_types.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

enum class FirmwareZipResult
{
    Extracted,
    NotAnArchive,
    Cancelled,
    Failed,
    // acceptsHeader refused an entry: nothing was extracted.
    Refused,
};

// acceptsHeader sees the first headerSize bytes of each entry that long before anything is extracted.
FirmwareZipResult ExtractFirmwareZip(const FileSys::VirtualFile & zip_file, const std::filesystem::path & destination_directory,
                                     const std::function<std::string(std::string_view)> & nameOf,
                                     const std::function<bool(uint64_t, uint64_t)> & progress, size_t headerSize,
                                     const std::function<bool(std::string_view, const uint8_t *)> & acceptsHeader);
