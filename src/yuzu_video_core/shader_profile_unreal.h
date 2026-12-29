// SPDX-License-Identifier: GPL-3.0-or-later
// Where Unreal Engine games keep their shaders: IoStore containers (.utoc and .ucas) and version 11
// .pak files, compressed with Oodle, zlib, LZ4 or zstd. Encrypted files are left out; a .pak that only
// encrypts the list of its files still has its shaders in the clear, and tells where they are.
// Layouts from BananaNative's and Peanuts Native's uepak.py (GPL-3.0).
#pragma once
#include "yuzu_video_core/shader_profile_archives.h"
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace VideoCommon::ShaderProfile::Unreal
{
struct ContainerFile
{
    std::string name;
    uint64_t size{};
    ReadBytes read;
};
// `bytes` gets packages, where programs written close together are drawn together.
struct Output : SearchOutput
{
    // The programs found in some bytes, by key, with where each starts in them.
    using Found = std::vector<std::pair<size_t, std::string>>;
    // Shaders of a library, whose order says nothing: its materials come after them.
    std::function<Found(std::string_view bytes, const std::string & origin)> library;
    // The programs compiled for one material, in the library's order. The game draws the vertex and
    // fragment programs of a material together.
    std::function<void(const std::vector<std::string> & keys)> material;
};
// Both return the indices of the files that need no other search.
std::set<size_t> ScanIoStore(const std::vector<ContainerFile> & files, const Output & out);
std::set<size_t> ScanPaks(const std::vector<ContainerFile> & files, const Output & out);
// Shaders compressed one by one inside a package (Harvest::DecodeUnrealShaders and Oodle tables).
// `decoded` sees many at a time. Returns the decoded size.
uint64_t DecodeShaders(std::string_view data, const std::function<void(std::string_view)> & decoded);
} // namespace VideoCommon::ShaderProfile::Unreal
