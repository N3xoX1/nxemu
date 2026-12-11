// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/coherence/observer.h"

#ifdef NXEMU_COHERENCE_OBSERVER

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "yuzu_common/logging/log.h"

namespace VideoCommon::Coherence {
namespace {

// 1024 granules of 4 bytes per 4 KiB page: guest stores are 4 byte aligned or larger
constexpr std::uint32_t GRANULE_BITS = 2;
constexpr std::uint32_t GRANULES = 4096 >> GRANULE_BITS;
constexpr std::uint64_t REPORT_FRAMES = 600;
constexpr std::size_t MAX_SAMPLES = 16;

using Mask = std::array<std::uint64_t, GRANULES / 64>;

/// Granules touched by [begin, end): what a write may have changed
std::pair<std::uint32_t, std::uint32_t> Outer(std::uint32_t begin, std::uint32_t end) {
    return {begin >> GRANULE_BITS, ((end - 1) >> GRANULE_BITS) + 1};
}

/// Granules fully covered by [begin, end): what a write surely replaced
std::pair<std::uint32_t, std::uint32_t> Inner(std::uint32_t begin, std::uint32_t end) {
    return {(begin + (1U << GRANULE_BITS) - 1) >> GRANULE_BITS, end >> GRANULE_BITS};
}

template <typename Func>
void ForWords(std::pair<std::uint32_t, std::uint32_t> granules, Func&& func) {
    for (std::uint32_t g = granules.first; g < granules.second;) {
        const std::uint32_t word = g / 64;
        const std::uint32_t bit = g % 64;
        const std::uint32_t count = std::min<std::uint32_t>(64 - bit, granules.second - g);
        const std::uint64_t bits = count == 64 ? ~std::uint64_t{0}
                                               : ((std::uint64_t{1} << count) - 1) << bit;
        func(word, bits);
        g += count;
    }
}

bool Empty(const Mask& mask) {
    for (const std::uint64_t word : mask) {
        if (word != 0) {
            return false;
        }
    }
    return true;
}

struct RangeStats {
    std::uint64_t count = 0;
    std::uint64_t bytes = 0;
    std::uint64_t partial_page = 0;    ///< start or end inside a 4 KiB page
    std::uint64_t partial_granule = 0; ///< start or end inside a 64 byte granule
    std::uint64_t on_aliased_pages = 0;
    std::array<std::uint64_t, 4> sizes{}; ///< < 256 B, < 4 KiB, < 64 KiB, larger
};

struct Sample {
    std::uint64_t frame;
    std::uint64_t device_addr;
    std::uint64_t size;
    std::uint64_t physical_page;
    bool cache_asked;
};

struct State {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, Mask> gpu_data; ///< physical page -> granules
    std::unordered_set<std::uint64_t> aliased;
    std::array<RangeStats, 6> ranges{};
    std::uint64_t maps = 0;
    std::uint64_t alias_events = 0;
    std::uint64_t alias_pages_max = 0;
    std::uint64_t cpu_writes = 0;
    std::uint64_t cpu_writes_on_gpu_data = 0;
    std::uint64_t missed = 0;
    std::uint64_t filtered = 0;
    std::uint64_t conservative = 0;
    std::uint64_t conservative_tracker = 0; ///< from the page tracker, the write waits for a flush
    std::uint64_t frames = 0;
    std::vector<Sample> samples;
};

State& GetState() {
    static State state;
    return state;
}

const char* EventName(std::size_t index) {
    static constexpr std::array<const char*, 6> names{"buffer GPU writes", "image GPU writes (alias check on first and last page)",
                                                      "guest downloads", "engine writes",
                                                      "unmaps", "discarded GPU writes"};
    return names[index];
}

std::string Report(State& s) {
    std::string out = fmt::format("Coherence observer, {} frames\n", s.frames);
    out += fmt::format("  SMMU maps {}, alias events {}, aliased pages now {} (max {})\n", s.maps,
                       s.alias_events, s.aliased.size(), s.alias_pages_max);
    for (std::size_t i = 0; i < s.ranges.size(); ++i) {
        const RangeStats& r = s.ranges[i];
        out += fmt::format("  {}: {} ({} MiB), partial page {}, partial 64 B {}, on aliased pages "
                           "{}, sizes <256 B {} / <4 KiB {} / <64 KiB {} / larger {}\n",
                           EventName(i), r.count, r.bytes >> 20, r.partial_page,
                           r.partial_granule, r.on_aliased_pages, r.sizes[0], r.sizes[1],
                           r.sizes[2], r.sizes[3]);
    }
    out += fmt::format("  pages holding GPU data now {}\n", s.gpu_data.size());
    out += fmt::format("  CPU writes {}, over GPU data {}: cache missed {}, buffer cache not "
                       "asked {}, cache conservative {} (page tracker {})\n",
                       s.cpu_writes, s.cpu_writes_on_gpu_data, s.missed, s.filtered,
                       s.conservative, s.conservative_tracker);
    for (const Sample& sample : s.samples) {
        out += fmt::format("    {} frame {} device 0x{:X} size 0x{:X} physical page 0x{:X}\n",
                           sample.cache_asked ? "missed" : "not asked", sample.frame,
                           sample.device_addr, sample.size, sample.physical_page);
    }
    return out;
}

void Publish(State& s) {
    const std::string text = Report(s);
    LOG_INFO(HW_GPU, "{}", text);
    if (const char* path = std::getenv("NXEMU_COHERENCE_REPORT"); path != nullptr && *path != 0) {
        if (std::FILE* file = std::fopen(path, "wb")) {
            std::fwrite(text.data(), 1, text.size(), file);
            std::fclose(file);
        }
    }
}

} // namespace

Observer& Observer::Instance() {
    static Observer observer;
    return observer;
}

namespace {

void CountRange(State& s, Observer::Event event, std::uint64_t device_addr, std::uint64_t size) {
    RangeStats& r = s.ranges[static_cast<std::size_t>(event)];
    const std::uint64_t end = device_addr + size;
    ++r.count;
    r.bytes += size;
    if (((device_addr | end) & (Observer::PAGE_SIZE - 1)) != 0) {
        ++r.partial_page;
    }
    if (((device_addr | end) & 63) != 0) {
        ++r.partial_granule;
    }
    ++r.sizes[size < 256 ? 0 : size < Observer::PAGE_SIZE ? 1 : size < 65536 ? 2 : 3];
}

void SetGpuData(State& s, std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
    ForWords(Outer(begin, end), [&mask = s.gpu_data[page]](std::uint32_t word, std::uint64_t bits) {
        mask[word] |= bits;
    });
}

void ClearGpuData(State& s, std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
    const auto it = s.gpu_data.find(page);
    if (it == s.gpu_data.end()) {
        return;
    }
    ForWords(Inner(begin, end), [&mask = it->second](std::uint32_t word, std::uint64_t bits) {
        mask[word] &= ~bits;
    });
    if (Empty(it->second)) {
        s.gpu_data.erase(it);
    }
}

bool HasGpuData(const State& s, std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
    const auto it = s.gpu_data.find(page);
    if (it == s.gpu_data.end()) {
        return false;
    }
    bool found = false;
    ForWords(Outer(begin, end), [&](std::uint32_t word, std::uint64_t bits) {
        found |= (it->second[word] & bits) != 0;
    });
    return found;
}

} // namespace

void Observer::RecordRange(Event event, std::uint64_t device_addr, std::uint64_t size,
                           const std::vector<Piece>& pieces) {
    State& s = GetState();
    std::scoped_lock lock{s.mutex};
    CountRange(s, event, device_addr, size);
    bool on_aliased_page = false;
    for (const Piece& piece : pieces) {
        on_aliased_page = on_aliased_page || s.aliased.contains(piece.page);
        switch (event) {
        case Event::BufferGpuWrite:
            SetGpuData(s, piece.page, piece.begin, piece.end);
            break;
        case Event::ImageGpuWrite:
            break;
        case Event::Unmap:
            // Do not clear physical GPU data while another SMMU alias still maps this page
            if (!s.aliased.contains(piece.page)) {
                ClearGpuData(s, piece.page, piece.begin, piece.end);
            }
            break;
        case Event::GuestDownload:
        case Event::EngineWrite:
        case Event::DiscardedGpuWrite:
            ClearGpuData(s, piece.page, piece.begin, piece.end);
            break;
        }
    }
    if (on_aliased_page) {
        ++s.ranges[static_cast<std::size_t>(event)].on_aliased_pages;
    }
}

void Observer::CheckCpuWrite(std::uint64_t device_addr, std::uint64_t size,
                             const std::vector<Piece>& pieces, bool cache_asked,
                             bool cache_has_gpu_data, bool cache_keeps_gpu_data) {
    State& s = GetState();
    std::scoped_lock lock{s.mutex};
    bool observed = false;
    std::uint64_t page = 0;
    for (const Piece& piece : pieces) {
        if (HasGpuData(s, piece.page, piece.begin, piece.end)) {
            observed = true;
            page = piece.page;
            break;
        }
    }
    if (!cache_keeps_gpu_data) {
        for (const Piece& piece : pieces) {
            ClearGpuData(s, piece.page, piece.begin, piece.end);
        }
    }
    ++s.cpu_writes;
    if (!observed) {
        if (cache_has_gpu_data) {
            ++s.conservative;
            s.conservative_tracker += cache_keeps_gpu_data ? 1 : 0;
        }
        return;
    }
    ++s.cpu_writes_on_gpu_data;
    if (cache_has_gpu_data) {
        return;
    }
    ++(cache_asked ? s.missed : s.filtered);
    if (s.samples.size() < MAX_SAMPLES) {
        s.samples.push_back({s.frames, device_addr, size, page, cache_asked});
    }
}

void Observer::OnAliasMapped(std::uint64_t physical_page) {
    State& s = GetState();
    std::scoped_lock lock{s.mutex};
    ++s.alias_events;
    s.aliased.insert(physical_page);
    s.alias_pages_max = std::max<std::uint64_t>(s.alias_pages_max, s.aliased.size());
}

void Observer::OnAliasReleased(std::uint64_t physical_page) {
    State& s = GetState();
    std::scoped_lock lock{s.mutex};
    s.aliased.erase(physical_page);
}

void Observer::OnMap() {
    State& s = GetState();
    std::scoped_lock lock{s.mutex};
    ++s.maps;
}

void Observer::OnFrame() {
    State& s = GetState();
    std::scoped_lock lock{s.mutex};
    static const bool report_file = [] {
        const char* path = std::getenv("NXEMU_COHERENCE_REPORT");
        return path != nullptr && *path != 0;
    }();
    // Short runs (GPU capture replays) still leave a report file
    if (++s.frames % REPORT_FRAMES == 0 || (report_file && s.frames % 30 == 0)) {
        Publish(s);
    }
}

} // namespace VideoCommon::Coherence

#endif
