// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <stdexcept>
#include <utility>

#include "yuzu_video_core/multi_level_page_table.h"
#include "common/virtual_buffer.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace {
void Check(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

void CheckMultiLevelPageTableLifetime() {
    Common::MultiLevelPageTable<uint32_t> first{32, 8, 12};
    Common::MultiLevelPageTable<uint32_t> second{32, 8, 12};
    first.ReserveRange(0, 0x10000);
    second.ReserveRange(0x1000000, 0x10000);
    first[0] = 0x12345678u;
    second[0x1000000 >> 12] = 0x87654321u;

    auto* const first_raw = first.data();
    first = std::move(second);
    Check(first[0x1000000 >> 12] == 0x87654321u, "move-assigned multi-level page table lost data");
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info{};
    Check(VirtualQuery(first_raw, &info, sizeof(info)) && info.State == MEM_FREE,
          "old multi-level page table survived move assignment");
#else
    (void)first_raw;
#endif

    Common::MultiLevelPageTable<uint32_t> moved{std::move(first)};
    Check(moved[0x1000000 >> 12] == 0x87654321u, "move-constructed multi-level page table lost data");
}

// The last range ends where the address space does: its end is past the first level. Reserving
// a chunk must not allocate the one after it either.
void CheckMultiLevelPageTableEnd() {
    Common::MultiLevelPageTable<uint32_t> table{32, 8, 12};
    table.ReserveRange(0xFFFFF000, 0x1000);
    table[0xFFFFF] = 7;
    Check(table[0xFFFFF] == 7, "the last page is not reserved");
    table.ReserveRange(0x1000000, 0x1000000);
    table.ReserveRange(0x3000000, 0);
    table[0x1FFFFFF >> 12] = 9;
    Check(table[0x1FFFFFF >> 12] == 9, "the end of a chunk is not reserved");
}

#ifdef _WIN32
void CheckGuardLifetime() {
    constexpr size_t Size = 64 << 20;
    Common::VirtualBuffer<uint8_t> destination(Size);
    Common::VirtualBuffer<uint8_t> source(Size);
    auto* old = destination.data();
    Common::GuardUntouchedPages(old, Size);
    Common::GuardUntouchedPages(source.data(), Size);
    destination = std::move(source);
    MEMORY_BASIC_INFORMATION info{};
    Check(VirtualQuery(old, &info, sizeof(info)) && info.State == MEM_FREE,
          "old mapping survived move");
    destination[Size - 1] = 42;
    Check(destination[Size - 1] == 42, "moved guard page inaccessible");
}

void CheckLazyCommitLifetime() {
    for (const size_t size : {size_t{4} << 20, size_t{64} << 20}) {
        Common::VirtualBuffer<uint8_t> buf;
        buf.resize_lazy(size);
        MEMORY_BASIC_INFORMATION info{};
        Check(VirtualQuery(buf.data(), &info, sizeof(info)) && info.State == MEM_RESERVE,
              "lazy buffer was committed upfront");
        // Reading an untouched page must fault-commit a zeroed chunk without committing the rest.
        Check(buf[0] == 0, "lazy read was not zero");
        buf[size - 1] = 73;
        Check(buf[size - 1] == 73, "lazy write failed");
        Check(VirtualQuery(buf.data(), &info, sizeof(info)) && info.State == MEM_COMMIT,
              "touched start chunk not committed");
        Check(VirtualQuery(buf.data() + (size / 2), &info, sizeof(info)) &&
                  info.State == MEM_RESERVE,
              "untouched middle chunk was committed");
        auto* raw = buf.data();
        Common::VirtualBuffer<uint8_t> moved = std::move(buf);
        Check(moved[size - 1] == 73, "moved lazy buffer lost contents");
        moved.resize_lazy(0);
        Check(VirtualQuery(raw, &info, sizeof(info)) && info.State == MEM_FREE,
              "freed lazy buffer still mapped");
    }
}
#endif
} // namespace

int main() {
    CheckMultiLevelPageTableLifetime();
    CheckMultiLevelPageTableEnd();
#ifdef _WIN32
    CheckGuardLifetime();
    CheckLazyCommitLifetime();
#endif
}
