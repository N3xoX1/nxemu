// SPDX-License-Identifier: GPL-2.0-or-later
// The legacy rules are the permission expressions of each memory.cpp protection path before
// HostPagePermission replaced them, for read-write guest memory
#include <array>
#include <cstdio>
#include <stdexcept>
#include <vector>
#include "nxemu-os/core/guest_page_protection.h"

namespace {

using Common::MemoryPermission;
using Core::Memory::GpuPageWatch;
using Core::Memory::GuestPermissionCursor;
using Core::Memory::GuestPermissionRange;
using Core::Memory::HostPagePermission;
using Core::Memory::HostProtectionMode;
using Core::Memory::ProtectRuns;

constexpr MemoryPermission None{};
constexpr MemoryPermission Read = MemoryPermission::Read;
constexpr MemoryPermission ReadWrite = MemoryPermission::ReadWrite;
constexpr u64 Page = 0x1000;

unsigned checks{};

void Check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        throw std::runtime_error(what);
    }
}

std::vector<GpuPageWatch> AllWatches() {
    std::vector<GpuPageWatch> watches;
    for (const bool cached : {false, true}) {
        for (const bool read_cached : {false, true}) {
            for (const bool write_protected : {false, true}) {
                watches.push_back({cached, read_cached, write_protected});
            }
        }
    }
    return watches;
}

void TestReadCachedRegion() {
    const HostProtectionMode mode{.write_tracking = false, .deny_cached_reads = false};
    for (const GpuPageWatch& watch : AllWatches()) {
        const MemoryPermission legacy = watch.read_cached ? None : watch.cached ? Read : ReadWrite;
        Check(HostPagePermission(watch, mode, ReadWrite) == legacy,
              "read-cached region matches its legacy rule");
    }
}

void TestTrackedRegion() {
    const HostProtectionMode mode{.write_tracking = true, .deny_cached_reads = false};
    for (const GpuPageWatch& watch : AllWatches()) {
        if (!watch.read_cached && !watch.write_protected) {
            continue;
        }
        const MemoryPermission legacy = watch.read_cached ? None : !watch.cached ? ReadWrite : Read;
        Check(HostPagePermission(watch, mode, ReadWrite) == legacy,
              "tracked region matches its legacy rule");
    }
}

void TestWholeRegion() {
    for (const bool reactive : {false, true}) {
        const HostProtectionMode mode{.write_tracking = false, .deny_cached_reads = reactive};
        for (const bool cached : {false, true}) {
            MemoryPermission legacy{};
            if (!(cached && reactive)) {
                legacy |= Read;
            }
            if (!cached) {
                legacy |= MemoryPermission::Write;
            }
            const GpuPageWatch watch{.cached = cached, .read_cached = false, .write_protected = false};
            Check(HostPagePermission(watch, mode, ReadWrite) == legacy,
                  "whole region matches its legacy rule");
        }
    }
}

void TestReadCachedTransition() {
    for (const bool write_tracking : {false, true}) {
        const HostProtectionMode mode{.write_tracking = write_tracking, .deny_cached_reads = false};
        for (const bool now_read_cached : {false, true}) {
            for (const bool deferred_uncache_ran : {false, true}) {
                if (now_read_cached && deferred_uncache_ran) {
                    continue;
                }
                for (const bool write_protected : {false, true}) {
                    const MemoryPermission legacy =
                        now_read_cached                           ? None
                        : deferred_uncache_ran                    ? ReadWrite
                        : write_tracking && !write_protected      ? ReadWrite
                                                                  : Read;
                    const GpuPageWatch watch{.cached = !deferred_uncache_ran,
                                             .read_cached = now_read_cached,
                                             .write_protected = write_protected};
                    Check(HostPagePermission(watch, mode, ReadWrite) == legacy,
                          "read-cached transition matches its legacy rule");
                }
            }
        }
    }
}

void TestWriteProtectedTransition() {
    const HostProtectionMode mode{.write_tracking = true, .deny_cached_reads = false};
    for (const bool now_protected : {false, true}) {
        const MemoryPermission legacy = now_protected ? Read : ReadWrite;
        const GpuPageWatch watch{.cached = true, .read_cached = false, .write_protected = now_protected};
        Check(HostPagePermission(watch, mode, ReadWrite) == legacy,
              "write-protected transition matches its legacy rule");
    }
}

void TestGuestPermission() {
    for (const bool write_tracking : {false, true}) {
        for (const bool deny_cached_reads : {false, true}) {
            const HostProtectionMode mode{write_tracking, deny_cached_reads};
            for (const GpuPageWatch& watch : AllWatches()) {
                const MemoryPermission full = HostPagePermission(watch, mode, ReadWrite);
                for (const MemoryPermission guest : {None, Read, ReadWrite}) {
                    Check(HostPagePermission(watch, mode, guest) == (full & guest),
                          "the guest permission caps the host permission");
                }
                const MemoryPermission executable = full == None ? None : full | MemoryPermission::Execute;
                Check(HostPagePermission(watch, mode, ReadWrite | MemoryPermission::Execute) == executable,
                      "a page the host can read keeps the guest's execute permission");
            }
        }
    }
    const GpuPageWatch released{.cached = false, .read_cached = false, .write_protected = false};
    Check(HostPagePermission(released, {}, Read) == Read,
          "a released page gets the guest's read-only permission back");
    Check(HostPagePermission(released, {}, Read | MemoryPermission::Execute) == (Read | MemoryPermission::Execute),
          "a released code page gets the guest's read-execute permission back");
}

void TestGuestPermissionCursor() {
    const std::array<GuestPermissionRange, 2> ranges{{
        {2 * Page, 4 * Page, Read},
        {6 * Page, 7 * Page, None},
    }};
    GuestPermissionCursor cursor{ranges};
    const std::array<MemoryPermission, 8> expected{ReadWrite, ReadWrite, Read, Read,
                                                   ReadWrite, ReadWrite, None, ReadWrite};
    for (u64 page = 0; page < expected.size(); ++page) {
        Check(cursor.At(page * Page) == expected[page], "cursor follows the ranges page by page");
    }

    GuestPermissionCursor skipping{ranges};
    Check(skipping.At(3 * Page) == Read, "cursor starts inside a range");
    Check(skipping.At(6 * Page) == None, "cursor skips to a later range");
    Check(skipping.At(9 * Page) == ReadWrite, "cursor past the last range is read-write");

    GuestPermissionCursor empty{std::span<const GuestPermissionRange>{}};
    Check(empty.At(5 * Page) == ReadWrite, "no ranges: read-write");
}

struct Call {
    u64 begin;
    u64 size;
    MemoryPermission permission;
    bool operator==(const Call&) const = default;
};

void TestProtectRuns() {
    std::vector<Call> calls;
    ProtectRuns runs{[&](u64 begin, u64 size, MemoryPermission permission) {
        calls.push_back({begin, size, permission});
    }};

    runs.Flush();
    Check(calls.empty(), "flushing nothing protects nothing");

    runs.Add(0 * Page, Page, Read);
    runs.Add(1 * Page, Page, Read);
    runs.Add(2 * Page, Page, None);
    runs.Add(4 * Page, Page, None);
    runs.Add(5 * Page, Page, None);
    runs.Flush();
    runs.Add(6 * Page, Page, None);
    runs.Flush();
    const std::vector<Call> expected{
        {0 * Page, 2 * Page, Read},
        {2 * Page, 1 * Page, None},
        {4 * Page, 2 * Page, None},
        {6 * Page, 1 * Page, None},
    };
    Check(calls == expected, "runs split on permission changes, gaps and flushes");
}

} // namespace

int main() {
    try {
        TestReadCachedRegion();
        TestTrackedRegion();
        TestWholeRegion();
        TestReadCachedTransition();
        TestWriteProtectedTransition();
        TestGuestPermission();
        TestGuestPermissionCursor();
        TestProtectRuns();
    } catch (const std::exception& e) {
        std::printf("FAILED: %s\n", e.what());
        return 1;
    }
    std::printf("guest_page_protection: %u checks passed\n", checks);
    return 0;
}
