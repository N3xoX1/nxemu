// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

#include "common/range_sets.inc"
#include <cstdint>
#include "yuzu_video_core/buffer_cache/gpu_modified_ranges.h"

namespace {

constexpr uint64_t Page = 64;
constexpr uint64_t Pages = 16;
constexpr uint64_t Bytes = Page * Pages;

using Ranges = VideoCommon::GpuModifiedRanges<uint64_t, Page>;

unsigned checks{};

void Check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        throw std::runtime_error(what);
    }
}

struct Fixture {
    Ranges ranges;
    std::array<int32_t, Pages> protect_counts{};
    std::vector<std::pair<uint64_t, uint64_t>> notified;

    Fixture() {
        ranges.SetOnPages([this](uint64_t addr, uint64_t size, int32_t delta) {
            Check(addr % Page == 0 && size % Page == 0 && size != 0, "notified range is whole pages");
            for (uint64_t page = addr / Page; page < (addr + size) / Page; ++page) {
                protect_counts[page] += delta;
                Check(protect_counts[page] == 0 || protect_counts[page] == 1, "page notified once per change");
            }
            notified.emplace_back(addr, addr + size);
        });
    }

    std::vector<std::pair<uint64_t, uint64_t>> Gaps(uint64_t addr, uint64_t size) const {
        std::vector<std::pair<uint64_t, uint64_t>> gaps;
        ranges.ForEachNotInRange(addr, size, [&](uint64_t start, uint64_t end) { gaps.emplace_back(start, end); });
        return gaps;
    }
};

void TestPagesFollowRanges() {
    Fixture f;
    f.ranges.Add(10, 20);
    Check(f.notified == std::vector<std::pair<uint64_t, uint64_t>>{{0, 64}}, "first range protects its page");
    f.ranges.Add(40, 10);
    Check(f.notified.size() == 1, "second range on a protected page notifies nothing");
    f.ranges.Add(60, 100);
    Check(f.notified.back() == std::pair<uint64_t, uint64_t>{64, 192}, "only the new pages are protected");
    f.ranges.Subtract(10, 20);
    Check(f.notified.size() == 2, "page with another range stays protected");
    f.ranges.Subtract(64, 64);
    Check(f.notified.back() == std::pair<uint64_t, uint64_t>{64, 128}, "emptied interior page is released");
    f.ranges.Subtract(0, Bytes);
    Check(f.protect_counts == std::array<int32_t, Pages>{}, "every page is released");
    Check(f.ranges.Empty(), "no range is left");
}

void TestGaps() {
    Fixture f;
    f.ranges.Add(100, 50);
    f.ranges.Add(200, 10);
    using G = std::vector<std::pair<uint64_t, uint64_t>>;
    Check(f.Gaps(64, 192) == G{{64, 100}, {150, 200}, {210, 256}}, "gaps around ranges");
    Check(f.Gaps(100, 50).empty(), "no gap inside a range");
    Check(f.Gaps(0, 64) == G{{0, 64}}, "a range-free span is one gap");
}

void TestRepeatedWrites() {
    // Draws write the same buffers again and again, and readbacks clear them in between
    Fixture f;
    for (int round = 0; round < 3; ++round) {
        f.ranges.Add(70, 10);
        f.ranges.Add(72, 4);
        f.ranges.Add(70, 10);
        Check(f.protect_counts[1] == 1, "a repeated write keeps its page protected");
        f.ranges.Subtract(71, 1);
        f.ranges.Add(70, 10);
        Check(f.Gaps(64, 64) == std::vector<std::pair<uint64_t, uint64_t>>{{64, 70}, {80, 128}},
              "a write after a partial readback counts again");
        if (round == 2) {
            f.ranges.Clear();
        } else {
            f.ranges.Subtract(64, 64);
        }
        Check(f.ranges.Empty(), "nothing is left after a readback");
    }
    // Clear leaves the protected pages to its caller
    f.protect_counts = {};
    f.ranges.Add(70, 10);
    Check(!f.ranges.Empty(), "a write after everything was dropped counts again");
}

void TestRandomAgainstBytes() {
    std::mt19937 rng{1234};
    for (int round = 0; round < 200; ++round) {
        Fixture f;
        std::array<bool, Bytes> gpu{};
        for (int op = 0; op < 64; ++op) {
            const uint64_t addr = rng() % Bytes;
            const uint64_t size = 1 + rng() % std::min<uint64_t>(Bytes - addr, 3 * Page);
            const bool add = rng() % 2 == 0;
            if (add) {
                f.ranges.Add(addr, size);
            } else {
                f.ranges.Subtract(addr, size);
            }
            std::fill_n(gpu.begin() + addr, size, add);
            for (uint64_t page = 0; page < Pages; ++page) {
                bool any = false;
                for (uint64_t byte = page * Page; byte < (page + 1) * Page; ++byte) {
                    any |= gpu[byte];
                }
                Check(f.protect_counts[page] == (any ? 1 : 0), "protected pages are the ones with GPU bytes");
            }
            const uint64_t query = rng() % Bytes;
            const uint64_t query_size = 1 + rng() % (Bytes - query);
            std::array<bool, Bytes> covered{};
            for (const auto& [start, end] : f.Gaps(query, query_size)) {
                Check(start < end, "gaps are not empty");
                for (uint64_t byte = start; byte < end; ++byte) {
                    covered[byte] = true;
                }
            }
            for (uint64_t byte = query; byte < query + query_size; ++byte) {
                Check(covered[byte] == !gpu[byte], "gaps are exactly the bytes without GPU writes");
            }
        }
    }
}

} // namespace

int main() {
    try {
        TestPagesFollowRanges();
        TestGaps();
        TestRepeatedWrites();
        TestRandomAgainstBytes();
    } catch (const std::exception& e) {
        std::printf("FAILED: %s\n", e.what());
        return 1;
    }
    std::printf("gpu_modified_ranges: %u checks passed\n", checks);
    return 0;
}
