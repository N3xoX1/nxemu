// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <stdexcept>
#include <utility>

#if defined(__linux__)
#include <unistd.h>
#endif

#include "core/hle/kernel/k_page_heap.h"
#include "nxemu-os/core/host_memory.h"

uint64_t Kernel::Board::Nintendo::Nx::KSystemControl::GenerateRandomU64() {
    return 17; // Repeatable splits in the real page heap.
}

namespace {
void Check(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

void CheckSplit(bool random) {
    using namespace Kernel;
    constexpr KPhysicalAddress Base{0x80000000};
    constexpr size_t Size = 2 << 20;
    constexpr size_t Granules = Size >> KPageHeap::GranuleShift;
    KPageHeap heap;
    heap.Initialize(Base, Size, 0, KPageHeap::CalculateManagementOverheadSize(Size));
    heap.Free(Base, Size / PageSize);
    for (size_t i = 0; i < Granules; ++i) {
        heap.GranuleReleaseState(i) = 1;
    }

    const size_t count = random ? 17 : 1;
    const auto addr = random ? heap.AllocateAligned(KPageHeap::GetAlignedBlockIndex(count, 1),
                                                    count, 1)
                             : heap.AllocateBlock(0, false);
    Check(addr >= Base && addr + count * PageSize <= Base + Size, "allocation outside heap");
    const size_t offset = addr.GetValue() - Base.GetValue();
    const size_t first = offset >> KPageHeap::GranuleShift;
    const size_t last = (offset + count * PageSize - 1) >> KPageHeap::GranuleShift;
    Check(heap.GetNumFreeGranules() == Granules - (last - first + 1), "free granule count");
    for (size_t i = 0; i < Granules; ++i) {
        const bool untouched = i < first || i > last;
        Check(heap.IsGranuleFree(i) == untouched, "split granule ownership");
        Check((heap.GranuleReleaseState(i) != 0) == untouched, "split changed idle history");
    }
    heap.Free(addr, count);
    Check(heap.GetNumFreeGranules() == Granules && heap.GetFreeSize() == Size, "free after split");
    Check(heap.GranuleReleaseState(first) == 0, "freshly freed page reclaimed too soon");
}

#if defined(__linux__)
// write() refuses memory it can not read, without a signal
bool IsReadable(const uint8_t* address) {
    int ends[2];
    Check(pipe(ends) == 0, "no pipe");
    const bool readable = write(ends[1], address, 1) == 1;
    close(ends[0]);
    close(ends[1]);
    return readable;
}

// The guest must fault on what it never mapped, whatever was unmapped or protected before
void CheckUnmappedAccess() {
    constexpr size_t Page = 0x1000;
    if (sysconf(_SC_PAGESIZE) != static_cast<long>(Page)) {
        return; // The host protects larger pages, so its neighbours change with a guest page.
    }
    Common::HostMemory buffer(16 * Page, 64 * Page);
    const uint8_t* const base = buffer.VirtualBasePointer();
    Check(base != nullptr, "no address space");
    Check(!IsReadable(base) && !IsReadable(base + 63 * Page), "memory never mapped is accessible");

    buffer.Map(8 * Page, 0, 2 * Page, Common::MemoryPermission::ReadWrite, false);
    buffer.Map(12 * Page, 4 * Page, 2 * Page, Common::MemoryPermission::ReadWrite, false);
    buffer.Protect(6 * Page, 10 * Page, Common::MemoryPermission::Read);
    for (size_t page = 0; page < 20; ++page) {
        const bool mapped = page == 8 || page == 9 || page == 12 || page == 13;
        Check(IsReadable(base + page * Page) == mapped, "a protection opened memory never mapped");
    }
    buffer.Protect(8 * Page, 2 * Page, Common::MemoryPermission{});
    Check(!IsReadable(base + 8 * Page) && IsReadable(base + 12 * Page), "wrong range protected");
    buffer.Protect(8 * Page, 2 * Page, Common::MemoryPermission::ReadWrite);
    Check(IsReadable(base + 8 * Page), "protection not restored");

    buffer.Unmap(8 * Page, 2 * Page, false);
    buffer.Protect(8 * Page, 6 * Page, Common::MemoryPermission::ReadWrite);
    Check(!IsReadable(base + 8 * Page) && IsReadable(base + 12 * Page),
          "a protection opened unmapped memory");
}
#endif

void CheckBacking() {
    constexpr size_t Granule = 1 << 16;
    Common::HostMemory buffer(3 * Granule, 4 * Granule);
    Check(!buffer.ReleaseFreeBacking(3 * Granule), "released past end of backing");
    Check(!buffer.ReleaseFreeBacking(size_t{0} - Granule), "wrapped backing offset");
    buffer.ClearBackingRegion(0, 3 * Granule, 0x5a);
    auto* data = buffer.BackingBasePointer();
    buffer.ClearBackingRegion(Granule, 1, 0);
    Check(data[Granule] == 0 && data[Granule + 1] == 0x5a, "partial clear overwrote neighbor");
    if (buffer.VirtualBasePointer()) {
        buffer.Map(0, Granule, Granule, Common::MemoryPermission::ReadWrite, false);
        buffer.Map(Granule, Granule, Granule, Common::MemoryPermission::ReadWrite, false);
    }
    // A successful reclaim must zero the entire granule, including existing aliases.
    if (buffer.ReleaseFreeBacking(Granule)) {
        Check(!buffer.IsBackingDirty(Granule), "released backing still dirty");
        Check(std::all_of(data + Granule, data + 2 * Granule, [](uint8_t b) { return b == 0; }),
              "reallocated backing was not zero");
        if (volatile uint8_t* alias = buffer.VirtualBasePointer()) {
            // Two offsets of the same base pointer alias the same physical page via mmap/MapViewOfFile;
            // use volatile so the optimizer cannot assume alias[1] and alias[Granule + 1] are distinct.
            volatile uint8_t* backing = data;
            Check(alias[1] == 0 && alias[Granule + 1] == 0, "reclaimed alias held stale data");
            alias[1] = 0x7f;
            Check(alias[Granule + 1] == 0x7f && backing[Granule + 1] == 0x7f,
                  "alias lost coherence");
        }
    }
    Check(data[Granule - 1] == 0x5a && data[2 * Granule] == 0x5a, "reclaim crossed granule");

    // Coalesced range release must clear every granule in the span without crossing bounds.
    buffer.ClearBackingRegion(0, 3 * Granule, 0x3c);
    Check(!buffer.ReleaseFreeBackingRange(0, 0), "released empty range");
    Check(!buffer.ReleaseFreeBackingRange(0, Granule / 2), "released unaligned length");
    Check(!buffer.ReleaseFreeBackingRange(Granule, 3 * Granule), "released past end of backing");
    if (buffer.ReleaseFreeBackingRange(0, 2 * Granule)) {
        Check(!buffer.IsBackingDirty(0) && !buffer.IsBackingDirty(Granule),
              "coalesced release left dirty granule");
        Check(buffer.IsBackingDirty(2 * Granule), "coalesced release cleared neighbor dirty bit");
        Check(std::all_of(data, data + 2 * Granule, [](uint8_t b) { return b == 0; }),
              "coalesced release did not zero full span");
        Check(data[2 * Granule] == 0x3c, "coalesced release crossed range end");
    }

    // Releasing an uncommitted-but-marked-dirty granule must not fault under lazy guest commit.
    Common::HostMemory lazy_buf(2 * Granule, 4 * Granule);
    lazy_buf.MarkBackingDirty(Granule, Granule);
    if (lazy_buf.ReleaseFreeBackingRange(Granule, Granule)) {
        Check(!lazy_buf.IsBackingDirty(Granule), "uncommitted dirty granule stayed dirty");
    }

    // Pinned granules (e.g. GPU host-imported chunks on drivers without MMU notifiers) must
    // never be hole-punched by ReleaseFreeBacking*, while neighbors still reclaim and
    // ClearBackingRegion(..., 0) still zeroes pinned granules in place.
    Common::HostMemory pinned_buf(3 * Granule, 4 * Granule);
    pinned_buf.ClearBackingRegion(0, 3 * Granule, 0x4b);
    pinned_buf.MarkBackingPinned(Granule, Granule);
    Check(!pinned_buf.IsBackingPinned(0) && pinned_buf.IsBackingPinned(Granule) &&
              !pinned_buf.IsBackingPinned(2 * Granule),
          "pinned granule mask mismatch");
    Check(!pinned_buf.ReleaseFreeBacking(Granule), "released pinned granule");
    Check(!pinned_buf.ReleaseFreeBackingRange(0, 2 * Granule),
          "released range overlapping pinned granule");
    auto* pinned_data = pinned_buf.BackingBasePointer();
    Check(pinned_data[Granule] == 0x4b && pinned_buf.IsBackingDirty(Granule),
          "pinned granule modified by rejected release");
    if (pinned_buf.ReleaseFreeBacking(0)) {
        Check(pinned_data[0] == 0 && pinned_data[Granule] == 0x4b,
              "unpinned neighbor release affected pinned granule");
    }
    pinned_buf.ClearBackingRegion(0, 3 * Granule, 0);
    Check(std::all_of(pinned_data, pinned_data + 3 * Granule, [](uint8_t b) { return b == 0; }),
          "clear across pinned boundary did not zero full span");
    Check(!pinned_buf.IsBackingDirty(Granule) && pinned_buf.IsBackingPinned(Granule),
          "clear across pinned granule lost pinned state");

    // Releasing a pin (e.g. after a failed or torn-down GPU import) restores reclamation.
    pinned_buf.ClearBackingRegion(Granule, Granule, 0x6d);
    pinned_buf.UnmarkBackingPinned(Granule, Granule);
    Check(!pinned_buf.IsBackingPinned(Granule), "unpinned granule stayed pinned");
    if (pinned_buf.ReleaseFreeBacking(Granule)) {
        Check(!pinned_buf.IsBackingDirty(Granule), "reclaimed unpinned granule stayed dirty");
        Check(std::all_of(pinned_data + Granule, pinned_data + 2 * Granule,
                          [](uint8_t b) { return b == 0; }),
              "reclaimed unpinned granule was not zeroed");
    }
}
} // namespace

int main() {
    CheckSplit(false);
    CheckSplit(true);
    CheckBacking();
#if defined(__linux__)
    CheckUnmappedAccess();
#endif
}
