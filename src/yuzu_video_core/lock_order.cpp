// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/lock_order.h"

#ifdef NXEMU_CHECK_LOCK_ORDER

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace Common::LockOrder {
namespace {

constexpr std::size_t MaxNames = 64;
using Names = std::bitset<MaxNames>;

struct Held {
    const void* lock;
    std::size_t name;
};

/// The orders seen since the start: after[a] holds b when a thread asked for b while it held a
struct Graph {
    std::mutex mutex;
    std::vector<std::string> names;
    std::array<Names, MaxNames> after;
};

Graph& TheGraph() {
    // Never destroyed: locks are still used while the module unloads
    static Graph* const graph = new Graph;
    return *graph;
}

void PrintCycle(const char* cycle) {
    std::fprintf(stderr, "lock order cycle: %s\n", cycle);
    std::fflush(stderr);
}

using Clock = std::chrono::steady_clock;

/// NXEMU_LOCK_REPORT=1 writes every order seen, and every 5 seconds who waited for each lock
bool Reporting() {
    static const bool reporting = [] {
        const char* const value = std::getenv("NXEMU_LOCK_REPORT");
        return value != nullptr && value[0] == '1';
    }();
    return reporting;
}

struct WaitCount {
    std::atomic<std::uint64_t> taken;
    std::atomic<std::uint64_t> waited;
    std::atomic<std::uint64_t> nanoseconds;
    std::atomic<std::uint64_t> longest;
};

/// By who asks: the GPU, decode and fence threads are known by what they hold
constexpr std::array ThreadNames{"GPU", "decode", "fence", "others"};
std::array<std::array<WaitCount, MaxNames>, ThreadNames.size()> waits;
std::atomic<Clock::rep> next_report{};
/// A shorter time is a lock nobody held
constexpr std::uint64_t FreeNanoseconds = 300;
thread_local Clock::time_point wait_start;

std::atomic<Reporter> reporter{&PrintCycle};
thread_local std::vector<Held> held;
thread_local std::array<Names, MaxNames> known;

std::size_t NameIndex(const char* name);

std::size_t ThreadIndex() {
    static const std::array names{NameIndex(GpuExecution), NameIndex("GPU decode"),
                                  NameIndex(FenceThread)};
    for (std::size_t thread = 0; thread < names.size(); ++thread) {
        if (std::ranges::any_of(held, [&](const Held& entry) { return entry.name == names[thread]; })) {
            return thread;
        }
    }
    return names.size();
}

void PrintWaits() {
    std::vector<std::string> names;
    {
        std::scoped_lock lock{TheGraph().mutex};
        names = TheGraph().names;
    }
    for (std::size_t thread = 0; thread < waits.size(); ++thread) {
        for (std::size_t name = 0; name < names.size(); ++name) {
            WaitCount& count = waits[thread][name];
            if (const std::uint64_t taken = count.taken.exchange(0); taken != 0) {
                std::fprintf(stderr,
                             "lock waits: %-6s %-24s taken %9llu waited %7llu total %9.3f ms longest %8.3f ms\n",
                             ThreadNames[thread], names[name].c_str(),
                             static_cast<unsigned long long>(taken),
                             static_cast<unsigned long long>(count.waited.exchange(0)),
                             static_cast<double>(count.nanoseconds.exchange(0)) / 1e6,
                             static_cast<double>(count.longest.exchange(0)) / 1e6);
            }
        }
    }
    std::fflush(stderr);
}

void CountWait(std::size_t name) {
    const Clock::time_point now = Clock::now();
    WaitCount& count = waits[ThreadIndex()][name];
    count.taken.fetch_add(1, std::memory_order_relaxed);
    if (wait_start != Clock::time_point{}) {
        const std::uint64_t waited = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - wait_start).count());
        wait_start = {};
        if (waited > FreeNanoseconds) {
            count.waited.fetch_add(1, std::memory_order_relaxed);
            count.nanoseconds.fetch_add(waited, std::memory_order_relaxed);
            if (waited > count.longest.load(std::memory_order_relaxed)) {
                count.longest.store(waited, std::memory_order_relaxed);
            }
        }
    }
    Clock::rep due = next_report.load(std::memory_order_relaxed);
    if (now.time_since_epoch().count() >= due &&
        next_report.compare_exchange_strong(due, (now + std::chrono::seconds{5}).time_since_epoch().count()) &&
        due != 0) {
        PrintWaits();
    }
}

std::size_t NameIndex(const char* name) {
    thread_local std::vector<std::pair<const char*, std::size_t>> cache;
    for (const auto& [text, index] : cache) {
        if (text == name) {
            return index;
        }
    }
    Graph& graph = TheGraph();
    std::scoped_lock lock{graph.mutex};
    const std::vector<std::string>::iterator it =
        std::ranges::find(graph.names, std::string_view{name});
    const std::size_t index = static_cast<std::size_t>(it - graph.names.begin());
    if (it == graph.names.end()) {
        if (index == MaxNames) {
            std::fputs("lock order: too many names\n", stderr);
            std::abort();
        }
        graph.names.emplace_back(name);
    }
    cache.emplace_back(name, index);
    return index;
}

/// Finds a chain of orders between two names, both included. Empty if there is none.
std::vector<std::size_t> FindPath(const Graph& graph, std::size_t from, std::size_t to) {
    std::array<std::size_t, MaxNames> previous{};
    Names seen;
    std::vector<std::size_t> open{from};
    seen.set(from);
    for (std::size_t next = 0; next < open.size(); ++next) {
        const std::size_t name = open[next];
        if (name == to) {
            std::vector<std::size_t> path{to};
            while (path.back() != from) {
                path.push_back(previous[path.back()]);
            }
            std::ranges::reverse(path);
            return path;
        }
        for (std::size_t other = 0; other < MaxNames; ++other) {
            if (graph.after[name].test(other) && !seen.test(other)) {
                seen.set(other);
                previous[other] = name;
                open.push_back(other);
            }
        }
    }
    return {};
}

} // namespace

void SetReporter(Reporter reporter_) {
    reporter.store(reporter_ != nullptr ? reporter_ : &PrintCycle);
}

void Wait(const void* lock, const char* name) {
    if (Reporting()) {
        wait_start = Clock::now();
    }
    if (held.empty()) {
        return;
    }
    if (std::ranges::any_of(held, [lock](const Held& entry) { return entry.lock == lock; })) {
        // Taken again by its owner
        return;
    }
    const std::size_t wanted = NameIndex(name);
    for (const Held& entry : held) {
        if (entry.name == wanted || known[entry.name].test(wanted)) {
            continue;
        }
        known[entry.name].set(wanted);
        std::string cycle;
        {
            Graph& graph = TheGraph();
            std::scoped_lock graph_lock{graph.mutex};
            if (graph.after[entry.name].test(wanted)) {
                continue;
            }
            if (Reporting()) {
                std::fprintf(stderr, "lock order: %s -> %s\n", graph.names[entry.name].c_str(),
                             graph.names[wanted].c_str());
            }
            const std::vector<std::size_t> path = FindPath(graph, wanted, entry.name);
            graph.after[entry.name].set(wanted);
            if (!path.empty()) {
                cycle = graph.names[entry.name];
                for (const std::size_t step : path) {
                    cycle += " -> " + graph.names[step];
                }
                cycle += " (this thread holds:";
                for (const Held& other : held) {
                    cycle += " [" + graph.names[other.name] + "]";
                }
                cycle += ")";
            }
        }
        if (!cycle.empty()) {
            reporter.load()(cycle.c_str());
        }
    }
}

void Take(const void* lock, const char* name) {
    const std::size_t index = NameIndex(name);
    if (Reporting()) {
        CountWait(index);
    }
    held.push_back({lock, index});
}

void Release(const void* lock) {
    const std::vector<Held>::reverse_iterator it =
        std::find_if(held.rbegin(), held.rend(),
                     [lock](const Held& entry) { return entry.lock == lock; });
    if (it != held.rend()) {
        held.erase(std::next(it).base());
    }
}

} // namespace Common::LockOrder

#endif // NXEMU_CHECK_LOCK_ORDER
