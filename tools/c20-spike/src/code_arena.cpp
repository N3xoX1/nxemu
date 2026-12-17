// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <cstring>

#include "backends.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace C20 {

namespace {
constexpr size_t kSlotBytes = 1u << 20;  // 1 MiB = 131,072 call slots
constexpr size_t kCodeBytes = 64u << 20;
}  // namespace

CodeArena::CodeArena() {
    capacity = kCodeBytes;
    const size_t total = kSlotBytes + kCodeBytes;
#ifdef _WIN32
    reservation = static_cast<u8*>(VirtualAlloc(nullptr, total, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
#else
    void* p = mmap(nullptr, total, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    reservation = p == MAP_FAILED ? nullptr : static_cast<u8*>(p);
#endif
    if (reservation) {
        slot_base = reinterpret_cast<u64*>(reservation);
        slot_count = kSlotBytes / sizeof(u64);
        code_base = reservation + kSlotBytes;
    }
}

CodeArena::~CodeArena() {
    if (!reservation) return;
#ifdef _WIN32
    VirtualFree(reservation, 0, MEM_RELEASE);
#else
    munmap(reservation, kSlotBytes + kCodeBytes);
#endif
}

u8* CodeArena::Alloc(size_t size) {
    if (!code_base) return nullptr;
    used = (used + 63) & ~size_t{63};
    if (used + size > capacity) {
        return nullptr;
    }
    u8* p = code_base + used;
    used += size;
    return p;
}

u8* CodeArena::Place(const u8* code, size_t size) {
    u8* p = Alloc(size);
    if (p) {
        std::memcpy(p, code, size);
    }
    return p;
}

void CodeArena::Seal(u8*, size_t) {}

void CodeArena::SyncSlots(const std::vector<u64>& slots) const {
    if (!slot_base || slots.empty()) return;
    const size_t n = std::min(slots.size(), slot_count);
    std::memcpy(slot_base, slots.data(), n * sizeof(u64));
}

}  // namespace C20
