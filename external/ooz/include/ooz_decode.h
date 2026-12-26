// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

namespace Ooz {
// Decompresses an Oodle Kraken / Mermaid / Selkie stream into dst[0..dst_len). Returns true iff the
// stream decodes to exactly dst_len bytes. Any input is safe: damaged data returns false.
bool Decompress(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len);
} // namespace Ooz
