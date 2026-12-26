// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <string>
#include <string_view>

namespace VideoCommon::ShaderProfile
{
// Decodes LZMA to exactly `size` bytes: five bytes of properties, then the stream, as Unity bundles
// and IGA archives store it. Throws when it is damaged.
std::string DecodeLzma(std::string_view data, size_t size);
} // namespace VideoCommon::ShaderProfile
