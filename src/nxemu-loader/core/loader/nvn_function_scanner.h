// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// NVN is the Switch's graphics library. It is linked into the game itself, normally in the "sdk" module.
namespace Loader::NvnFunctionScanner
{
struct Extent
{
    uint32_t offset{};
    uint32_t size{};
};

struct Module
{
    std::span<const uint8_t> unrelocated_image;
    Extent text;
    Extent rodata;
    Extent api_info_in_rodata;
    Extent dynstr_in_rodata;
    Extent dynsym_in_rodata;
};

struct Function
{
    std::string name;
    uint32_t image_offset{};
};

enum class Status
{
    NoLibrary,
    NotRecognised,
    Found,
};

struct Result
{
    Status status{Status::NoLibrary};
    std::string version;
    std::vector<Function> functions;
    std::chrono::microseconds elapsed{};

    // Mods are applied after the scan: check the instructions at the offset before replacing them.
    std::optional<uint32_t> FindImageOffset(std::string_view name) const;
};

// Driver extensions (nvn...NVX) are never found: NVN looks them up outside of its function table.
Result Scan(const Module & module);
} // namespace Loader::NvnFunctionScanner
