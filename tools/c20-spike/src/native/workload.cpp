// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// The guest side of workload.inc: one image at a fixed address, with its table of entries first.
#include "workload.inc"

extern "C" {
void* memset(void* to, int v, unsigned long n) {
    volatile unsigned char* p = static_cast<unsigned char*>(to);
    while (n--) *p++ = static_cast<unsigned char>(v);
    return to;
}
void* memcpy(void* to, const void* from, unsigned long n) {
    volatile unsigned char* p = static_cast<unsigned char*>(to);
    const unsigned char* q = static_cast<const unsigned char*>(from);
    while (n--) *p++ = *q++;
    return to;
}
#define WORK_ENTRY(name) &Work::Case##name,
__attribute__((section(".entries"), used)) Work::u64 (*const g_entries[])(Work::Heap*) = {WORK_LIST(WORK_ENTRY)};
}
