// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// What inflate() of zlib hands to its fast loop for a block with its own Huffman tables
struct InflateInput {
    uint64_t hold;
    unsigned bits, length_bits, distance_bits;
    unsigned size, consumed;   // packed bytes, and those before the data of the block
    unsigned distance_table;   // first code of the second table
    uint32_t codes[1444];      // ENOUGH
};

// Packs `size` bytes in one block. Returns 0 when zlib chose another kind of block.
int MakeInflateInput(const uint8_t* text, unsigned size, uint8_t* packed, unsigned capacity, struct InflateInput* out);

#ifdef __cplusplus
}
#endif
