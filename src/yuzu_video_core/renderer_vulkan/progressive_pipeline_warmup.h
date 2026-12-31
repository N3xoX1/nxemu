// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "yuzu_video_core/memory_budget.h"
#include "yuzu_video_core/renderer_vulkan/native_pipeline_build_queue.h"

namespace Vulkan {

// Holds admission back while under_pressure answers true. It is asked on the admission thread, without the lock.
// Nothing queued or built is discarded, and Demand never waits for it.
struct WarmupPressurePolicy {
    std::function<bool()> under_pressure;
    std::chrono::milliseconds backoff{250};
    std::chrono::milliseconds max_wait{VideoCommon::MemoryBudget::SpeculationMaxWait};
};

// Owns admission/synchronization only. Compiler inputs and completed Vulkan
// objects belong to the cache owner, which publishes them on its GPU thread.
// One speculative request at a time, sharing the runtime compiler limit.
class ProgressivePipelineWarmup {
public:
    enum class DemandResult { Runtime, Pending, Complete };
    using Clock = std::chrono::steady_clock;

    // finished_: called once per job that leaves the queue (built, failed, or taken by the runtime).
    ProgressivePipelineWarmup(NativePipelineBuildQueue& queue_, size_t count,
                              std::function<bool(size_t)> build_,
                              std::function<void()> finished_ = {},
                              WarmupPressurePolicy pressure_ = {})
        : queue(queue_), build(std::move(build_)), finished(std::move(finished_)),
          pressure(std::move(pressure_)), jobs(count),
          completed(std::make_unique_for_overwrite<size_t[]>(count)) {
        admission = std::jthread([this](std::stop_token stop) { Run(stop); });
    }
    ~ProgressivePipelineWarmup() {
        Stop();
        queue.WaitForRequests(); // No callback can outlive its build closure.
    }
    ProgressivePipelineWarmup(const ProgressivePipelineWarmup&) = delete;
    ProgressivePipelineWarmup& operator=(const ProgressivePipelineWarmup&) = delete;

    void Stop() {
        {
            // Serialize the stop predicate with both waits in Run. Otherwise the
            // notification can fall between checking the predicate and sleeping.
            std::scoped_lock lock(mutex);
            admission.request_stop();
        }
        changed.notify_all();
        if (admission.joinable()) admission.join();
        std::scoped_lock lock(mutex);
        for (Job& job : jobs) {
            if (job.status == Status::Running && queue.Cancel(job.request))
                job.status = Status::Cancelled;
        }
        changed.notify_all();
    }

    void RecordFrame(Clock::time_point now = Clock::now()) {
        std::scoped_lock lock(mutex);
        if (last_frame != Clock::time_point{} && now - last_frame > std::chrono::milliseconds(45))
            pause_until = std::max(pause_until, now + std::chrono::milliseconds(150));
        last_frame = now;
        // Admission already wakes at its previous deadline; extending it needs no notification.
    }

    // How many times admission waited for memory.
    [[nodiscard]] size_t PressurePauses() const noexcept {
        return pressure_pauses.load(std::memory_order_relaxed);
    }

    // Single consumer on the cache owner's GPU thread, then teardown after
    // draining it. Take a snapshot so slow cache insertions and reuse proofs
    // never hold up admission or a worker finishing the next pipeline.
    template<class Publish>
    void PublishReady(Publish publish) {
        const size_t end = ready_count.load(std::memory_order_acquire);
        while (published_count < end) {
            publish(completed[published_count]);
            ++published_count; // A throwing callback is retried on the next drain.
        }
    }

    DemandResult Demand(size_t index, bool allow_skip,
                        std::optional<size_t> next_variant = std::nullopt) {
        std::unique_lock lock(mutex);
        Job& job = jobs.at(index);
        // The live draw just selected this shader family. Only reorder existing jobs.
        // Leave urgent requests, the slow-frame pause and compiler limits untouched.
        if (next_variant && *next_variant < jobs.size() && *next_variant != index &&
            jobs[*next_variant].status == Status::Queued) {
            preferred = next_variant;
        }
        if (job.status == Status::Queued) {
            job.status = Status::Cancelled; // The runtime now owns this exact key.
            if (finished) finished();
            return DemandResult::Runtime;
        }
        if (job.status == Status::Running) {
            changed.wait(lock, [&] { return job.status != Status::Running || job.request; });
            if (job.status == Status::Running) {
                const NativePipelineBuildQueue::Handle request = job.request;
                lock.unlock();
                queue.Promote(request);
                if (allow_skip) return DemandResult::Pending;
                queue.RunNow(request);
                lock.lock();
                changed.wait(lock, [&] { return job.status != Status::Running; });
            }
        }
        return job.status == Status::Ready ? DemandResult::Complete : DemandResult::Runtime;
    }

private:
    enum class Status { Queued, Running, Ready, Failed, Cancelled };
    struct Job {
        Status status{Status::Queued};
        NativePipelineBuildQueue::Handle request;
    };
    void Build(size_t index) noexcept {
        bool success{};
        try { success = build(index); } catch (...) { /* Runtime retries failures. */ }
        {
            std::scoped_lock lock(mutex);
            jobs[index].status = success ? Status::Ready : Status::Failed;
            if (success) {
                // Writers are serialized by mutex. Each job finishes once and
                // published slots remain immutable for the session.
                const size_t slot = ready_count.load(std::memory_order_relaxed);
                completed[slot] = index;
                ready_count.store(slot + 1, std::memory_order_release);
            }
        }
        changed.notify_all();
        if (finished) finished();
    }
    bool UnderPressure() const noexcept {
        try { return pressure.under_pressure(); } catch (...) { return false; /* Unknown: build. */ }
    }
    // Returns once job i may start, or when it no longer needs to: stopped, or taken by the runtime.
    void WaitForAdmission(std::unique_lock<std::mutex>& lock, const std::stop_token& stop, size_t i) {
        Clock::time_point admit_at = Clock::time_point::max();
        while (!stop.stop_requested() && jobs[i].status == Status::Queued) {
            if (pause_until > Clock::now()) {
                changed.wait_until(lock, pause_until);
                continue;
            }
            if (!pressure.under_pressure || Clock::now() >= admit_at) return;
            lock.unlock();
            const bool pressured = UnderPressure();
            lock.lock();
            if (!pressured) {
                // A slow frame may have asked for a pause while the lock was free.
                if (pause_until > Clock::now()) continue;
                return;
            }
            const Clock::time_point now = Clock::now();
            if (admit_at == Clock::time_point::max()) admit_at = now + pressure.max_wait;
            if (stop.stop_requested() || jobs[i].status != Status::Queued) return;
            pressure_pauses.fetch_add(1, std::memory_order_relaxed);
            changed.wait_until(lock, std::min(admit_at, now + pressure.backoff));
        }
    }
    void Run(std::stop_token stop) {
        size_t cursor{};
        bool prioritize = true;
        while (cursor < jobs.size()) {
            std::unique_lock lock(mutex);
            // Alternate with the original order to bound delays for unrelated entries.
            while (cursor < jobs.size() && jobs[cursor].status != Status::Queued) {
                ++cursor;
            }
            if (cursor == jobs.size()) return;
            WaitForAdmission(lock, stop, cursor);
            if (stop.stop_requested()) return;
            if (jobs[cursor].status != Status::Queued) continue;
            size_t i = cursor;
            if (prioritize && preferred && jobs[*preferred].status == Status::Queued) {
                i = *preferred;
                preferred.reset();
            }
            prioritize = i == cursor;
            if (prioritize) ++cursor;
            jobs[i].status = Status::Running;
            lock.unlock();
            NativePipelineBuildQueue::Handle request;
            try {
                request = queue.QueueWork([this, i] { Build(i); }, false);
            } catch (...) {
                lock.lock();
                jobs[i].status = Status::Failed;
                changed.notify_all();
                lock.unlock();
                if (finished) finished();
                continue;
            }
            lock.lock();
            jobs[i].request = std::move(request);
            changed.notify_all();
            changed.wait(lock, [&] { return stop.stop_requested() || jobs[i].status != Status::Running; });
            // Only a still-running request needs a handle for Stop/Cancel.
            // Avoid retaining every completed closure for the rest of the game.
            if (jobs[i].status != Status::Running) {
                jobs[i].request.reset();
            }
        }
    }

    NativePipelineBuildQueue& queue;
    std::function<bool(size_t)> build;
    std::function<void()> finished;
    WarmupPressurePolicy pressure;
    std::vector<Job> jobs;
    std::unique_ptr<size_t[]> completed;
    std::atomic<size_t> ready_count{};
    size_t published_count{};
    std::optional<size_t> preferred;
    std::atomic<size_t> pressure_pauses{};
    std::mutex mutex;
    std::condition_variable changed;
    Clock::time_point last_frame{}, pause_until{};
    std::jthread admission;
};
} // namespace Vulkan
