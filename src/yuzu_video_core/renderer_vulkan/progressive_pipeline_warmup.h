// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "yuzu_video_core/renderer_vulkan/native_pipeline_build_queue.h"

namespace Vulkan {

// True when speculative builds should leave the video memory to the game. The budget is the one the texture and
// buffer caches work with: from their critical level (a fifth of it, of 4 GiB at most, left free) they evict what is
// still in use. This stops a little before. A fixed share would be past that level on a 4 GiB budget, and would leave
// several GiB unused on a large one.
[[nodiscard]] constexpr bool SpeculativeBuildsUnderPressure(std::uint64_t usage, std::uint64_t budget) noexcept {
    constexpr std::uint64_t MiB = 1024 * 1024;
    if (budget == 0) return false; // Unknown.
    const std::uint64_t critical_vacancy = std::min<std::uint64_t>(budget, 4096 * MiB) / 5;
    const std::uint64_t margin = std::min<std::uint64_t>(budget / 16, 256 * MiB);
    return usage >= budget - critical_vacancy - margin;
}

// Holds admission back while under_pressure answers true. It is asked on the admission thread, without the lock.
// Nothing queued or built is discarded, and Demand never waits for it.
struct WarmupPressurePolicy {
    std::function<bool()> under_pressure;
    std::chrono::milliseconds backoff{250};
    // A game can fill its memory budget for a whole session, and a pipeline takes little of it. So one job
    // still goes in after this long: the warmup slows down, but always ends.
    std::chrono::milliseconds max_wait{2000};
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
          pressure(std::move(pressure_)), jobs(count) {
        completed.reserve(count); // Completion cannot allocate on a compiler worker.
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

    template<class Publish>
    void PublishReady(Publish publish) {
        if (!has_ready.load(std::memory_order_acquire)) return;
        std::scoped_lock lock(mutex);
        for (const size_t index : completed) {
            if (jobs[index].status != Status::Ready) continue;
            publish(index);
            jobs[index].status = Status::Published;
        }
        completed.clear();
        has_ready.store(false, std::memory_order_release);
    }

    DemandResult Demand(size_t index, bool allow_skip) {
        std::unique_lock lock(mutex);
        Job& job = jobs.at(index);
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
        return job.status == Status::Ready || job.status == Status::Published
                   ? DemandResult::Complete : DemandResult::Runtime;
    }

private:
    enum class Status { Queued, Running, Ready, Failed, Cancelled, Published };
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
                completed.push_back(index);
                has_ready.store(true, std::memory_order_release);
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
        for (size_t i = 0; i < jobs.size(); ++i) {
            std::unique_lock lock(mutex);
            WaitForAdmission(lock, stop, i);
            if (stop.stop_requested()) return;
            if (jobs[i].status != Status::Queued) continue;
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
        }
    }

    NativePipelineBuildQueue& queue;
    std::function<bool(size_t)> build;
    std::function<void()> finished;
    WarmupPressurePolicy pressure;
    std::vector<Job> jobs;
    std::vector<size_t> completed;
    std::atomic<bool> has_ready{};
    std::atomic<size_t> pressure_pauses{};
    std::mutex mutex;
    std::condition_variable changed;
    Clock::time_point last_frame{}, pause_until{};
    std::jthread admission;
};
} // namespace Vulkan
