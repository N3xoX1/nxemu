// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// RangeSet and RangeMap against a model that keeps the state of each address.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <random>
#include <utility>
#include <vector>

#include "common/range_sets.inc"
#include "yuzu_video_core/range_map.h"

namespace {

constexpr uint64_t SPACE = 300;
using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;

std::mt19937 rng{1};

std::pair<uint64_t, uint64_t> RandomRange() {
    const uint64_t base = rng() % SPACE;
    const uint64_t limit = rng() % 8 == 0 ? SPACE - base : std::min<uint64_t>(16, SPACE - base);
    return {base, rng() % (limit + 1)};
}

Ranges Expected(const std::array<bool, SPACE>& model, uint64_t begin, uint64_t end) {
    Ranges ranges;
    for (uint64_t address = begin; address < end; ++address) {
        if (!model[address]) {
            continue;
        }
        if (!ranges.empty() && ranges.back().second == address) {
            ++ranges.back().second;
        } else {
            ranges.emplace_back(address, address + 1);
        }
    }
    return ranges;
}

bool CheckSet() {
    Common::RangeSet<uint64_t> set;
    std::array<bool, SPACE> model{};
    for (int step = 0; step < 50000; ++step) {
        const auto [base, size] = RandomRange();
        const bool add = rng() % 2 == 0;
        add ? set.Add(base, size) : set.Subtract(base, size);
        std::fill_n(model.begin() + base, size, add);

        Ranges all;
        set.ForEach([&](uint64_t begin, uint64_t end) { all.emplace_back(begin, end); });
        const auto [query, query_size] = RandomRange();
        Ranges found;
        set.ForEachInRange(query, query_size,
                           [&](uint64_t begin, uint64_t end) { found.emplace_back(begin, end); });
        if (all != Expected(model, 0, SPACE) || set.Empty() != all.empty() ||
            found != Expected(model, query, query + query_size)) {
            std::fprintf(stderr, "FAIL: range set, step %d\n", step);
            return false;
        }
        if (step % 1000 == 0) {
            // A moved set is empty and still usable
            Common::RangeSet<uint64_t> moved{std::move(set)};
            if (!set.Empty() || moved.Empty() != all.empty()) {
                std::fprintf(stderr, "FAIL: moved range set\n");
                return false;
            }
            set = std::move(moved);
        }
    }
    return true;
}

bool CheckMap() {
    Common::RangeMap<uint64_t, int> map{0};
    std::array<int, SPACE + 1> model{};
    for (int step = 0; step < 50000; ++step) {
        const auto [base, size] = RandomRange();
        const int value = rng() % 4;
        map.Map(base, base + size, value);
        std::fill_n(model.begin() + base, size, value);
        for (uint64_t address = 0; address < SPACE; ++address) {
            uint64_t end = address;
            while (end < SPACE && model[end] == model[address]) {
                ++end;
            }
            const uint64_t continuous = model[address] == 0 ? 0 : end - address;
            if (map.GetValueAt(address) != model[address] ||
                map.GetContinuousSizeFrom(address) != continuous ||
                !map.IsRangeValue(address, end, model[address]) ||
                (end < SPACE && map.IsRangeValue(address, end + 1, model[address]))) {
                std::fprintf(stderr, "FAIL: range map, step %d address %d\n", step,
                             static_cast<int>(address));
                return false;
            }
        }
    }
    return true;
}

} // Anonymous namespace

int main() {
    if (!CheckSet() || !CheckMap()) {
        return 1;
    }
    std::puts("PASS: range containers");
    return 0;
}
