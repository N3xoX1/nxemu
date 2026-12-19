// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cassert>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <thread>
#include <vector>
#include "yuzu_video_core/android/performance_hint.h"
#include "yuzu_common/dynamic_library.h"

using namespace std::chrono_literals;
struct APerformanceHintManager {};
struct APerformanceHintSession {};

namespace TestAdpf {
APerformanceHintManager manager;
APerformanceHintSession session;
bool manager_available = true, create_fails = false, reject_multi_thread = false;
int created = 0, closed = 0, reports = 0, updated = 0, error = 0;
int64_t actual = 0, target = 0;
std::vector<int32_t> created_tids;
APerformanceHintManager* GetManager() { return manager_available ? &manager : nullptr; }
APerformanceHintSession* Create(APerformanceHintManager*, const int32_t* tids, size_t count,
                                int64_t budget) {
    assert(count >= 1 && tids[0] == 73);
    ++created;
    created_tids.assign(tids, tids + count);
    target = budget;
    if (create_fails || (reject_multi_thread && count > 1)) {
        return nullptr;
    }
    return &session;
}
void Close(APerformanceHintSession* value) { assert(value == &session); ++closed; }
int Update(APerformanceHintSession*, int64_t value) { ++updated; target = value; return error; }
int Report(APerformanceHintSession*, int64_t value) { ++reports; actual = value; return error; }
void* Symbol(const char* name) {
    if (!std::strcmp(name, "APerformanceHint_getManager")) return reinterpret_cast<void*>(GetManager);
    if (!std::strcmp(name, "APerformanceHint_createSession")) return reinterpret_cast<void*>(Create);
    if (!std::strcmp(name, "APerformanceHint_closeSession")) return reinterpret_cast<void*>(Close);
    if (!std::strcmp(name, "APerformanceHint_updateTargetWorkDuration")) return reinterpret_cast<void*>(Update);
    if (!std::strcmp(name, "APerformanceHint_reportActualWorkDuration")) return reinterpret_cast<void*>(Report);
    assert(false);
    return nullptr;
}
std::chrono::nanoseconds Work(Common::Android::PerformanceHintSession& hint) {
    const auto start = std::chrono::steady_clock::now();
    hint.BeginWork();
    const auto until = std::chrono::steady_clock::now() + 1ms;
    while (std::chrono::steady_clock::now() < until) {}
    hint.EndWork();
    return std::chrono::steady_clock::now() - start;
}
}

int main() {
    using Common::Android::PerformanceHintSession;
    using namespace TestAdpf;
    constexpr std::array missing_symbols{"", "", "APerformanceHint_getManager",
        "APerformanceHint_createSession", "APerformanceHint_closeSession",
        "APerformanceHint_updateTargetWorkDuration", "APerformanceHint_reportActualWorkDuration"};
    for (size_t missing = 0; missing != missing_symbols.size(); ++missing) {
        library_available = missing != 0;
        manager_available = missing != 1;
        missing_symbol = missing_symbols[missing];
        PerformanceHintSession unavailable;
        assert(!unavailable.IsAvailable());
        unavailable.BeginWork(); unavailable.EndWork(); unavailable.ReportFrame(16ms);
        assert(created == 0);
    }
    library_available = manager_available = true;
    missing_symbol = "";
    {
        PerformanceHintSession hint;
        Work(hint); hint.ReportFrame(16ms);
        assert(created == 1 && reports == 0 && target == 16'000'000);
        hint.EndWork(); // An unmatched end must not count time since the epoch.
        const auto elapsed = Work(hint); hint.ReportFrame(16ms);
        // A loaded CI runner may preempt Work for more than 100 ms. Compare
        // against its measured interval rather than a fixed scheduling limit.
        assert(reports == 1 && actual > 0 && actual <= elapsed.count());
        Work(hint); hint.ReportFrame(33ms);
        assert(updated == 1 && reports == 1 && target == 33'000'000);
        Work(hint); hint.ReportFrame(33ms);
        assert(reports == 2);
        hint.ReportFrame(0ns);
        assert(closed == 1);
        Work(hint); hint.ReportFrame(8ms);
        assert(created == 2 && reports == 2);
        std::this_thread::sleep_for(270ms); // Resume discards the previous partial period.
        Work(hint); hint.ReportFrame(8ms);
        assert(created == 3 && closed == 2 && reports == 2);
        error = 32; // EPIPE must close the session and stop retrying.
        Work(hint); hint.ReportFrame(8ms);
        assert(closed == 3 && reports == 3);
        Work(hint); hint.ReportFrame(8ms);
        assert(created == 3 && reports == 3);
    }
    assert(closed == 3);
    error = 0;
    {
        PerformanceHintSession hint;
        hint.ReportFrame(16ms);
        error = 32;
        hint.ReportFrame(33ms);
        assert(updated == 2 && closed == 4);
        hint.ReportFrame(16ms);
        assert(created == 4);
    }
    create_fails = true;
    {
        PerformanceHintSession hint;
        hint.ReportFrame(16ms); hint.ReportFrame(16ms);
        assert(created == 5);
    }
    assert(closed == 4);
    create_fails = false;
    error = 0;
    {
        PerformanceHintSession hint;
        hint.ReportFrame(16ms);
    }
    assert(created == 6 && closed == 5); // Worker exit closes its session once.
    {
        PerformanceHintSession hint;
        hint.ReportFrame(16ms);
        const auto elapsed = Work(hint);
        // Do not BeginWork after this wait: an oversleep past the 250 ms
        // resume threshold is valid behavior and would recreate the session.
        std::this_thread::sleep_for(150ms);
        hint.ReportFrame(16ms);
        assert(created == 7 && reports == 4 && actual > 0 && actual <= elapsed.count());
    }
    assert(closed == 6);

    {
        PerformanceHintSession hint;
        assert(hint.IsAvailable());
        hint.ReportFrame(16ms);
        assert(created_tids.size() == 1 && created_tids[0] == 73);
        const std::chrono::nanoseconds first = Work(hint);
        std::this_thread::sleep_for(10ms); // Time between work blocks is not counted.
        const std::chrono::nanoseconds second = Work(hint);
        const std::chrono::nanoseconds combined = hint.TakeWorkDuration();
        assert(combined >= 2ms && combined <= first + second);
        assert(hint.TakeWorkDuration() == 0ns);
        hint.ReportFrameDuration(combined, 16ms);
        assert(reports == 5 && actual == combined.count());
        hint.ReportFrame(0ns);
        assert(closed == 7);
    }

    {
        PerformanceHintSession hint;
        hint.ReportFrameDuration({}, 16ms);
        assert(created == 9 && reports == 5 && target == 16'000'000);
        hint.ReportFrameDuration(14ms, 16ms);
        assert(reports == 6 && actual == 14'000'000);
        hint.ReportFrameDuration({}, 16ms);
        assert(reports == 6 && closed == 7);
        hint.ReportFrameDuration(15ms, 33ms);
        assert(updated == 3 && reports == 6 && target == 33'000'000);
        hint.ReportFrameDuration(16ms, 33ms);
        assert(reports == 7 && actual == 16'000'000);
        hint.ReportFrameDuration({}, {});
        assert(closed == 8);
    }

    {
        PerformanceHintSession hint;
        hint.AddThread(0);
        hint.AddThread(-5);
        hint.AddThread(73);
        hint.AddThread(84);
        hint.AddThread(84);
        hint.ReportFrameDuration(10ms, 16ms);
        assert(created == 10 && created_tids == (std::vector<int32_t>{73, 84}));
        assert(hint.HasThread(73) && hint.HasThread(84) && !hint.HasThread(91));
        hint.AddThread(84);
        assert(closed == 8);
        hint.AddThread(91);
        assert(closed == 9);
        hint.ReportFrameDuration(11ms, 16ms);
        assert(created == 11 && created_tids == (std::vector<int32_t>{73, 84, 91}));
    }
    assert(closed == 10);

    reject_multi_thread = true; // Fall back to the owning thread alone.
    {
        PerformanceHintSession hint;
        hint.AddThread(84);
        hint.ReportFrameDuration(10ms, 16ms);
        assert(hint.IsAvailable());
        assert(created == 13 && created_tids == (std::vector<int32_t>{73}));
        assert(hint.HasThread(73) && !hint.HasThread(84));
        hint.ReportFrameDuration(12ms, 16ms);
        assert(reports == 8 && actual == 12'000'000);
    }
    assert(closed == 11);
    reject_multi_thread = false;
    {
        using Common::Android::PerformanceHintWait;
        PerformanceHintSession hint;
        hint.ReportFrame(16ms);
        hint.BeginWork();
        {
            const PerformanceHintWait wait;
            std::this_thread::sleep_for(20ms);
        }
        hint.EndWork();
        assert(hint.TakeWorkDuration() < 20ms);
        {
            const PerformanceHintWait wait; // Not inside work, so not subtracted.
            std::this_thread::sleep_for(5ms);
        }
        const std::chrono::nanoseconds elapsed = Work(hint);
        const std::chrono::nanoseconds counted = hint.TakeWorkDuration();
        assert(counted >= 1ms && counted <= elapsed);
        assert(PerformanceHintWait::Take() == 0ns);
    }
    assert(created == 14 && closed == 12);
}
