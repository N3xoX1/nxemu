// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include "inflate_input.h"

#include <string.h>

// In this order: the private headers of zlib lean on each other
#include "zutil.h"

#include "inftrees.h"

#include "inflate.h"

int MakeInflateInput(const uint8_t* text, unsigned size, uint8_t* packed, unsigned capacity, struct InflateInput* out) {
    z_stream s;
    const struct inflate_state* state;
    uint8_t unused[1];
    int ok;
    memset(&s, 0, sizeof(s));
    if (deflateInit2(&s, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return 0;
    s.next_in = (z_const Bytef*)text;
    s.avail_in = size;
    s.next_out = packed;
    s.avail_out = capacity;
    ok = deflate(&s, Z_FINISH) == Z_STREAM_END;
    out->size = (unsigned)s.total_out;
    deflateEnd(&s);
    if (!ok) return 0;

    memset(&s, 0, sizeof(s));
    if (inflateInit2(&s, -15) != Z_OK) return 0;
    s.next_in = packed;
    s.avail_in = out->size;
    s.next_out = unused;
    s.avail_out = sizeof(unused);
    ok = inflate(&s, Z_TREES) == Z_OK;  // stops after the tables of the first block
    state = (const struct inflate_state*)s.state;
    ok = ok && state->last && state->lencode == state->codes && state->distcode > state->codes && state->distcode < state->codes + ENOUGH;
    if (ok) {
        out->consumed = (unsigned)s.total_in;
        out->hold = state->hold;
        out->bits = state->bits;
        out->length_bits = state->lenbits;
        out->distance_bits = state->distbits;
        out->distance_table = (unsigned)(state->distcode - state->codes);
        // zlib leaves the rest of the table as it was allocated
        memset(out->codes, 0, sizeof(out->codes));
        memcpy(out->codes, state->codes, (size_t)(state->next - state->codes) * sizeof(code));
    }
    inflateEnd(&s);
    return ok;
}
