// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

// Where Unity games keep their shaders: asset bundles (UnityFS) of LZ4 or LZMA blocks hold serialized
// files, whose Shader objects hold LZ4 segments of programs. The program layout itself is read by
// ScanBytes. Layouts from Peanuts Native's unityfs.py (GPL-3.0).
namespace VideoCommon::ShaderProfile::Unity
{
using Read = std::function<std::string(uint64_t offset, uint64_t size)>;
bool IsBundle(std::string_view data);
// Calls `file` with each serialized file of a bundle, in pieces when it is large; the bundle's
// media files are not unpacked. Throws when the bundle cannot be read.
void BundleFiles(uint64_t size, const Read & read, const std::function<void(std::string_view)> & file);
// Calls `decoded` with each program segment of the Shader objects in `data`, found by the
// tables before them. Returns the decoded size.
uint64_t ShaderSegments(std::string_view data, const std::function<void(std::string_view)> & decoded);
} // namespace VideoCommon::ShaderProfile::Unity
