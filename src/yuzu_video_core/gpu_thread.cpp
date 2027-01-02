// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
#include <chrono>
#include <unistd.h>
#include <vector>
#include "yuzu_video_core/android/performance_hint.h"
#endif

#include "common/asserts.h"
#include "common/scope_exit.h"
#include "module_common/log.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/thread.h"
#include "yuzu_video_core/control/scheduler.h"
#include "yuzu_video_core/dma_pusher.h"
#include "yuzu_video_core/frame_log.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/gpu_thread.h"
#include "yuzu_video_core/lock_order.h"
#include "yuzu_video_core/renderer_base.h"
#include "yuzu_video_core/textures/unswizzle_workers.h"
#include "video_settings.h"

namespace VideoCommon::GPUThread {

namespace {
constexpr size_t MaxWriteRanges = 1024;

void RaiseGpuThreadPriority() {
    if (!Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical)) {
        LOG_WARNING(HW_GPU, "The system refused a higher priority for the GPU thread: other "
                            "programs using the CPU can cause stutter");
    }
}

#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
class GpuAdpfTracker final {
public:
    class ScopedWork final {
    public:
        explicit ScopedWork(GpuAdpfTracker& tracker_) : tracker{tracker_} {
            tracker.performance_hint.BeginWork();
        }
        ~ScopedWork() {
            tracker.performance_hint.EndWork();
        }
        ScopedWork(const ScopedWork&) = delete;
        ScopedWork& operator=(const ScopedWork&) = delete;

    private:
        GpuAdpfTracker& tracker;
    };

    GpuAdpfTracker(Tegra::GPU& gpu_, SynchState& state_) : gpu{gpu_}, state{state_} {
        state.adpf_active.store(performance_hint.IsAvailable(), std::memory_order_relaxed);
        gpu.SetFrameCompleteHook(
            [this](std::chrono::nanoseconds budget) { FrameComplete(budget); });
    }

    ~GpuAdpfTracker() {
        gpu.SetFrameCompleteHook({});
        state.adpf_active.store(false, std::memory_order_relaxed);
    }

    // Outside execution_mutex and after waking waiters: the hint call is a Binder IPC
    void ReportCompletedFrames() {
        for (const CompletedFrame& frame : completed_frames) {
            Report(frame);
        }
        completed_frames.clear();
    }

private:
    struct CompletedFrame {
        std::chrono::nanoseconds budget;
        std::chrono::nanoseconds draw_work;
        std::chrono::nanoseconds decode_work;
    };

    // A composite can run in the middle of a batch, so the frame's work ends here
    void FrameComplete(std::chrono::nanoseconds budget) {
        performance_hint.EndWork();
        completed_frames.push_back(
            {budget, performance_hint.TakeWorkDuration(),
             std::chrono::nanoseconds{state.decode_work_ns.exchange(0, std::memory_order_relaxed)}});
        performance_hint.BeginWork();
    }

    void Report(const CompletedFrame& frame) {
        if (frame.budget <= std::chrono::nanoseconds{}) {
            performance_hint.ReportFrameDuration({}, {});
            state.adpf_active.store(performance_hint.IsAvailable(), std::memory_order_relaxed);
            return;
        }
        if (decode_tid == 0) {
            decode_tid = state.decode_tid.load(std::memory_order_acquire);
            if (decode_tid > 0) {
                performance_hint.AddThread(decode_tid);
            }
        }
        std::chrono::nanoseconds actual = frame.draw_work;
        if (decode_tid > 0 && performance_hint.HasThread(decode_tid)) {
            actual = std::max(frame.draw_work, frame.decode_work);
        }
        if (actual <= std::chrono::nanoseconds{} ||
            (actual > std::chrono::milliseconds{250} && actual > frame.budget * 4)) {
            performance_hint.ReportFrameDuration({}, frame.budget);
        } else {
            performance_hint.ReportFrameDuration(actual, frame.budget);
        }
        state.adpf_active.store(performance_hint.IsAvailable(), std::memory_order_relaxed);
    }

    Tegra::GPU& gpu;
    SynchState& state;
    Common::Android::PerformanceHintSession performance_hint;
    std::vector<CompletedFrame> completed_frames;
    int32_t decode_tid{};
};

class DecodeWorkTimer final {
public:
    explicit DecodeWorkTimer(SynchState& state_)
        : state{state_}, active{state.adpf_active.load(std::memory_order_relaxed)} {
        if (active) {
            start = std::chrono::steady_clock::now();
            Common::Android::PerformanceHintWait::Take();
        }
    }
    ~DecodeWorkTimer() {
        if (!active) {
            return;
        }
        const std::chrono::nanoseconds elapsed =
            std::chrono::steady_clock::now() - start - Common::Android::PerformanceHintWait::Take();
        if (elapsed > std::chrono::nanoseconds{}) {
            state.decode_work_ns.fetch_add(elapsed.count(), std::memory_order_relaxed);
        }
    }
    DecodeWorkTimer(const DecodeWorkTimer&) = delete;
    DecodeWorkTimer& operator=(const DecodeWorkTimer&) = delete;

private:
    SynchState& state;
    const bool active;
    std::chrono::steady_clock::time_point start;
};
#endif
} // namespace

void BackQueue::Push(Work&& work, Writes writes) {
    if (!threaded) {
        work();
        return;
    }
    bool wake;
    {
        std::scoped_lock lock{mutex};
        items.push_back(std::move(work));
        ++pushed;
        if (writes == Writes::Anywhere) {
            anywhere_until_push = pushed;
        }
        pushed_spin.store(pushed, std::memory_order_release);
        // Wake the GPU thread only when it sleeps
        wake = back_waiting;
    }
    if (wake) {
        cv.notify_one();
    }
}

void BackQueue::WaitIdle() {
    if (!threaded) {
        return;
    }
    Common::LockOrder::Wait(this, Common::LockOrder::GpuExecution);
    // Only the decode thread pushes, and the other callers hold the decode mutex
    const uint64_t target = pushed_spin.load(std::memory_order_relaxed);
    auto idle = [this, target] { return done_spin.load(std::memory_order_acquire) >= target; };
    if (!idle()) {
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
        const Common::Android::PerformanceHintWait hint_wait;
#endif
        std::unique_lock lock{mutex};
        idle_cv.wait(lock, [this] { return done == pushed || stopping; });
    }
    ClearWrites();
}

void BackQueue::AddWrites(const WriteRanges& ranges) {
    if (!threaded) {
        return;
    }
    // The ranges belong to the next push, which callers make right after adding them
    const uint64_t push = pushed_spin.load(std::memory_order_relaxed) + 1;
    for (const auto& [begin, end] : ranges) {
        // Keep queued_writes disjoint and sorted by begin, so MayWrite is O(log K) without sorting.
        const std::vector<QueuedWrite>::iterator first = std::lower_bound(
            queued_writes.begin(), queued_writes.end(), begin,
            [](const QueuedWrite& w, DAddr addr) { return w.end < addr; });
        if (first != queued_writes.end() && first->begin <= begin && end <= first->end) {
            first->push = push;
        } else {
            DAddr merged_begin = begin;
            DAddr merged_end = end;
            std::vector<QueuedWrite>::iterator last = first;
            while (last != queued_writes.end() && last->begin <= merged_end) {
                merged_begin = std::min(merged_begin, last->begin);
                merged_end = std::max(merged_end, last->end);
                ++last;
            }
            if (first == last) {
                queued_writes.insert(first, {merged_begin, merged_end, push});
            } else {
                first->begin = merged_begin;
                first->end = merged_end;
                first->push = push;
                if (first + 1 != last) {
                    queued_writes.erase(first + 1, last);
                }
            }
        }
        writes_begin = std::min(writes_begin, begin);
        writes_end = std::max(writes_end, end);
        min_write_push = std::min(min_write_push, push);
        last_write_push = push;
    }
    if (queued_writes.size() <= MaxWriteRanges) {
        return;
    }
    DropFinishedWrites(run_spin.load(std::memory_order_acquire));
    if (queued_writes.size() > MaxWriteRanges * 3 / 4) {
        ClearWrites();
        anywhere_until_push = push;
    }
}

bool BackQueue::MayWrite(DAddr begin, DAddr end) {
    const uint64_t finished = run_spin.load(std::memory_order_acquire);
    if (finished < anywhere_until_push) {
        return true;
    }
    DropFinishedWrites(finished);
    if (queued_writes.empty() || end <= writes_begin || writes_end <= begin) {
        return false;
    }
    const std::vector<QueuedWrite>::const_iterator it = std::lower_bound(
        queued_writes.begin(), queued_writes.end(), begin,
        [](const QueuedWrite& w, DAddr addr) { return w.end <= addr; });
    return it != queued_writes.end() && it->begin < end;
}

bool BackQueue::MayWriteAny() {
    const uint64_t finished = run_spin.load(std::memory_order_acquire);
    if (finished < anywhere_until_push) {
        return true;
    }
    DropFinishedWrites(finished);
    return !queued_writes.empty();
}

void BackQueue::DropFinishedWrites(uint64_t finished) {
    if (queued_writes.empty() || finished < min_write_push) {
        return;
    }
    if (finished >= last_write_push) {
        const uint64_t anywhere = anywhere_until_push;
        ClearWrites();
        anywhere_until_push = anywhere;
        return;
    }
    size_t out = 0;
    uint64_t new_min = ~uint64_t{0};
    for (size_t i = 0; i < queued_writes.size(); ++i) {
        if (queued_writes[i].push > finished) {
            new_min = std::min(new_min, queued_writes[i].push);
            queued_writes[out++] = queued_writes[i];
        }
    }
    queued_writes.resize(out);
    if (out == 0) {
        min_write_push = ~uint64_t{0};
        last_write_push = 0;
        writes_begin = ~DAddr{};
        writes_end = 0;
        return;
    }
    min_write_push = new_min;
    writes_begin = queued_writes.front().begin;
    writes_end = queued_writes.back().end;
}

void BackQueue::ClearWrites() {
    queued_writes.clear();
    min_write_push = ~uint64_t{0};
    last_write_push = 0;
    writes_begin = ~DAddr{};
    writes_end = 0;
    anywhere_until_push = 0;
}

bool BackQueue::PopWait(std::deque<Work>& out, std::stop_token stop_token,
                        const std::atomic<bool>& wake, const std::atomic<bool>& service) {
    std::unique_lock lock{mutex};
    const auto woken = [&wake, &service] {
        return wake.load(std::memory_order_acquire) || service.load(std::memory_order_acquire);
    };
    if (items.empty() && !stopping && !woken()) {
        back_waiting = true;
        cv.wait(lock, stop_token, [this, &woken] { return !items.empty() || stopping || woken(); });
        back_waiting = false;
    }
    if (items.empty()) {
        return false;
    }
    // Take everything queued, so the GPU thread runs it under one execution lock
    std::swap(out, items);
    return true;
}

void BackQueue::MarkRun() {
    run_spin.store(run_spin.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

void BackQueue::FinishMany(uint64_t count) {
    bool idle;
    {
        std::scoped_lock lock{mutex};
        done += count;
        done_spin.store(done, std::memory_order_release);
        run_spin.store(done, std::memory_order_release);
        idle = done == pushed;
    }
    if (idle) {
        idle_cv.notify_all();
    }
}

void BackQueue::Notify() {
    {
        std::scoped_lock lock{mutex};
    }
    cv.notify_one();
}

void BackQueue::Stop() {
    {
        std::scoped_lock lock{mutex};
        stopping = true;
    }
    cv.notify_all();
    idle_cv.notify_all();
}

static void SignalFence(SynchState& state, uint64_t fence, bool block) {
    state.signaled_fence.store(fence);
    if (block) {
        // We have to lock the write_lock to ensure that the condition_variable wait not get a
        // race between the check and the lock itself.
        std::scoped_lock lk{state.write_lock};
        state.cv.notify_all();
    }
}

/// Decode thread: queued work still uses the current mappings
static void ApplyMappings(SynchState& state, const ApplyMappingsCommand& command) {
    if (state.mapping_changes.HasQueued(command.submission)) {
        state.back.RunExclusive(
            [&] { state.mapping_changes.ApplyQueued(command.submission); });
    }
}

static void ServiceWaits(SynchState& state, VideoCore::RasterizerInterface* rasterizer) {
    // Cleared first: a request made after this wakes the thread again
    state.service_ready.store(false, std::memory_order_relaxed);
    rasterizer->ServiceInPlaceWaits();
}

/// GPU thread with a decode thread: runs the queued work
static void RunDrawThread(std::stop_token stop_token, Tegra::GPU& gpu,
                          VideoCore::RendererBase& renderer, SynchState& state) {
    Common::SetCurrentThreadName("GPU");
    RaiseGpuThreadPriority();
    gpu.RegisterHostThread();
    VideoCore::gpu_thread_role = VideoCore::GpuThreadRole::Draw;
    Tegra::Texture::UnswizzleWorkers unswizzle_workers;

    VideoCore::RasterizerInterface* const rasterizer = renderer.ReadRasterizer();
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
    GpuAdpfTracker adpf{gpu, state};
#endif
    std::deque<BackQueue::Work> batch;
    while (!stop_token.stop_requested()) {
        {
            std::scoped_lock execution_lock{state.execution_mutex};
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
            const GpuAdpfTracker::ScopedWork tracked_work{adpf};
#endif
            ServiceWaits(state, rasterizer);
            gpu.ProcessPendingComposite();
        }
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
        adpf.ReportCompletedFrames();
#endif
        const auto wait_for_work = [&] {
            const VideoCommon::FrameLog::Part frame_part{VideoCommon::FrameTime::Game};
            return state.back.PopWait(batch, stop_token, state.composite_ready, state.service_ready);
        };
        if (!wait_for_work()) {
            continue;
        }
        const uint64_t count = batch.size();
        {
            std::scoped_lock execution_lock{state.execution_mutex};
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
            const GpuAdpfTracker::ScopedWork tracked_work{adpf};
#endif
            for (BackQueue::Work& work : batch) {
                // On exit the guest memory is unmapped before the GPU stops
                if (stop_token.stop_requested()) {
                    break;
                }
                work();
                rasterizer->ReleaseDrawLocks();
                state.back.MarkRun();
                rasterizer->ServiceInPlaceWaits();
            }
            batch.clear();
            gpu.ProcessPendingComposite();
        }
        state.back.FinishMany(count);
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
        adpf.ReportCompletedFrames();
#endif
    }
}

/// Decode thread: runs DmaPusher and the decode side of the engines
static void RunDecodeThread(std::stop_token stop_token, Tegra::GPU& gpu,
                            VideoCore::RasterizerInterface* rasterizer,
                            Tegra::Control::Scheduler& scheduler, SynchState& state) {
    Common::SetCurrentThreadName("GPUDecode");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
    gpu.RegisterHostThread();
    VideoCore::gpu_thread_role = VideoCore::GpuThreadRole::Decode;
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
    state.decode_tid.store(static_cast<int32_t>(gettid()), std::memory_order_release);
#endif

    CommandDataContainer next;
    while (!stop_token.stop_requested()) {
        if (!state.queue.PopWait(next, stop_token, [] { return false; })) {
            continue;
        }
        if (stop_token.stop_requested()) {
            break;
        }
        std::scoped_lock decode_lock{state.decode_mutex};
        const VideoCommon::FrameLog::DecodeWork decode_work;
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
        DecodeWorkTimer work_timer{state};
#endif
        if (SubmitListCommand* submit_list = std::get_if<SubmitListCommand>(&next.data)) {
            scheduler.Push(submit_list->channel, std::move(submit_list->entries));
        } else if (std::holds_alternative<GPUTickCommand>(next.data)) {
            state.back.Push([&gpu] { gpu.TickWork(); });
        } else if (const FlushRegionCommand* flush = std::get_if<FlushRegionCommand>(&next.data)) {
            state.back.Push([rasterizer, addr = flush->addr, size = flush->size] {
                rasterizer->FlushRegion(addr, size);
            });
        } else if (const InvalidateRegionCommand* invalidate =
                       std::get_if<InvalidateRegionCommand>(&next.data)) {
            state.back.Push([rasterizer, addr = invalidate->addr, size = invalidate->size] {
                rasterizer->OnCacheInvalidation(addr, size);
            });
        } else if (const ApplyMappingsCommand* mappings = std::get_if<ApplyMappingsCommand>(&next.data)) {
            ApplyMappings(state, *mappings);
        } else {
            ASSERT(false);
        }
        state.back.Push(
            [&state, fence = next.fence, block = next.block] { SignalFence(state, fence, block); },
            BackQueue::Writes::Nothing);
    }
}

/// Runs the GPU thread
static void RunThread(std::stop_token stop_token, Tegra::GPU & gpu, VideoCore::RendererBase & renderer, Tegra::Control::Scheduler & scheduler, SynchState & state)
{
    Common::SetCurrentThreadName("GPU");
    RaiseGpuThreadPriority();
    gpu.RegisterHostThread();
    VideoCore::gpu_thread_role = VideoCore::GpuThreadRole::Draw;
    Tegra::Texture::UnswizzleWorkers unswizzle_workers;

    VideoCore::RasterizerInterface* const rasterizer = renderer.ReadRasterizer();
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
    GpuAdpfTracker adpf{gpu, state};
#endif

    CommandDataContainer next;

    while (!stop_token.stop_requested())
    {
        {
            std::scoped_lock execution_lock{state.execution_mutex};
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
            const GpuAdpfTracker::ScopedWork tracked_work{adpf};
#endif
            ServiceWaits(state, rasterizer);
            gpu.ProcessPendingComposite();
        }
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
        adpf.ReportCompletedFrames();
#endif
        const auto wait_for_command = [&] {
            const VideoCommon::FrameLog::Part frame_part{VideoCommon::FrameTime::Game};
            return state.queue.PopWait(next, stop_token, [&] {
                return state.composite_ready.load(std::memory_order_acquire) ||
                       state.service_ready.load(std::memory_order_acquire);
            });
        };
        const bool has_command = wait_for_command();
        if (!has_command && !stop_token.stop_requested()) {
            {
                std::scoped_lock execution_lock{state.execution_mutex};
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
                const GpuAdpfTracker::ScopedWork tracked_work{adpf};
#endif
                gpu.ProcessPendingComposite();
            }
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
            adpf.ReportCompletedFrames();
#endif
            continue;
        }
        if (stop_token.stop_requested())
        {
            break;
        }
        {
            std::scoped_lock execution_lock{state.execution_mutex};
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
            const GpuAdpfTracker::ScopedWork tracked_work{adpf};
#endif
            if (SubmitListCommand * submit_list = std::get_if<SubmitListCommand>(&next.data))
            {
                scheduler.Push(submit_list->channel, std::move(submit_list->entries));
            }
            else if (std::holds_alternative<GPUTickCommand>(next.data))
            {
                gpu.TickWork();
            }
            else if (const FlushRegionCommand * flush = std::get_if<FlushRegionCommand>(&next.data))
            {
                rasterizer->FlushRegion(flush->addr, flush->size);
            }
            else if (const InvalidateRegionCommand * invalidate = std::get_if<InvalidateRegionCommand>(&next.data))
            {
                rasterizer->OnCacheInvalidation(invalidate->addr, invalidate->size);
            }
            else if (const ApplyMappingsCommand * mappings = std::get_if<ApplyMappingsCommand>(&next.data))
            {
                ApplyMappings(state, *mappings);
            }
            else
            {
                ASSERT(false);
            }
            rasterizer->ReleaseDrawLocks();
            gpu.ProcessPendingComposite();
        }
        state.signaled_fence.store(next.fence);
        if (next.block)
        {
            // We have to lock the write_lock to ensure that the condition_variable wait not get a
            // race between the check and the lock itself.
            std::scoped_lock lk{state.write_lock};
            state.cv.notify_all();
        }
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
        adpf.ReportCompletedFrames();
#endif
    }
}

ThreadManager::ThreadManager(Tegra::GPU & gpu_, bool is_async_) :
    gpu{gpu_},
    is_async{is_async_}
{
}

ThreadManager::~ThreadManager() = default;

void ThreadManager::StartThread(VideoCore::RendererBase & renderer, Tegra::Control::Scheduler & scheduler)
{
    {
        std::scoped_lock lk{state->write_lock};
        state->stopping = false;
    }
    state->queue.ResetClosed();
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
    state->decode_tid.store(0, std::memory_order_relaxed);
    state->decode_work_ns.store(0, std::memory_order_relaxed);
    state->adpf_active.store(false, std::memory_order_relaxed);
#endif
    rasterizer = renderer.ReadRasterizer();
    {
        std::scoped_lock lock{loading_mutex};
        loading_listener = &renderer;
    }
    if (is_async && Settings::IsGpuThreadSplit())
    {
        state->back.threaded = true;
        thread = Common::StackThread(Common::CompilerStackSize, [&gpu = gpu, &renderer, &state = *state](std::stop_token token) {
            RunDrawThread(token, gpu, renderer, state);
        });
        decode_thread = std::jthread(RunDecodeThread, std::ref(gpu), rasterizer, std::ref(scheduler), std::ref(*state));
        return;
    }
    thread = Common::StackThread(Common::CompilerStackSize, [&gpu = gpu, &renderer, &scheduler, &state = *state](std::stop_token token) {
        RunThread(token, gpu, renderer, scheduler, state);
    });
}

Tegra::ExecutionLock ThreadManager::LockExecution()
{
    Tegra::ExecutionLock lock;
    lock.decode = std::unique_lock{state->decode_mutex};
    // Queued work still uses the current mappings
    state->back.WaitIdle();
    lock.execution = std::unique_lock{state->execution_mutex};
    return lock;
}

void ThreadManager::ChangeMapping(const Tegra::MappingChange& change)
{
    const auto detect_loading = [this, &change] {
        if (change.type != Tegra::MappingChange::Type::Map)
        {
            return;
        }
        std::scoped_lock lock{loading_mutex};
        if (loading_listener != nullptr &&
            loading_detector.OnMap(change.size, LoadingDetector::Clock::now()))
        {
            loading_listener->OnGameLoading();
        }
    };
    if (is_async && rasterizer != nullptr)
    {
        switch (state->mapping_changes.TryQueue(change))
        {
        case Tegra::MappingChanges::Result::Done:
            // The same memory again: the game loads nothing
            return;
        case Tegra::MappingChanges::Result::Queued:
            PushCommand(ApplyMappingsCommand{state->mapping_changes.Submission()});
            detect_loading();
            return;
        case Tegra::MappingChanges::Result::MustApplyNow:
            break;
        }
    }
    detect_loading();
    const Tegra::ExecutionLock lock = LockExecution();
    state->mapping_changes.ApplyNow(change);
}

void ThreadManager::StopThread()
{
    {
        std::scoped_lock lock{loading_mutex};
        loading_listener = nullptr;
    }
    if (rasterizer != nullptr)
    {
        rasterizer->StopInPlaceWaits();
    }
    // Wake any producer blocked on a full command queue before acquiring write_lock
    // or stopping the consumer thread.
    state->queue.Close();
    {
        std::scoped_lock lk{state->write_lock};
        state->stopping = true;
    }
    state->cv.notify_all();
    if (decode_thread.joinable())
    {
        // The GPU thread keeps running the queued work the decode thread may be waiting on
        decode_thread.request_stop();
        decode_thread.join();
        thread.request_stop();
        state->back.Stop();
    }
    if (thread.joinable())
    {
        thread.request_stop();
        thread.join();
    }
}

void ThreadManager::SubmitList(int32_t channel, Tegra::CommandList && entries)
{
    state->mapping_changes.NextSubmission();
    PushCommand(SubmitListCommand(channel, std::move(entries)));
}

void ThreadManager::FlushRegion(DAddr addr, uint64_t size)
{
    if (!is_async)
    {
        // Always flush with synchronous GPU mode
        PushCommand(FlushRegionCommand(addr, size));
        return;
    }
    if (!videoSettings.wait_for_async_flush)
    {
        return;
    }
    uint64_t fence = gpu.RequestFlush(addr, size);
    TickGPU();
    gpu.WaitForSyncOperation(fence);
}

void ThreadManager::TickGPU()
{
    PushCommand(GPUTickCommand());
}

bool ThreadManager::IsIdle() const
{
    std::scoped_lock lk{state->write_lock};
    return state->signaled_fence.load(std::memory_order_acquire) == state->last_fence;
}

void ThreadManager::InvalidateRegion(DAddr addr, uint64_t size)
{
    rasterizer->OnCacheInvalidation(addr, size);
}

void ThreadManager::FlushAndInvalidateRegion(DAddr addr, uint64_t size)
{
    // Skip flush on asynch mode, as FlushAndInvalidateRegion is not used for anything too important
    rasterizer->OnCacheInvalidation(addr, size);
}

uint64_t ThreadManager::PushCommand(CommandData && command_data, bool block)
{
    if (!is_async && !std::holds_alternative<GPUTickCommand>(command_data))
    {
        // In synchronous GPU mode, block the caller until the command has executed.
        // GPUTickCommand only wakes the GPU thread to service sync requests; callers that need
        // completion wait on their sync fence (or pass block = true explicitly), avoiding a
        // deadlock when a CPU fault fires while the GPU thread polls a semaphore acquire.
        block = true;
    }

    std::unique_lock lk(state->write_lock);
    if (state->stopping)
    {
        return state->last_fence;
    }
    const uint64_t fence{++state->last_fence};
    if (!state->queue.EmplaceWait(std::move(command_data), fence, block))
    {
        return fence;
    }

    if (block)
    {
        state->cv.wait(lk, [this, fence] {
            return state->stopping || fence <= state->signaled_fence.load(std::memory_order_acquire);
        });
    }

    return fence;
}

} // namespace VideoCommon::GPUThread
