// SPDX-License-Identifier: GPL-2.0-or-later

// Changes of a GPU address space wait for the commands submitted before them, except the ones that
// take memory away.

#include "../fast_copy/fixture.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/mapping_changes.h"
#include "yuzu_video_core/memory_manager.h"

#include <cstdio>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <vector>

VideoSettings videoSettings{};

namespace {

using Tegra::MappingChange;
using Tegra::MappingChanges;
using Result = MappingChanges::Result;
using Type = MappingChange::Type;

void Check(bool ok, const char* what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

constexpr size_t Page = 4096;
constexpr size_t BigPage = 16 * Page;
constexpr size_t BigPages = 64;
constexpr DAddr Dev = 0x100000;
constexpr GPUVAddr Gpu = 0x200000;

struct CountingRasterizer : TestRasterizer {
    void ModifyGPUMemory(size_t, GPUVAddr, uint64_t, bool) override {
        ++modified;
        finished = false;
    }
    void FinishGPUMemoryChanges() override {
        finished = true;
    }
    int modified = 0;
    bool finished = true;
};

struct Fixture {
    Fixture() {
        const Core::Asid asid = device.RegisterProcess(&memory);
        device.BindInterface(&rasterizer);
        device.Map(Dev, 0, BigPages * BigPage, asid, true);
        gpu->BindRasterizer(&rasterizer);
    }

    MappingChange Map(size_t page, size_t dev_page, size_t count = 1, int kind = 0xfe,
                      bool big = true) {
        return {Type::Map,       gpu,
                Gpu + page * BigPage, Dev + dev_page * BigPage,
                count * BigPage, static_cast<Tegra::PTEKind>(kind),
                big};
    }
    MappingChange Sparse(size_t page, size_t count = 1) {
        return {Type::MapSparse, gpu, Gpu + page * BigPage, 0, count * BigPage,
                Tegra::PTEKind::INVALID, true};
    }
    MappingChange Unmap(size_t page, size_t count = 1) {
        return {Type::Unmap, gpu, Gpu + page * BigPage, 0, count * BigPage,
                Tegra::PTEKind::INVALID, false};
    }
    bool IsAt(size_t page, std::optional<size_t> dev_page) const {
        const std::optional<DAddr> addr = gpu->GpuToCpuAddress(Gpu + page * BigPage);
        return dev_page ? addr == Dev + *dev_page * BigPage : !addr;
    }

    TestMemory memory;
    CountingRasterizer rasterizer;
    Tegra::MaxwellDeviceMemoryManager device{memory};
    std::shared_ptr<Tegra::MemoryManager> gpu =
        std::make_shared<Tegra::MemoryManager>(device, 32, 1ULL << 32);
    MappingChanges changes;
};

void TestNewMemoryWaits() {
    Fixture f;
    Check(!f.changes.HasQueued(f.changes.Submission()), "nothing to apply");
    Check(f.changes.TryQueue(f.Sparse(0, 8)) == Result::Queued, "sparse range");
    Check(f.changes.TryQueue(f.Map(2, 5)) == Result::Queued, "memory in the sparse range");
    Check(f.IsAt(2, std::nullopt) && f.rasterizer.modified == 0, "applied too early");
    f.changes.ApplyQueued(f.changes.Submission());
    Check(f.IsAt(2, 5) && f.IsAt(1, std::nullopt), "not applied");
    Check(f.rasterizer.modified != 0 && f.rasterizer.finished, "end of the changes not reported");
    Check(!f.changes.HasQueued(f.changes.Submission()), "applied twice");
}

void TestMemoryTakenAwayDoesNotWait() {
    Fixture f;
    f.changes.ApplyNow(f.Map(0, 0, 4));
    Check(f.rasterizer.finished, "end of the change not reported");
    Check(f.changes.TryQueue(f.Unmap(0)) == Result::MustApplyNow, "unmap");
    Check(f.changes.TryQueue(f.Unmap(20)) == Result::MustApplyNow, "unmap of nothing");
    Check(f.changes.TryQueue(f.Sparse(3, 2)) == Result::MustApplyNow, "sparse over memory");
    Check(f.changes.TryQueue(f.Map(3, 9, 2)) == Result::MustApplyNow, "other memory");
    // Memory that waits counts too
    Check(f.changes.TryQueue(f.Map(8, 8)) == Result::Queued, "new memory");
    Check(f.changes.TryQueue(f.Map(8, 9)) == Result::MustApplyNow, "other memory than the queued");
    Check(f.changes.TryQueue(f.Sparse(7, 2)) == Result::MustApplyNow, "sparse over the queued");
    Check(f.changes.TryQueue(f.Map(7, 7, 2)) == Result::Queued, "same memory as the queued");
    f.changes.ApplyNow(f.Map(8, 9));
    Check(f.IsAt(7, 7) && f.IsAt(8, 9), "the queued changes come first");
    Check(!f.changes.HasQueued(f.changes.Submission()), "applied twice");
}

void TestSameMappingIsIgnored() {
    Fixture f;
    f.changes.ApplyNow(f.Map(0, 0, 4));
    Check(f.changes.TryQueue(f.Map(0, 0, 4)) == Result::Done, "same mapping");
    Check(f.changes.TryQueue(f.Map(1, 1)) == Result::Done, "part of the mapping");
    Check(f.changes.TryQueue(f.Map(1, 1, 1, 0xdb)) == Result::Queued, "other kind");
    Check(f.changes.TryQueue(f.Map(1, 1)) == Result::Queued, "back to the kind before");
    Check(f.changes.TryQueue(f.Map(0, 0, 1, 0xfe, false)) == Result::Queued, "small pages");
    Check(f.changes.TryQueue(f.Map(3, 3, 2)) == Result::Queued, "larger mapping");
    f.changes.ApplyQueued(f.changes.Submission());
    Check(f.gpu->GetPageKind(Gpu + BigPage) == static_cast<Tegra::PTEKind>(0xfe), "last kind");
    Check(f.changes.TryQueue(f.Map(0, 0, 5)) == Result::Queued, "still small pages");
    // The device address has other host memory
    Fixture g;
    g.changes.ApplyNow(g.Map(0, 0));
    g.device.Unmap(Dev + Page, Page);
    Check(g.changes.TryQueue(g.Map(0, 0)) == Result::Queued, "host memory changed");
    // A device address in the middle of a big page
    Fixture h;
    MappingChange shifted = h.Map(0, 0);
    shifted.dev_addr += Page;
    h.changes.ApplyNow(shifted);
    Check(h.changes.TryQueue(shifted) == Result::Done, "same shifted mapping");
    h.device.Unmap(Dev + BigPage, Page);
    Check(h.changes.TryQueue(shifted) == Result::Queued, "end of its host memory changed");
}

void TestChangesWaitForTheirSubmission() {
    Fixture f;
    const uint64_t first = f.changes.Submission();
    Check(f.changes.TryQueue(f.Map(0, 0)) == Result::Queued, "first");
    Check(f.changes.TryQueue(f.Map(1, 1)) == Result::Queued, "second");
    f.changes.NextSubmission();
    const uint64_t second = f.changes.Submission();
    Check(f.changes.TryQueue(f.Map(2, 2)) == Result::Queued, "after the submission");
    f.changes.ApplyQueued(first);
    Check(f.IsAt(0, 0) && f.IsAt(1, 1) && f.IsAt(2, std::nullopt),
          "the commands submitted before a change must not see it");
    Check(!f.changes.HasQueued(first) && f.changes.HasQueued(second), "what waits");
    f.changes.ApplyQueued(second);
    Check(f.IsAt(2, 2), "not applied");
}

void TestChangesOfOtherAddressesStillWait() {
    Fixture f;
    f.changes.ApplyNow(f.Map(20, 20));
    // The commands submitted here may run after the changes below
    f.changes.NextSubmission();
    const uint64_t submission = f.changes.Submission();
    Check(f.changes.TryQueue(f.Map(1, 1)) == Result::Queued, "first of a chain");
    Check(f.changes.TryQueue(f.Map(0, 0)) == Result::Queued, "alone");
    Check(f.changes.TryQueue(f.Map(1, 1, 2)) == Result::Queued, "second of a chain");
    f.changes.ApplyNow(f.Unmap(20));
    Check(f.IsAt(20, std::nullopt), "the memory is not taken away");
    Check(f.IsAt(0, std::nullopt) && f.IsAt(1, std::nullopt) && f.IsAt(2, std::nullopt),
          "commands submitted before must not see the changes of other addresses");
    f.changes.ApplyNow(f.Unmap(2));
    Check(f.IsAt(1, 1) && f.IsAt(2, std::nullopt), "the changes of the same addresses come first");
    Check(f.IsAt(0, std::nullopt) && f.changes.HasQueued(submission), "the other one still waits");
    f.changes.ApplyQueued(submission);
    Check(f.IsAt(0, 0) && f.IsAt(1, 1) && f.IsAt(2, std::nullopt), "not applied in order");
    Check(!f.changes.HasQueued(submission), "applied twice");
}

/// The page tables must end the same as when each change is applied at once
void TestRandomChanges() {
    std::mt19937 random{840};
    size_t waited = 0;
    for (int round = 0; round < 200; ++round) {
        Fixture f;
        std::vector<std::optional<size_t>> expected(BigPages);
        for (int i = 0; i < 60; ++i) {
            const size_t page = random() % BigPages;
            const size_t count = 1 + random() % std::min<size_t>(4, BigPages - page);
            // Often the same memory again
            const size_t dev_page = random() % 3 != 0 ? page : random() % (BigPages - count + 1);
            const uint32_t type = random() % 8;
            const MappingChange change = type == 0   ? f.Unmap(page, count)
                                         : type == 1 ? f.Sparse(page, count)
                                                     : f.Map(page, dev_page, count);
            const Result result = f.changes.TryQueue(change);
            if (result == Result::MustApplyNow) {
                f.changes.ApplyNow(change);
            }
            waited += result == Result::Queued;
            for (size_t j = 0; j < count; ++j) {
                expected[page + j] = type > 1 ? std::optional{dev_page + j} : std::nullopt;
            }
            if (random() % 4 == 0) {
                f.changes.NextSubmission();
            }
            if (random() % 6 == 0) {
                f.changes.ApplyQueued(f.changes.Submission());
            }
        }
        f.changes.ApplyQueued(f.changes.Submission());
        for (size_t page = 0; page < BigPages; ++page) {
            Check(f.IsAt(page, expected[page]), "wrong memory after random changes");
        }
    }
    Check(waited != 0, "no change waited");
}

} // namespace

int main() {
    try {
        TestNewMemoryWaits();
        TestMemoryTakenAwayDoesNotWait();
        TestSameMappingIsIgnored();
        TestChangesWaitForTheirSubmission();
        TestChangesOfOtherAddressesStillWait();
        TestRandomChanges();
        std::puts("PASS: mapping changes");
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "FAIL: %s\n", ex.what());
        return 1;
    }
}
