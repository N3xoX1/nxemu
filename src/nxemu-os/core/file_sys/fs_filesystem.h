// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>

#include "yuzu_common/common_funcs.h"
#include <cstdint>

namespace FileSys {

enum class OpenDirectoryMode : uint64_t {
    Directory = (1 << 0),
    File = (1 << 1),

    All = (Directory | File),

    NotRequireFileSize = (1ULL << 31),
};
DECLARE_ENUM_FLAG_OPERATORS(OpenDirectoryMode)

enum class DirectoryEntryType : uint8_t {
    Directory = 0,
    File = 1,
};

enum class CreateOption : uint8_t {
    None = (0 << 0),
    BigFile = (1 << 0),
};

struct FileSystemAttribute {
    uint8_t dir_entry_name_length_max_defined;
    uint8_t file_entry_name_length_max_defined;
    uint8_t dir_path_name_length_max_defined;
    uint8_t file_path_name_length_max_defined;
    uint8_t utf16_create_dir_path_len_max_defined;
    uint8_t utf16_delete_dir_path_len_max_defined;
    uint8_t utf16_rename_src_dir_path_len_max_defined;
    uint8_t utf16_rename_dest_dir_path_len_max_defined;
    uint8_t utf16_open_dir_path_len_max_defined;
    uint8_t utf16_dir_entry_name_length_max_defined;
    uint8_t utf16_file_entry_name_length_max_defined;
    uint8_t utf16_dir_path_name_length_max_defined;
    uint8_t utf16_file_path_name_length_max_defined;
    INSERT_PADDING_BYTES_NOINIT(0x1B);
    int32_t dir_entry_name_length_max;
    int32_t file_entry_name_length_max;
    int32_t dir_path_name_length_max;
    int32_t file_path_name_length_max;
    int32_t utf16_create_dir_path_length_max;
    int32_t utf16_delete_dir_path_length_max;
    int32_t utf16_rename_src_dir_path_length_max;
    int32_t utf16_rename_dest_dir_path_length_max;
    int32_t utf16_open_dir_path_length_max;
    int32_t utf16_dir_entry_name_length_max;
    int32_t utf16_file_entry_name_length_max;
    int32_t utf16_dir_path_name_length_max;
    int32_t utf16_file_path_name_length_max;
    INSERT_PADDING_BYTES_NOINIT(0x64);
};
static_assert(sizeof(FileSystemAttribute) == 0xC0, "FileSystemAttribute has incorrect size");
static_assert(offsetof(FileSystemAttribute, dir_entry_name_length_max) == 0x28,
              "FileSystemAttribute has incorrect field offsets");
static_assert(offsetof(FileSystemAttribute, utf16_create_dir_path_length_max) == 0x38,
              "FileSystemAttribute has incorrect field offsets");
static_assert(offsetof(FileSystemAttribute, utf16_dir_entry_name_length_max) == 0x4C,
              "FileSystemAttribute has incorrect field offsets");
static_assert(offsetof(FileSystemAttribute, utf16_file_path_name_length_max) == 0x58,
              "FileSystemAttribute has incorrect field offsets");

} // namespace FileSys
