// SPDX-License-Identifier: GPL-2.0-or-later

// A CPU read writes every result the GPU work completed. The GPU thread can be between adding a
// report and protecting its page: that report must keep its place until its page is counted.

#include "../fast_copy/fixture.h"
#include "yuzu_video_core/query_cache/query_cache.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

IModuleNotification* g_notify{};
IModuleSettings* g_settings{};

namespace {

using VideoCommon::QueryType;

unsigned failures{};

void Check(bool ok, const char* message) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", message);
    }
}

struct Runtime;

struct Params {
    using RuntimeType = Runtime;
    static constexpr bool OPENS_WRITTEN_RESULT_PAGES = true;
};

constexpr GPUVAddr A = CopyFixture::Source + 0x10;
constexpr GPUVAddr OTHER_PAGE = CopyFixture::Source + 0x3010;
constexpr GPUVAddr SAME_PAGE = CopyFixture::Source + 0x20;

/// The report at A waits for GPU work. The others have a value at once, as a counter without draws
/// since its last report.
struct Runtime {
    VideoCommon::GuestStreamer<Params> payloads{static_cast<size_t>(QueryType::Payload), *this};
    VideoCommon::GuestStreamer<Params> samples{static_cast<size_t>(QueryType::ZPassPixelCount64),
                                               *this};

    VideoCommon::StreamerInterface* GetStreamerInterface(QueryType type) {
        switch (type) {
        case QueryType::Payload:
            return &payloads;
        case QueryType::ZPassPixelCount64:
            return &samples;
        default:
            return nullptr;
        }
    }
    void BindGraphicsState(VideoCommon::IR::GraphicsState*) {}
    void Barriers(bool) {}
    template <typename SyncValuesType>
    void SyncValues(std::span<SyncValuesType>) {}

    uint64_t ReportTick(const VideoCommon::QueryBase& report) const noexcept {
        return report.guest_address == A ? 1 : 0;
    }
    bool WaitReportTick(uint64_t) {
        return true;
    }
    uint64_t ReportValue(const VideoCommon::QueryBase& report) const noexcept {
        return report.value;
    }
};

/// Keeps the operations a fence would run
struct FenceRasterizer : TestRasterizer {
    std::vector<std::function<void()>> operations;
    bool early_signal{true};
    bool CommitReadbacksForEarlySignal() override {
        return early_signal;
    }
    void SyncOperation(std::function<void()>&& func) override {
        operations.push_back(std::move(func));
    }
    void RetireFence() {
        for (const std::function<void()>& operation : std::exchange(operations, {})) {
            operation();
        }
    }
};

struct TestCache : VideoCommon::QueryCacheBase<Params> {
    TestCache(Tegra::GPU& gpu, VideoCore::RasterizerInterface& rasterizer_,
              Tegra::MaxwellDeviceMemoryManager& device, Runtime& runtime,
              Tegra::MemoryManager& memory)
        : QueryCacheBase{gpu, rasterizer_, device, runtime} {
        gpu_memory = &memory;
    }

    void Report(GPUVAddr address, uint32_t value) {
        CounterReport(address, QueryType::ZPassPixelCount64, {}, value, 0, 0);
    }
    void ReportPayload(GPUVAddr address, QueryType type, uint32_t payload) {
        CounterReport(address, type, {}, payload, 0, 0);
    }
    bool IsPending(DAddr address) {
        std::scoped_lock lock{cache_mutex};
        return pending_results.Any(address, sizeof(uint32_t));
    }
    uint32_t ProtectedResults(DAddr address) {
        std::scoped_lock lock{protected_result_mutex};
        const std::unordered_map<uint64_t, uint32_t>::const_iterator it =
            protected_result_counts.find(Common::AlignDown(address, Core::DEVICE_PAGESIZE));
        return it == protected_result_counts.end() ? 0 : it->second;
    }
    std::mutex& ProtectionMutex() {
        return protected_result_mutex;
    }
};

struct Fixture {
    CopyFixture memory;
    FenceRasterizer rasterizer;
    VideoCommon::Coherence::Manager coherence;
    Runtime runtime;
    // Only read for the time of reports with a timestamp, which these tests do not use
    alignas(std::max_align_t) std::byte gpu[64]{};
    TestCache cache{reinterpret_cast<Tegra::GPU&>(gpu), rasterizer, memory.device, runtime,
                    memory.gpu};

    Fixture() {
        memory.physical.protects_query_results = true;
        cache.SetCoherenceManager(&coherence);
    }
    uint32_t Guest(GPUVAddr address) {
        uint32_t value{};
        std::memcpy(&value, memory.device.GetPointer<uint8_t>(address), sizeof(value));
        return value;
    }
};

template <typename Condition>
bool WaitUntil(Condition&& condition) {
    const std::chrono::steady_clock::time_point end =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!condition()) {
        if (std::chrono::steady_clock::now() > end) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

void CheckDeferredPayloadOverwrite() {
    Fixture f;
    f.rasterizer.early_signal = false;
    f.cache.ReportPayload(A, QueryType::Payload, 0x44332211U);
    f.cache.Report(SAME_PAGE, 77);
    Check(f.cache.PendingPayload(A) == 0x44332211U, "release is visible before its fence");
    f.cache.InvalidateRegion(SAME_PAGE, 4, true);
    Check(f.cache.PendingPayload(A).has_value(), "a nearby store leaves the release intact");
    uint8_t* const bytes = f.memory.device.GetPointer<uint8_t>(A);
    f.cache.InvalidateRegion(A + 1, 1, true);
    bytes[1] = 0xAA;
    Check(!f.cache.PendingPayload(A), "a partial store cancels the comparison");
    f.cache.InvalidateRegion(A + 3, 1, true);
    bytes[3] = 0xBB;
    f.rasterizer.RetireFence();
    Check(f.Guest(A) == 0xBB33AA11U, "the fence preserves both stores and writes the other bytes");
    Check(f.Guest(SAME_PAGE) == 77, "the payload check leaves ordinary counters alone");

    f.cache.ReportPayload(A, QueryType::Payload, 88);
    Check(f.cache.PendingPayload(A) == 88U, "another release is pending");
    f.rasterizer.early_signal = true;
    f.cache.ReportPayload(A, QueryType::Payload, 99);
    Check(!f.cache.PendingPayload(A) && f.Guest(A) == 99, "an inline release replaces it");
    f.rasterizer.RetireFence();
    Check(f.Guest(A) == 99, "the older fence cannot undo the inline release");
}

void CheckUnprotectedPayloadHasNoTicket() {
    Fixture f;
    f.memory.physical.protects_query_results = false;
    f.rasterizer.early_signal = true;
    f.cache.Report(OTHER_PAGE, 55);
    f.cache.ReportPayload(A, QueryType::Payload, 7);
    Check(!f.cache.PendingPayload(A),
          "a payload without query protection does not register a pending ticket");
    f.rasterizer.RetireFence();
    Check(f.Guest(A) == 7 && f.Guest(OTHER_PAGE) == 55,
          "the fence still writes both unprotected reports");
}

void CheckReadWritesCompletedResults() {
    Fixture f;
    f.cache.Report(A, 11);
    f.cache.Report(OTHER_PAGE, 22);
    Check(f.cache.ProtectedResults(A) == 1 && f.cache.ProtectedResults(OTHER_PAGE) == 1,
          "both pages protected");
    Check(!f.cache.HasPendingResult(A, 4), "the read result is written");
    Check(f.Guest(A) == 11 && f.Guest(OTHER_PAGE) == 22, "completed results are written together");
    Check(f.cache.ProtectedResults(A) == 0 && f.cache.ProtectedResults(OTHER_PAGE) == 0,
          "written pages are open");
    f.rasterizer.RetireFence();
    Check(f.cache.ProtectedResults(A) == 0 && f.cache.ProtectedResults(OTHER_PAGE) == 0,
          "the fence does not open them twice");
}

void CheckReadDuringReport(GPUVAddr late) {
    Fixture f;
    f.cache.Report(A, 11);

    // Stops the GPU thread after it added the late report, before it counts its page
    std::unique_lock<std::mutex> stop{f.cache.ProtectionMutex()};
    std::thread gpu_thread{[&] { f.cache.Report(late, 22); }};
    Check(WaitUntil([&] { return f.cache.IsPending(late); }), "the late report is added");

    std::atomic<bool> still_pending{true};
    std::thread reader{[&] { still_pending = f.cache.HasPendingResult(A, 4); }};
    Check(WaitUntil([&] { return !f.cache.IsPending(A); }), "the read result is written");
    if (!f.cache.IsPending(late)) {
        // Both threads would now race on a page count that does not exist
        std::fprintf(stderr, "FAIL: a read retired a report whose page is not protected yet\n");
        std::_Exit(EXIT_FAILURE);
    }
    stop.unlock();
    reader.join();
    gpu_thread.join();

    Check(!still_pending, "the read does not wait for the late report");
    Check(f.Guest(A) == 11 && f.Guest(late) == 0, "only the read result is written");
    Check(f.cache.ProtectedResults(late) == 1, "the late report protects its page");
    Check(!f.cache.HasPendingResult(late, 4) && f.Guest(late) == 22, "a later read writes it");
    f.rasterizer.RetireFence();
    Check(f.cache.ProtectedResults(A) == 0 && f.cache.ProtectedResults(late) == 0,
          "no page stays protected");
}

} // namespace

// A backend without a counter for a report still answers it. The guest OpenGL driver of NVIDIA waits
// for the payload of its 32-bit pixel counts.
void CheckReportsWithoutCounter() {
    Fixture f;
    f.cache.ReportPayload(OTHER_PAGE, QueryType::ZPassPixelCount, 77);
    f.cache.ReportPayload(SAME_PAGE, QueryType::VerticesGenerated, 77);
    (void)f.cache.HasPendingResult(OTHER_PAGE, 4);
    (void)f.cache.HasPendingResult(SAME_PAGE, 4);
    f.rasterizer.RetireFence();
    Check(f.Guest(OTHER_PAGE) == 77, "a 32-bit pixel count leads with its payload");
    Check(f.Guest(SAME_PAGE) == 1, "the other reports give a count of one");
}

int main() {
    CheckDeferredPayloadOverwrite();
    CheckUnprotectedPayloadHasNoTicket();
    CheckReadWritesCompletedResults();
    CheckReportsWithoutCounter();
    CheckReadDuringReport(OTHER_PAGE);
    CheckReadDuringReport(SAME_PAGE);
    if (failures == 0) {
        std::puts("query result protection: ok");
    }
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
