// SPDX-License-Identifier: GPL-2.0-or-later
#include "dynarmic/backend/block_range_information.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <random>
#include <string_view>
#include <vector>

namespace {
using Dynarmic::Backend::BlockRangeInformation;
using Dynarmic::IR::LocationDescriptor;
namespace icl = boost::icl;

template <class PC>
void Check() {
    using Interval = icl::discrete_interval<PC>;
    constexpr PC max_pc = std::numeric_limits<PC>::max();
    BlockRangeInformation<PC> index;
    struct Record {
        Interval span;
        LocationDescriptor location;
    };
    std::vector<Record> records;
    const auto add = [&](Interval span, u64 id) {
        records.push_back({span, LocationDescriptor{id}});
        index.AddRange(span, LocationDescriptor{id});
    };
    const auto verify = [&](const icl::interval_set<PC>& invalidation) {
        const tsl::robin_set<LocationDescriptor> actual = index.InvalidateRanges(invalidation);
        tsl::robin_set<LocationDescriptor> expected;
        // Upstream removes intersecting ranges from every page on invalidation.
        std::erase_if(records, [&](const Record& record) {
            for (const Interval& range : invalidation) {
                if (!icl::is_empty(record.span) && icl::first(range) <= icl::last(record.span) &&
                    icl::first(record.span) <= icl::last(range)) {
                    expected.insert(record.location);
                    return true;
                }
            }
            return false;
        });
        if (actual != expected) {
            std::fprintf(stderr, "Invalidation mismatch for %zu-bit PC\n", sizeof(PC) * 8);
            for (const Interval& range : invalidation) {
                std::fprintf(stderr, "Range %llu to %llu\n",
                             static_cast<unsigned long long>(icl::first(range)),
                             static_cast<unsigned long long>(icl::last(range)));
            }
            std::exit(1);
        }
    };
    add(Interval::closed(0, 0), 0);
    add(Interval::closed(max_pc - 120, max_pc), 1);
    add(Interval::closed(4095, 4096), 2);
    add(Interval::closed(4095, 4096), 2);
    add(Interval::right_open(4095, 4101), 2);
    add(Interval::open(4095, 4096), 3);
    add(Interval::left_open(4095, 4101), 4);
    add(Interval::closed(16384, max_pc - 4096), 5);
    std::mt19937 rng{0x91aa};
    for (unsigned i = 0; i < 700; ++i) {
        const PC start = rng() % 65536;
        add(Interval::closed(start, start + rng() % 5000), i % 230 + 6);
    }
    for (const PC address : {PC{0}, PC{4095}, PC{4096}, PC{4101}, max_pc}) {
        verify(icl::interval_set<PC>{Interval::closed(address, address)});
    }
    for (unsigned i = 0; i < 300; ++i) {
        icl::interval_set<PC> query;
        for (unsigned j = 0; j < 3; ++j) {
            const PC start = rng() % 80000;
            query.add(Interval::right_open(start, start + rng() % 2048));
        }
        verify(query);
    }
    verify(icl::interval_set<PC>{Interval::closed(0, max_pc)});
    verify(icl::interval_set<PC>{Interval::closed(0, max_pc)});
    add(Interval::closed(4095, 4096), 2);
    verify(icl::interval_set<PC>{Interval::closed(4096, 4096)});
    add(Interval::closed(0, 4), 0);
    index.ClearCache();
    records.clear();
    verify(icl::interval_set<PC>{Interval::closed(0, max_pc)});
}

void Measure(unsigned stride, unsigned length, bool shuffle) {
    using Interval = icl::discrete_interval<u64>;
    using Clock = std::chrono::steady_clock;
    constexpr size_t count = 16384;
    std::vector<u64> starts(count);
    std::iota(starts.begin(), starts.end(), 0);
    if (shuffle) {
        std::shuffle(starts.begin(), starts.end(), std::mt19937{121});
    }
    BlockRangeInformation<u64> index;
    const Clock::time_point begin = Clock::now();
    for (const u64 i : starts) {
        const u64 start = i * stride;
        index.AddRange(Interval::closed(start, start + length - 1), LocationDescriptor{start});
    }
    const Clock::time_point added = Clock::now();
    size_t matches = 0;
    for (const u64 i : starts) {
        matches += index.InvalidateRanges(icl::interval_set<u64>{Interval::closed(i * stride, i * stride + 3)}).size();
    }
    const Clock::time_point end = Clock::now();
    std::printf("stride %4u, length %3u, shuffle %d, add %.2f ns, query %.2f ns, total %zu\n",
                stride, length, shuffle, std::chrono::duration<double, std::nano>(added - begin).count() / count,
                std::chrono::duration<double, std::nano>(end - added).count() / count, matches);
}
} // namespace

int main(int argc, char** argv) {
    Check<u32>();
    Check<u64>();
    if (argc > 1 && std::string_view(argv[1]) == "--benchmark") {
        Measure(4096, 32, false);
        Measure(32, 32, false);
        Measure(32, 32, true);
        Measure(4, 128, true);
    }
}
