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
using Core::Memory::GpuPageWatchCounts;
using Core::Memory::GuestPermissionCursor;
using Core::Memory::GuestPermissionRange;
using Core::Memory::HostPagePermission;
using Core::Memory::HostProtectionMode;
using Core::Memory::ProtectRuns;

constexpr MemoryPermission None{};
constexpr MemoryPermission Read = MemoryPermission::Read;
constexpr MemoryPermission ReadWrite = MemoryPermission::ReadWrite;
constexpr uint64_t Page = 0x1000;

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
    for (uint64_t page = 0; page < expected.size(); ++page) {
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
    uint64_t begin;
    uint64_t size;
    MemoryPermission permission;
    bool operator==(const Call&) const = default;
};

void TestProtectRuns() {
    std::vector<Call> calls;
    ProtectRuns runs{[&](uint64_t begin, uint64_t size, MemoryPermission permission) {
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

void TestWatchCounts() {
    GpuPageWatchCounts counts;
    Check(!counts.Watch(5).cached, "an untouched page is not watched");
    counts.Add(5, GuestPageWatch::Cached, 1);
    counts.Add(5, GuestPageWatch::Cached, 1);
    counts.Add(5, GuestPageWatch::Cached, -1);
    Check(counts.Watch(5).cached, "a page stays cached while another alias caches it");
    counts.Add(5, GuestPageWatch::Cached, -1);
    Check(!counts.Watch(5).cached, "the last release uncaches the page");
    counts.Add(5, GuestPageWatch::Cached, -1);
    counts.Add(5, GuestPageWatch::Cached, 1);
    Check(counts.Watch(5).cached, "a release the page never had does not cancel a later cache");

    const uint64_t far_page = uint64_t{1} << 24;
    counts.Add(far_page, GuestPageWatch::ReadCached, 3);
    counts.Add(far_page, GuestPageWatch::ReadCached, -2);
    const GpuPageWatch read_cached = counts.Watch(far_page);
    Check(read_cached.read_cached && !read_cached.cached && !read_cached.write_protected,
          "each watch counts on its own");
    counts.Add(far_page, GuestPageWatch::ReadCached, -1);
    Check(!counts.Watch(far_page).read_cached, "the read-cached count reaches zero");

    counts.Add(9 << 20, GuestPageWatch::WriteProtected, -1);
    Check(!counts.Watch(9 << 20).write_protected, "a release on an untouched page is dropped");
}

void TestWrittenPages() {
    GpuPageWatchCounts counts;
    Check(!counts.MarkWritten(7), "an uncached page can not be written");
    counts.Add(7, GuestPageWatch::ReadCached, 1);
    Check(!counts.MarkWritten(7), "a page only read-cached can not be written");
    counts.Add(7, GuestPageWatch::Cached, 2);
    Check(counts.MarkWritten(7) && counts.Watch(7).written, "a cached page can be written");
    Check(counts.TakeWritten(7) && !counts.Watch(7).written, "taking a write clears it");
    Check(!counts.TakeWritten(7), "a write is taken once");

    counts.MarkWritten(7);
    counts.Add(7, GuestPageWatch::Cached, -1);
    Check(counts.Watch(7).written, "a write stays while another cache holds the page");
    counts.Add(7, GuestPageWatch::Cached, -1);
    Check(!counts.Watch(7).written, "the last release drops the write");
    counts.Add(7, GuestPageWatch::Cached, 1);
    Check(!counts.Watch(7).written && !counts.TakeWritten(7), "caching the page again starts unwritten");

    using Core::Memory::OpensOnWrite;
    for (const GpuPageWatch watch : AllWatches()) {
        Check(OpensOnWrite(watch) == (watch.cached && !watch.read_cached && !watch.write_protected),
              "only a page the GPU caches alone opens on a write");
    }

    const GpuPageWatch written{.cached = true, .written = true};
    Check(HostPagePermission(written, {}, ReadWrite) == ReadWrite, "a written page is open");
    Check(HostPagePermission(written, {}, Read) == Read, "a written page keeps the guest permission");
    Check(HostPagePermission({.cached = true, .write_protected = true, .written = true}, {}, ReadWrite) == Read,
          "GPU-written bytes on a written page protect it again");
    Check(HostPagePermission({.cached = true, .read_cached = true, .written = true}, {}, ReadWrite) == None,
          "a written page the GPU has newer data for denies access");
    Check(HostPagePermission(written, {.deny_cached_reads = true}, ReadWrite) == None,
          "a written page denies reads where cached pages do");
    Check(HostPagePermission({.written = true}, {}, Read) == Read, "an uncached page has the guest permission");
}

struct Mode {
    bool write_tracking;
    bool read_cached_pages;
    bool reactive;
};

HostProtectionMode HostMode(Mode mode) {
    return {.write_tracking = mode.write_tracking,
            .deny_cached_reads = mode.reactive && !mode.read_cached_pages};
}

// One page as the OS kept it before the watch counts: cached as a page type, kept cached while
// read-cached after the GPU caches released it, and the host permission each path applied
struct LegacyPage {
    Mode mode;
    bool cached_type{};
    bool deferred_uncache{};
    int32_t read_cached{};
    int32_t write_protected{};
    MemoryPermission host = ReadWrite;

    MemoryPermission Permission(bool cached, bool now_read_cached) const {
        return HostPagePermission({cached, now_read_cached, write_protected > 0}, HostMode(mode), ReadWrite);
    }

    void Cache(bool cached) {
        if (cached) {
            cached_type = true;
            deferred_uncache = false;
        }
        if (!mode.write_tracking || read_cached > 0 || write_protected > 0) {
            host = Permission(cached, read_cached > 0);
        }
        if (!cached && cached_type) {
            deferred_uncache = mode.read_cached_pages && read_cached > 0;
            cached_type = deferred_uncache;
        }
    }

    void ReadCache(int32_t delta) {
        const bool was_read_cached = read_cached > 0;
        read_cached += delta;
        const bool now_read_cached = read_cached > 0;
        if (was_read_cached == now_read_cached) {
            return;
        }
        bool uncache_now = false;
        if (now_read_cached && !cached_type) {
            cached_type = true;
            deferred_uncache = true;
        } else if (!now_read_cached) {
            uncache_now = deferred_uncache;
            deferred_uncache = false;
        }
        if (!cached_type) {
            return;
        }
        cached_type = !uncache_now;
        host = Permission(!uncache_now, now_read_cached);
    }

    void WriteProtect(int32_t delta) {
        const bool was_protected = write_protected > 0;
        write_protected += delta;
        if (was_protected == (write_protected > 0) || read_cached > 0 || !cached_type) {
            return;
        }
        host = Permission(true, false);
    }
};

enum class Event { Cache, Uncache, ReadCache, ReadRelease, WriteProtect, WriteRelease };

// The legacy page and a page of the watch counts, after the same events
struct PagePair {
    LegacyPage legacy;
    GpuPageWatchCounts& counts;
    uint64_t page;
    bool video_cached{};

    bool Allows(Event event) const {
        switch (event) {
        case Event::Cache:
            return !video_cached;
        case Event::Uncache:
            return video_cached;
        case Event::ReadCache:
            return legacy.mode.read_cached_pages;
        case Event::ReadRelease:
            return legacy.read_cached > 0;
        case Event::WriteProtect:
            return legacy.mode.write_tracking;
        case Event::WriteRelease:
            return legacy.write_protected > 0;
        }
        return false;
    }

    void Apply(Event event) {
        switch (event) {
        case Event::Cache:
        case Event::Uncache:
            video_cached = event == Event::Cache;
            legacy.Cache(video_cached);
            counts.Add(page, GuestPageWatch::Cached, video_cached ? 1 : -1);
            break;
        case Event::ReadCache:
        case Event::ReadRelease: {
            const int32_t delta = event == Event::ReadCache ? 1 : -1;
            legacy.ReadCache(delta);
            counts.Add(page, GuestPageWatch::ReadCached, delta);
            break;
        }
        case Event::WriteProtect:
        case Event::WriteRelease: {
            const int32_t delta = event == Event::WriteProtect ? 1 : -1;
            legacy.WriteProtect(delta);
            counts.Add(page, GuestPageWatch::WriteProtected, delta);
            break;
        }
        }
    }

    bool Watched() const {
        const GpuPageWatch watch = counts.Watch(page);
        return watch.cached || watch.read_cached;
    }
};

struct SequenceWalk {
    Mode mode;
    GpuPageWatchCounts counts;
    uint64_t next_page{};
    std::vector<Event> events;

    void Check(unsigned depth) {
        PagePair pair{.legacy = {.mode = mode}, .counts = counts, .page = next_page++};
        for (const Event event : events) {
            pair.Apply(event);
        }
        ::Check(pair.legacy.cached_type == pair.Watched(), "the page type matches the legacy one");
        ::Check(pair.legacy.host == HostPagePermission(counts.Watch(pair.page), HostMode(mode), ReadWrite),
                "the host permission matches the legacy one");
        if (depth == 0) {
            return;
        }
        for (const Event event : {Event::Cache, Event::Uncache, Event::ReadCache, Event::ReadRelease,
                                  Event::WriteProtect, Event::WriteRelease}) {
            if (pair.Allows(event)) {
                events.push_back(event);
                Check(depth - 1);
                events.pop_back();
            }
        }
    }
};

// Without aliases the counts reproduce every legacy page state
void TestLegacyPageStates() {
    for (const Mode mode : {Mode{.write_tracking = false, .read_cached_pages = true, .reactive = true},
                            Mode{.write_tracking = true, .read_cached_pages = true, .reactive = true},
                            Mode{.write_tracking = false, .read_cached_pages = false, .reactive = false},
                            Mode{.write_tracking = false, .read_cached_pages = false, .reactive = true}}) {
        SequenceWalk walk{.mode = mode};
        walk.Check(7);
    }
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
        TestWatchCounts();
        TestWrittenPages();
        TestLegacyPageStates();
    } catch (const std::exception& e) {
        std::printf("FAILED: %s\n", e.what());
        return 1;
    }
    std::printf("guest_page_protection: %u checks passed\n", checks);
    return 0;
}
