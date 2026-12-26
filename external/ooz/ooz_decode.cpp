// SPDX-License-Identifier: GPL-3.0-or-later
#include "ooz_decode.h"

#include <cstring>
#include <memory>

namespace Ooz {

int Kraken_Decompress(const unsigned char* src, size_t src_len, unsigned char* dst, size_t dst_len);

bool Decompress(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) {
    // The decoder copies in steps of 8 and 16 bytes, so it may touch bytes around both buffers.
    constexpr size_t Slack = 64;
    constexpr size_t MaxLen = 256u * 1024u * 1024u;
    if (!src || !dst || src_len < 2 || dst_len == 0 || src_len > MaxLen || dst_len > MaxLen)
        return false;
    // A block header starts with 0x8C or 0xCC.
    if ((src[0] & 0x3f) != 0x0c)
        return false;
    const std::unique_ptr<uint8_t[]> in = std::make_unique_for_overwrite<uint8_t[]>(Slack + src_len + Slack);
    std::memset(in.get(), 0, Slack);
    std::memcpy(in.get() + Slack, src, src_len);
    std::memset(in.get() + Slack + src_len, 0, Slack);
    const std::unique_ptr<uint8_t[]> out = std::make_unique_for_overwrite<uint8_t[]>(dst_len + Slack);
    const int got = Kraken_Decompress(in.get() + Slack, src_len, out.get(), dst_len);
    if (got < 0 || static_cast<size_t>(got) != dst_len)
        return false;
    std::memcpy(dst, out.get(), dst_len);
    return true;
}

} // namespace Ooz
