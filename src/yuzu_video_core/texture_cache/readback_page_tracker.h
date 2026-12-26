// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <map>
#include <vector>
#include <cstdint>

namespace VideoCommon {

// Reading back only the pages the CPU observes is validated with native execution on macOS.
#if defined(__APPLE__)
inline constexpr bool OBSERVED_READBACK = true;
#else
inline constexpr bool OBSERVED_READBACK = false;
#endif

// Tracks CPU observations separately from GPU ownership. A new observation must
// synchronously initialize its backing before relying on asynchronous publications.
class ReadbackPageTracker {
public:
    static constexpr uint64_t PAGE_SIZE = 4096;

    bool Observe(uint64_t address, uint64_t size) {
        bool known = true;
        ForPages(address, size, [&](uint64_t page) {
            if (!pages.contains(page)) {
                pages.emplace(page, Page{++serial, {{0, PAGE_SIZE, 0}}});
                known = false;
            }
        });
        return known;
    }

    bool Contains(uint64_t address, uint64_t size) const {
        bool known = true;
        ForPages(address, size, [&](uint64_t page) { known &= pages.contains(page); });
        return known;
    }

    uint64_t Serial() const { return serial; }

    void MarkSynchronized(uint64_t address, uint64_t size) {
        if (size == 0) return;
        const uint64_t stamp = ++serial;
        for (std::map<uint64_t, Page>::iterator it = pages.lower_bound(address & ~(PAGE_SIZE - 1));
             it != pages.end() && it->first < address + size; ++it) {
            const uint64_t lo = std::max(address, it->first) - it->first;
            const uint64_t hi = std::min(address + size, it->first + PAGE_SIZE) - it->first;
            std::vector<Version> next;
            for (const Version& span : it->second.versions) {
                if (span.end <= lo || span.begin >= hi) { next.push_back(span); continue; }
                if (span.begin < lo) next.push_back({span.begin, lo, span.serial});
                next.push_back({std::max(span.begin, lo), std::min(span.end, hi), stamp});
                if (span.end > hi) next.push_back({hi, span.end, span.serial});
            }
            // Bound metadata to actual byte boundaries, not the number of readbacks.
            std::vector<Version>::iterator out = next.begin();
            for (std::vector<Version>::iterator in = next.begin(); in != next.end(); ++in) {
                if (out != next.begin() && (out - 1)->serial == in->serial) {
                    (out - 1)->end = in->end;
                } else *out++ = *in;
            }
            next.erase(out, next.end());
            it->second.versions = std::move(next);
        }
    }

    void Forget(uint64_t address, uint64_t size) {
        if (size == 0) return;
        std::map<uint64_t, Page>::iterator first = pages.lower_bound(address & ~(PAGE_SIZE - 1));
        std::map<uint64_t, Page>::iterator last = pages.lower_bound(address + size);
        pages.erase(first, last);
    }

    template <typename F>
    void ForEachRange(uint64_t address, uint64_t size, uint64_t snapshot_serial, F&& publish) const {
        if (size == 0) return;
        const uint64_t end = address + size;
        uint64_t begin{}, run_end{};
        const auto flush = [&] {
            if (begin < run_end) publish(begin - address, run_end - begin);
            begin = run_end = 0;
        };
        for (std::map<uint64_t, Page>::const_iterator it = pages.lower_bound(address & ~(PAGE_SIZE - 1));
             it != pages.end() && it->first < end; ++it) {
            // An old copy cannot initialize a new observation or overwrite bytes
            // updated by a later synchronous copy, even through a partial-page alias.
            if (it->second.observed > snapshot_serial) { flush(); continue; }
            for (const Version& span : it->second.versions) {
                if (span.serial > snapshot_serial) { flush(); continue; }
                const uint64_t lo = std::max(address, it->first + span.begin);
                const uint64_t hi = std::min(end, it->first + span.end);
                if (lo >= hi) continue;
                if (begin < run_end && lo != run_end) flush();
                if (begin == run_end) begin = lo;
                run_end = hi;
            }
        }
        flush();
    }

private:
    template <typename F>
    static void ForPages(uint64_t address, uint64_t size, F&& f) {
        if (size == 0) return;
        const uint64_t end = address + size;
        for (uint64_t page = address & ~(PAGE_SIZE - 1); page < end; page += PAGE_SIZE) f(page);
    }
    struct Version { uint64_t begin; uint64_t end; uint64_t serial; };
    struct Page { uint64_t observed; std::vector<Version> versions; };
    std::map<uint64_t, Page> pages;
    uint64_t serial{};
};

} // namespace VideoCommon
