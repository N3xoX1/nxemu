// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <optional>
#include <array>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <thread>
#include <list>
#include <memory>
#include <set>
#include <utility>

#include "frontend/emu_window.h"
#include "module_common/log.h"
#include "common/polyfill_thread.h"
#include "common/asserts.h"
#include "common/state_archive.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/cdma_pusher.h"
#include "yuzu_video_core/composite_request.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/control/scheduler.h"
#include "yuzu_video_core/dma_pusher.h"
#include "yuzu_video_core/engines/fermi_2d.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/kepler_memory.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/maxwell_dma.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/gpu_thread.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/host1x/syncpoint_manager.h"
#include "yuzu_video_core/lock_order.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/renderer_base.h"
#include "yuzu_video_core/shader_notify.h"
#include "yuzu_video_core/texture_cache/cpu_read_textures.h"
#include "video_settings.h"

namespace Tegra
{
class AsyncCdma
{
public:
    AsyncCdma(Host1x::Host1x & host, std::function<void()> register_thread) :
        pusher{host, cancellation.get_token()},
        thread{[this, register_thread = std::move(register_thread)] {
            const std::stop_token stop = cancellation.get_token();
            register_thread();
            for (;;)
            {
                Work entries;
                {
                    std::unique_lock lock{mutex};
                    Common::CondvarWait(cv, lock, stop, [&] { return !queue.empty(); });
                    if (stop.stop_requested()) return;
                    entries = std::move(queue.front());
                    queue.pop_front();
                    working = true;
                }
                pusher.ProcessEntries(std::move(entries.commands));
                std::scoped_lock lock{mutex};
                working = false;
            }
        }}
    {
    }
    ~AsyncCdma()
    {
        Join();
    }
    void Join()
    {
        Stop();
        std::scoped_lock join_lock{join_mutex};
        if (thread.joinable()) thread.join();
        std::deque<Work> discarded;
        {
            std::scoped_lock lock{mutex};
            discarded.swap(queue);
        }
    }
    void Stop()
    {
        cancellation.request_stop();
        cv.notify_all();
    }
    void ProcessEntries(ChCommandHeaderList && entries, std::shared_ptr<void> resources)
    {
        std::scoped_lock lock{mutex};
        if (cancellation.stop_requested()) return;
        queue.push_back({std::move(entries), std::move(resources)});
        cv.notify_one();
    }
    bool IsIdle()
    {
        std::scoped_lock lock{mutex};
        return queue.empty() && !working;
    }
    /// The worker has to be idle.
    void Serialize(Common::StateArchive & ar)
    {
        std::scoped_lock lock{mutex};
        pusher.Serialize(ar);
    }

private:
    std::mutex join_mutex;
    std::stop_source cancellation;
    std::mutex mutex;
    std::condition_variable_any cv;
    struct Work
    {
        ChCommandHeaderList commands;
        std::shared_ptr<void> resources;
    };
    std::deque<Work> queue;
    bool working = false;
    CDmaPusher pusher;
    std::jthread thread;
};
struct GPU::Impl :
    public ICacheInvalidator
{
    explicit Impl(ISystemModules & modules, GPU & gpu_, Tegra::Host1x::Host1x & host1x_, bool is_async_, bool use_nvdec_, std::shared_ptr<VideoCommon::CpuReadTextures> cpu_read_textures_) :
        m_modules(modules),
        gpu{gpu_},
        host1x{host1x_}, use_nvdec{use_nvdec_},
        shader_notify{std::make_unique<VideoCore::ShaderNotify>()},
        cpu_read_textures{std::move(cpu_read_textures_)},
        is_async{is_async_},
        scheduler{std::make_unique<Control::Scheduler>(gpu)}, gpu_thread{gpu_, is_async_}
    {
    }

    // Stops every thread that calls back through GPU. Safe to call both during
    // EmulationStopping(true) (before OS teardown joins guest threads) and from ~GPU().
    void Shutdown()
    {
        std::scoped_lock shutdown_lock{shutdown_mutex};
        NotifyShutdown();
        std::map<uint32_t, std::shared_ptr<AsyncCdma>> pushers;
        {
            std::scoped_lock lock{cdma_mutex};
            pushers.swap(cdma_pushers);
        }
        pushers.clear();
        composite_requests.Cancel();
        gpu_thread.StopThread();
        {
            // The GPU thread has stopped, so no queued sync request will run anymore.
            // Drop them (they may reference waiters' stack frames) and release waiters.
            std::scoped_lock lck{sync_request_mutex};
            sync_requests.clear();
            sync_requests_dropped = true;
        }
        sync_request_cv.notify_all();
    }

    std::shared_ptr<Control::ChannelState> CreateChannel(int32_t channel_id)
    {
        std::shared_ptr<Tegra::Control::ChannelState> channel_state = std::make_shared<Tegra::Control::ChannelState>(channel_id);
        scheduler->DeclareChannel(channel_state);
        return channel_state;
    }

    void BindChannel(Control::ChannelState & channel)
    {
        if (current_channel == &channel)
        {
            return;
        }
        current_channel = &channel;

        rasterizer->BindChannel(*current_channel);
    }

    std::shared_ptr<Control::ChannelState> AllocateChannel()
    {
        return CreateChannel(new_channel_id++);
    }

    void InitChannel(Control::ChannelState & to_init, uint64_t program_id)
    {
        // Fixed by the first channel: a setting change between decode and execute would signal a fence twice or
        // never, and an acquire across channels in different modes would skip its barrier
        if (!signal_fences_at_decode)
        {
            signal_fences_at_decode = !videoSettings.fences_wait_for_gpu_thread && gpu.BackQueue().IsThreaded();
        }
        to_init.Init(gpu, program_id, *signal_fences_at_decode);
        to_init.BindRasterizer(rasterizer);
        rasterizer->InitializeChannel(to_init);
    }

    void InitAddressSpace(Tegra::MemoryManager & memory_manager)
    {
        memory_manager.BindRasterizer(rasterizer);
    }

    void ReleaseChannel(Control::ChannelState & to_release)
    {
        UNIMPLEMENTED();
    }

    /// Binds a renderer to the GPU.
    void BindRenderer(std::unique_ptr<VideoCore::RendererBase> renderer_)
    {
        renderer = std::move(renderer_);
        rasterizer = renderer->ReadRasterizer();
        host1x.MemoryManager().BindInterface(rasterizer);
        host1x.GMMU().BindRasterizer(rasterizer);
    }

    /// Flush all current written commands into the host GPU for execution.
    void FlushCommands()
    {
        rasterizer->FlushCommands();
    }

    /// Synchronizes CPU writes with Host GPU memory.
    void InvalidateGPUCache()
    {
        IOperatingSystem & operatingSystem = m_modules.OperatingSystem();
        operatingSystem.GatherGPUDirtyMemory(this);
    }

    /// Signal the ending of command list.
    void OnCommandListEnd()
    {
        rasterizer->ReleaseFences(false);
        rasterizer->OnGuestSynchronization();
    }

    /// Request a host GPU memory flush from the CPU.
    template <typename Func>
    [[nodiscard]] uint64_t RequestSyncOperation(Func && action)
    {
        std::unique_lock lck{sync_request_mutex};
        if (sync_requests_dropped)
        {
            return current_sync_fence.load(std::memory_order_relaxed);
        }
        const uint64_t fence = last_sync_fence.fetch_add(1, std::memory_order_relaxed) + 1;
        sync_requests.emplace_back(std::forward<Func>(action));
        return fence;
    }

    /// Runs the action on the GPU thread after every command pushed so far, and waits for it
    void RunOnGpuThread(std::function<void()> && action)
    {
        // TickWork also runs inside draws. Wait for older command lists before
        // making the callback visible, including work queued on the decode thread.
        if (is_async)
        {
            gpu_thread.WaitForSubmittedCommands();
        }
        const uint64_t fence = RequestSyncOperation(std::move(action));
        gpu_thread.TickGPU();
        WaitForSyncOperation(fence);
    }

    /// Writes every GPU-modified cache of mapped device memory back to guest memory
    void FlushAllToGuest()
    {
        host1x.MemoryManager().ForEachMappedDeviceRange(
            [this](DAddr addr, uint64_t size) { rasterizer->FlushRegion(addr, size); });
    }

    /// Runs what was submitted and signals its fences. False when a command waits for the guest.
    bool WaitIdle(std::chrono::milliseconds timeout)
    {
        const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + timeout;
        const auto is_idle = [this] {
            std::scoped_lock lock{cdma_mutex};
            return gpu_thread.IsIdle() &&
                   std::all_of(cdma_pushers.begin(), cdma_pushers.end(), [](const auto & entry) { return entry.second->IsIdle(); });
        };
        while (!is_idle())
        {
            if (std::chrono::steady_clock::now() > end)
            {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::microseconds{200});
        }
        RunOnGpuThread([this] {
            if (current_channel != nullptr)
            {
                rasterizer->ReleaseFences();
            }
        });
        return true;
    }

    /// The channel of this number, made again without anything of its past
    std::shared_ptr<Control::ChannelState> RemakeChannel(int32_t channel_id)
    {
        std::shared_ptr<Control::ChannelState> channel = scheduler->FindChannel(channel_id);
        if (!channel)
        {
            new_channel_id = std::max(new_channel_id, channel_id + 1);
            return CreateChannel(channel_id);
        }
        if (channel->initialized)
        {
            rasterizer->ReleaseChannel(channel_id);
        }
        if (current_channel == channel.get())
        {
            current_channel = nullptr;
        }
        *channel = Control::ChannelState{channel_id};
        return channel;
    }

    std::vector<std::shared_ptr<Control::ChannelState>> ChannelStates()
    {
        return scheduler->Channels();
    }

    /// Obtains current flush request fence id.
    [[nodiscard]] uint64_t CurrentSyncRequestFence() const
    {
        return current_sync_fence.load(std::memory_order_acquire);
    }

    void WaitForSyncOperation(const uint64_t fence)
    {
        Common::LockOrder::Wait(this, Common::LockOrder::GpuExecution);
        std::unique_lock lck{sync_request_mutex};
        sync_request_cv.wait(lck, [this, fence] {
            return CurrentSyncRequestFence() >= fence || sync_requests_dropped;
        });
    }

    bool HasTickWork() const
    {
        return last_sync_fence.load(std::memory_order_acquire) !=
               current_sync_fence.load(std::memory_order_relaxed);
    }

    /// Tick pending requests within the GPU.
    void TickWork()
    {
        if (!HasTickWork())
        {
            return;
        }

        std::unique_lock lck{sync_request_mutex};
        while (!sync_requests.empty())
        {
            std::function<void()> request = std::move(sync_requests.front());
            sync_requests.pop_front();
            lck.unlock();
            request();
            // Consume ready frames before later sync operations, including applet capture.
            ProcessPendingComposite();
            current_sync_fence.fetch_add(1, std::memory_order_release);
            lck.lock();
            sync_request_cv.notify_all();
        }
    }

    /// Returns a reference to the Maxwell3D GPU engine.
    [[nodiscard]] Engines::Maxwell3D & Maxwell3D()
    {
        ASSERT(current_channel);
        return *current_channel->maxwell_3d;
    }

    /// Returns a const reference to the Maxwell3D GPU engine.
    [[nodiscard]] const Engines::Maxwell3D & Maxwell3D() const
    {
        ASSERT(current_channel);
        return *current_channel->maxwell_3d;
    }

    /// Returns a reference to the KeplerCompute GPU engine.
    [[nodiscard]] Engines::KeplerCompute & KeplerCompute()
    {
        ASSERT(current_channel);
        return *current_channel->kepler_compute;
    }

    /// Returns a reference to the KeplerCompute GPU engine.
    [[nodiscard]] const Engines::KeplerCompute & KeplerCompute() const
    {
        ASSERT(current_channel);
        return *current_channel->kepler_compute;
    }

    /// Returns a reference to the GPU DMA pusher.
    [[nodiscard]] Tegra::DmaPusher & DmaPusher()
    {
        ASSERT(current_channel);
        return *current_channel->dma_pusher;
    }

    /// Returns a const reference to the GPU DMA pusher.
    [[nodiscard]] const Tegra::DmaPusher & DmaPusher() const
    {
        ASSERT(current_channel);
        return *current_channel->dma_pusher;
    }

    /// Returns a reference to the underlying renderer.
    [[nodiscard]] VideoCore::RendererBase & Renderer()
    {
        return *renderer;
    }

    /// Returns a const reference to the underlying renderer.
    [[nodiscard]] const VideoCore::RendererBase & Renderer() const
    {
        return *renderer;
    }

    /// Returns a reference to the shader notifier.
    [[nodiscard]] VideoCore::ShaderNotify & ShaderNotify()
    {
        return *shader_notify;
    }

    /// Returns a const reference to the shader notifier.
    [[nodiscard]] const VideoCore::ShaderNotify & ShaderNotify() const
    {
        return *shader_notify;
    }

    [[nodiscard]] uint64_t GetTicks() const
    {
        uint64_t gpu_tick = m_modules.OperatingSystem().GetGPUTicks();

        if (videoSettings.use_fast_gpu_time)
        {
            gpu_tick /= 256;
        }

        return gpu_tick;
    }

    [[nodiscard]] bool IsAsync() const
    {
        return is_async;
    }

    [[nodiscard]] bool UseNvdec() const
    {
        return use_nvdec;
    }

    void RendererFrameEndNotify()
    {
        m_modules.OperatingSystem().GameFrameEnd();
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
        frame_notified = true;
#endif
    }

    void Start()
    {
        gpu_thread.StartThread(*renderer, *scheduler);
    }

    void NotifyShutdown()
    {
        {
            std::unique_lock lk{sync_mutex};
            shutting_down.store(true, std::memory_order::relaxed);
            sync_cv.notify_all();
        }
        std::vector<std::shared_ptr<AsyncCdma>> workers;
        {
            std::scoped_lock lock{cdma_mutex};
            for (auto & [id, worker] : cdma_pushers)
                workers.push_back(worker);
        }
        for (std::shared_ptr<AsyncCdma> & worker : workers)
            worker->Stop();
        composite_requests.RequestCancel();
    }

    [[nodiscard]] bool IsPoweredOn() const
    {
        return m_modules.OperatingSystem().IsPoweredOn();
    }

    /// Push GPU command entries to be processed
    void PushGPUEntries(int32_t channel, Tegra::CommandList && entries)
    {
        gpu_thread.SubmitList(channel, std::move(entries));
    }

    /// The caller holds cdma_mutex.
    AsyncCdma & VideoDecoder(uint32_t id)
    {
        std::shared_ptr<AsyncCdma> & pusher = cdma_pushers[id];
        if (!pusher)
        {
            pusher = std::make_shared<AsyncCdma>(host1x, [this] { RegisterHostThread(); });
        }
        return *pusher;
    }

    /// Push GPU command buffer entries to be processed
    void PushCommandBuffer(uint32_t id, Tegra::ChCommandHeaderList & entries, std::shared_ptr<void> resources)
    {
        if (!use_nvdec)
        {
            return;
        }

        std::scoped_lock cdma_lock{cdma_mutex};
        if (shutting_down.load(std::memory_order_acquire)) return;
        // Keep submission asynchronous; the queue owns resources until execution retires.
        VideoDecoder(id).ProcessEntries(std::move(entries), std::move(resources));
    }

    /// Where each video decoder is in its commands. A state can come between two parts of an image.
    void SerializeVideoDecoders(Common::StateArchive & ar)
    {
        std::scoped_lock lock{cdma_mutex};
        std::set<uint32_t> ids;
        for (const auto & [id, pusher] : cdma_pushers)
        {
            ids.insert(id);
        }
        ar(ids);
        if (ar.IsLoading())
        {
            cdma_pushers.clear();
        }
        for (const uint32_t id : ids)
        {
            VideoDecoder(id).Serialize(ar);
        }
    }

    /// Frees the CDMAPusher instance to free up resources
    void ClearCdmaInstance(uint32_t id)
    {
        std::shared_ptr<AsyncCdma> worker;
        {
            std::scoped_lock lock{cdma_mutex};
            std::map<uint32_t, std::shared_ptr<AsyncCdma>>::iterator found = cdma_pushers.find(id);
            if (found == cdma_pushers.end()) return;
            worker = std::move(found->second);
            cdma_pushers.erase(found);
        }
        worker->Join();
    }
    /// Notify rasterizer that any caches of the specified region should be flushed to Switch memory
    void FlushRegion(DAddr addr, uint64_t size)
    {
        gpu_thread.FlushRegion(addr, size);
    }

    RasterizerDownloadArea OnCPURead(DAddr addr, uint64_t size, bool release)
    {
        RasterizerDownloadArea raster_area = rasterizer->GetFlushArea(addr, size);
        // An asynchronous copy only has to be waited for when the caller opens the pages
        if (raster_area.preemtive && (!release || rasterizer->ReleasePublishedImages(addr, size)))
        {
            return raster_area;
        }
        raster_area.preemtive = true;
        const uint64_t fence = RequestSyncOperation([this, &raster_area]() {
            rasterizer->FlushRegion(raster_area.startAddress, raster_area.endAddress - raster_area.startAddress);
        });
        gpu_thread.TickGPU();
        WaitForSyncOperation(fence);
        return raster_area;
    }

    void FetchDeferredReadbacks(DAddr addr, uint64_t size)
    {
        const uint64_t fence = RequestSyncOperation([this, addr, size]() {
            // The copy covers more than this access: it must not replace what the guest stored
            // there since the last submission
            m_modules.OperatingSystem().GatherGPUDirtyMemoryForReadback(this);
            rasterizer->FetchDeferredReadbacks(addr, size);
        });
        gpu_thread.TickGPU();
        WaitForSyncOperation(fence);
    }

    // The CPU accessed a host page that holds GPU data. Images the guest reads back must be
    // current before the host page opens, but this download must not make other images
    // readback targets. Once a page was observed, asynchronous publications keep it current
    // like a preemptive read, so only its first access downloads.
    // The lock-free probe is set on the GPU thread before any later fence signals, so it
    // reports every write the guest can have synchronized with. The cache state is only
    // current in GPU thread order: inspect it there, or here once the GPU thread has
    // executed every submitted command.
    bool SynchronizeSharedPage(DAddr addr, uint64_t size)
    {
        // Keeping the host page closed is always safe: a later access to this guest memory
        // itself still downloads it.
        if (rasterizer->AwaitsProtectedDownload(addr, size))
        {
            return true;
        }
        if (!rasterizer->MayFlushSharedPage(addr, size))
        {
            return false;
        }
        if (gpu_thread.IsIdle())
        {
            const VideoCore::SharedPageAccess access = rasterizer->ObserveSharedPage(addr, size);
            if (access != VideoCore::SharedPageAccess::Flush)
            {
                return access == VideoCore::SharedPageAccess::Deferred;
            }
        }
        bool deferred = false;
        const uint64_t fence = RequestSyncOperation([this, addr, size, &deferred]() {
            const VideoCore::SharedPageAccess access = rasterizer->ObserveSharedPage(addr, size);
            deferred = access == VideoCore::SharedPageAccess::Deferred;
            if (access != VideoCore::SharedPageAccess::Flush)
            {
                return;
            }
            m_modules.OperatingSystem().GatherGPUDirtyMemoryForReadback(this);
            rasterizer->FlushNativeRegion(addr, size);
        });
        gpu_thread.TickGPU();
        WaitForSyncOperation(fence);
        return deferred;
    }

    bool AwaitPendingResult(DAddr addr, uint64_t size, bool kick)
    {
        if (!rasterizer->HasPendingResult(addr, size))
        {
            return false;
        }
        if (kick)
        {
            // The result is written when a fence after its query signals
            [[maybe_unused]] const uint64_t fence = RequestSyncOperation([this]() {
                rasterizer->SignalReference();
            });
            gpu_thread.TickGPU();
        }
        return true;
    }

    void OnNativeCPURead(DAddr addr, uint64_t size)
    {
        static const bool profile = std::getenv("NXEMU_NCE_READBACK_PROFILE") != nullptr;
        using Clock = std::chrono::steady_clock;
        const Clock::time_point started = profile ? Clock::now() : Clock::time_point{};
        // Native access requires current data, without enabling permanent preemptive copies.
        const uint64_t fence = RequestSyncOperation([this, addr, size]() {
            // Publish CPU stores before reading back, without pretending that the GPU
            // wrote again: rearming here makes reads of two host pages evict each other.
            m_modules.OperatingSystem().GatherGPUDirtyMemoryForReadback(this);
            rasterizer->FlushNativeRegion(addr, size);
            // Register and grant access before this serialized GPU producer can
            // execute another image write. The CPU fault handler must not reopen it later.
            host1x.MemoryManager().RegisterNativeRead(addr, size);
        });
        gpu_thread.TickGPU();
        WaitForSyncOperation(fence);
        if (profile) {
            static thread_local uint64_t calls{}, bytes{};
            static thread_local double wait_ms{};
            static thread_local Clock::time_point reported = Clock::now();
            const Clock::time_point now = Clock::now();
            ++calls;
            bytes += size;
            wait_ms += std::chrono::duration<double, std::milli>(now - started).count();
            if (now - reported >= std::chrono::seconds(5)) {
                std::fprintf(stderr, "[NCE-DEMAND] interval=%.3f calls=%llu requested_KiB=%.3f wait_ms=%.3f\n",
                    std::chrono::duration<double>(now - reported).count(),
                    (unsigned long long)calls, static_cast<double>(bytes) / 1024.0, wait_ms);
                calls = bytes = 0;
                wait_ms = 0;
                reported = now;
            }
        }
    }

    /// Notify rasterizer that any caches of the specified region should be invalidated
    void InvalidateRegion(DAddr addr, uint64_t size)
    {
        gpu_thread.InvalidateRegion(addr, size);
    }

    bool OnCPUWrite(DAddr addr, uint64_t size)
    {
        return rasterizer->OnCPUWrite(addr, size);
    }

    bool IsReadCachedOnlyForQueryResults(DAddr addr, uint64_t size)
    {
        return rasterizer->IsReadCachedOnlyForQueryResults(addr, size);
    }
    bool IsCachedOnlyForQueryResults(DAddr addr, uint64_t size)
    {
        return rasterizer->IsCachedOnlyForQueryResults(addr, size);
    }

    void WaitInPlaceReads(DAddr addr, uint64_t size)
    {
        rasterizer->WaitInPlaceReads(addr, size);
    }

    /// Notify rasterizer that any caches of the specified region should be flushed and invalidated
    void FlushAndInvalidateRegion(DAddr addr, uint64_t size)
    {
        gpu_thread.FlushAndInvalidateRegion(addr, size);
    }

    void RequestComposite(std::vector<Tegra::FramebufferConfig> && layers, std::vector<VideoNvFence> && fences)
    {
        composite_requests.Submit(std::move(layers), fences.size(), [&](const auto& request) {
            (void)RequestSyncOperation(
                [this, request, composite_fences = std::move(fences)] {
                    if (composite_fences.empty())
                    {
                        if (request->Signal())
                        {
                            if (const std::shared_ptr<VideoCommon::GPUThread::SynchState> event = gpu_thread.Wakeup().lock())
                            {
                                event->NotifyComposite();
                            }
                        }
                        return;
                    }
                    if (request->IsCancelled())
                    {
                        return;
                    }
                    // Fence callbacks run under the syncpoint guard; only mark readiness and wake.
                    const auto executer = [weak_request = std::weak_ptr{request}, wakeup = gpu_thread.Wakeup()] {
                        if (const std::shared_ptr<VideoCommon::CompositeRequest> pending = weak_request.lock())
                        {
                            if (pending->Signal())
                            {
                                if (const std::shared_ptr<VideoCommon::GPUThread::SynchState> event = wakeup.lock())
                                {
                                    event->NotifyComposite();
                                }
                            }
                        }
                    };
                    Host1x::SyncpointManager & syncpoint_manager = host1x.GetSyncpointManager();
                    for (const VideoNvFence & fence : composite_fences)
                    {
                        syncpoint_manager.RegisterGuestAction(fence.id, fence.value, executer);
                    }
                });
            gpu_thread.TickGPU();
        });
    }

    [[nodiscard]] bool CompositeAwaitsFences()
    {
        return composite_requests.AwaitsFences();
    }

    void WaitForComposite()
    {
        composite_requests.Wait();
    }

    void CancelPendingComposite()
    {
        composite_requests.CancelPending();
    }

    void ProcessPendingComposite()
    {
        if (!gpu_thread.TakeCompositeReady()) {
            return;
        }
        composite_requests.Composite([this](const auto& layers) {
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
            frame_notified = false;
#endif
            renderer->Composite(layers);
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
            if (frame_complete_hook)
            {
                frame_complete_hook(frame_notified && !layers.empty()
                    ? std::chrono::nanoseconds{layers.front().frame_interval_ns}
                    : std::chrono::nanoseconds{});
            }
#endif
        });
    }

#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
    void SetFrameCompleteHook(std::function<void(std::chrono::nanoseconds)> hook)
    {
        frame_complete_hook = std::move(hook);
    }
#endif

    std::vector<uint8_t> GetAppletCaptureBuffer()
    {
        std::vector<uint8_t> out;

        const uint64_t wait_fence = RequestSyncOperation([&] { out = renderer->GetAppletCaptureBuffer(); });
        gpu_thread.TickGPU();
        WaitForSyncOperation(wait_fence);

        return out;
    }

    void OnCacheInvalidation(uint64_t address, uint32_t size) override
    {
        rasterizer->OnCacheInvalidation(address, size);
    }

    void OnCoarseCacheInvalidation(uint64_t address, uint32_t size) override
    {
        rasterizer->OnCoarseCacheInvalidation(address, size);
    }

    void RegisterHostThread()
    {
        m_modules.OperatingSystem().RegisterHostThread();
    }

    ISystemModules & m_modules;
    GPU & gpu;
    Host1x::Host1x & host1x;

    std::mutex shutdown_mutex;
    std::mutex cdma_mutex;
    std::map<uint32_t, std::shared_ptr<AsyncCdma>> cdma_pushers;
    const bool use_nvdec;

    int32_t new_channel_id{1};
    /// Shader build notifier
    std::unique_ptr<VideoCore::ShaderNotify> shader_notify;
    std::shared_ptr<VideoCommon::CpuReadTextures> cpu_read_textures;
    /// When true, we are about to shut down emulation session, so terminate outstanding tasks
    std::atomic_bool shutting_down{};

    std::array<std::atomic<uint32_t>, VIDEO_MAX_SYNC_POINTS> syncpoints{};

    std::array<std::list<uint32_t>, VIDEO_MAX_SYNC_POINTS> syncpt_interrupts;

    std::mutex sync_mutex;
    std::mutex device_mutex;

    std::condition_variable sync_cv;

    std::list<std::function<void()>> sync_requests;
    std::atomic<uint64_t> current_sync_fence{};
    std::atomic<uint64_t> last_sync_fence{};
    std::mutex sync_request_mutex;
    std::condition_variable sync_request_cv;
    bool sync_requests_dropped{};

    const bool is_async;
    std::optional<bool> signal_fences_at_decode;

    std::unique_ptr<Tegra::Control::Scheduler> scheduler;
    Tegra::Control::ChannelState * current_channel{};

    // Destroy the renderer before the scheduler, which holds the channels: its shutdown flushes and cache
    // destructors still use their engines.
    std::unique_ptr<VideoCore::RendererBase> renderer;
    VideoCore::RasterizerInterface * rasterizer = nullptr;

    VideoCommon::CompositeRequestQueue composite_requests;

#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
    bool frame_notified{};
    std::function<void(std::chrono::nanoseconds)> frame_complete_hook;
#endif

    // Join the worker before destroying its scheduler, renderer, or pending requests.
    VideoCommon::GPUThread::ThreadManager gpu_thread;
};

GPU::GPU(ISystemModules & modules, Tegra::Host1x::Host1x & host1x, bool is_async, bool use_nvdec, std::shared_ptr<VideoCommon::CpuReadTextures> cpu_read_textures) :
    impl{std::make_unique<Impl>(modules, *this, host1x, is_async, use_nvdec, std::move(cpu_read_textures))}
{
}

GPU::~GPU()
{
    impl->Shutdown();
}

void GPU::Shutdown()
{
    impl->Shutdown();
}

std::shared_ptr<Control::ChannelState> GPU::AllocateChannel()
{
    return impl->AllocateChannel();
}

void GPU::InitChannel(Control::ChannelState & to_init, uint64_t program_id)
{
    impl->InitChannel(to_init, program_id);
}

void GPU::BindChannel(Control::ChannelState & channel)
{
    impl->BindChannel(channel);
}

void GPU::ReleaseChannel(Control::ChannelState & to_release)
{
    impl->ReleaseChannel(to_release);
}

void GPU::InitAddressSpace(Tegra::MemoryManager & memory_manager)
{
    impl->InitAddressSpace(memory_manager);
}

void GPU::BindRenderer(std::unique_ptr<VideoCore::RendererBase> renderer)
{
    impl->BindRenderer(std::move(renderer));
}

void GPU::FlushCommands()
{
    impl->FlushCommands();
}

void GPU::InvalidateGPUCache()
{
    impl->InvalidateGPUCache();
}

void GPU::OnCommandListEnd()
{
    impl->OnCommandListEnd();
}

uint64_t GPU::RequestFlush(DAddr addr, std::size_t size)
{
    return impl->RequestSyncOperation([this, addr, size]() { impl->rasterizer->FlushRegion(addr, size); });
}

uint64_t GPU::CurrentSyncRequestFence() const
{
    return impl->CurrentSyncRequestFence();
}

void GPU::WaitForSyncOperation(uint64_t fence)
{
    return impl->WaitForSyncOperation(fence);
}

bool GPU::HasTickWork() const
{
    return impl->HasTickWork();
}

void GPU::TickWork()
{
    impl->TickWork();
}

/// Gets a mutable reference to the Host1x interface
Host1x::Host1x & GPU::Host1x()
{
    return impl->host1x;
}

/// Gets an immutable reference to the Host1x interface.
const Host1x::Host1x & GPU::Host1x() const
{
    return impl->host1x;
}

Engines::Maxwell3D & GPU::Maxwell3D()
{
    return impl->Maxwell3D();
}

const Engines::Maxwell3D & GPU::Maxwell3D() const
{
    return impl->Maxwell3D();
}

Engines::KeplerCompute & GPU::KeplerCompute()
{
    return impl->KeplerCompute();
}

const Engines::KeplerCompute & GPU::KeplerCompute() const
{
    return impl->KeplerCompute();
}

Tegra::DmaPusher & GPU::DmaPusher()
{
    return impl->DmaPusher();
}

const Tegra::DmaPusher & GPU::DmaPusher() const
{
    return impl->DmaPusher();
}

VideoCore::RendererBase & GPU::Renderer()
{
    return impl->Renderer();
}

const VideoCore::RendererBase & GPU::Renderer() const
{
    return impl->Renderer();
}

VideoCore::ShaderNotify & GPU::ShaderNotify()
{
    return impl->ShaderNotify();
}

const VideoCore::ShaderNotify & GPU::ShaderNotify() const
{
    return impl->ShaderNotify();
}

VideoCommon::CpuReadTextures * GPU::CpuReadTextures()
{
    return impl->cpu_read_textures.get();
}

void GPU::RequestComposite(std::vector<Tegra::FramebufferConfig> && layers, std::vector<VideoNvFence> && fences)
{
    impl->RequestComposite(std::move(layers), std::move(fences));
}

bool GPU::CompositeAwaitsFences()
{
    return impl->CompositeAwaitsFences();
}

void GPU::WaitForComposite()
{
    impl->WaitForComposite();
}

void GPU::CancelPendingComposite()
{
    impl->CancelPendingComposite();
}

void GPU::ProcessPendingComposite()
{
    impl->ProcessPendingComposite();
}

#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
void GPU::SetFrameCompleteHook(std::function<void(std::chrono::nanoseconds)> hook)
{
    impl->SetFrameCompleteHook(std::move(hook));
}
#endif

std::vector<uint8_t> GPU::GetAppletCaptureBuffer()
{
    return impl->GetAppletCaptureBuffer();
}

uint64_t GPU::GetTicks() const
{
    return impl->GetTicks();
}

bool GPU::IsAsync() const
{
    return impl->IsAsync();
}

bool GPU::UseNvdec() const
{
    return impl->UseNvdec();
}

void GPU::RendererFrameEndNotify()
{
    impl->RendererFrameEndNotify();
}

void GPU::Start()
{
    impl->Start();
}

void GPU::NotifyShutdown()
{
    impl->NotifyShutdown();
}

bool GPU::IsPoweredOn() const
{
    return impl->IsPoweredOn();
}

void GPU::RunOnGpuThread(std::function<void()> action)
{
    impl->RunOnGpuThread(std::move(action));
}

void GPU::WaitForSubmittedCommands()
{
    impl->gpu_thread.WaitForSubmittedCommands();
}

void GPU::FlushAllToGuest()
{
    impl->FlushAllToGuest();
}

bool GPU::WaitIdle(std::chrono::milliseconds timeout)
{
    return impl->WaitIdle(timeout);
}

void GPU::SerializeVideoDecoders(Common::StateArchive & ar)
{
    impl->SerializeVideoDecoders(ar);
}

std::shared_ptr<Control::ChannelState> GPU::RemakeChannel(int32_t channel_id)
{
    return impl->RemakeChannel(channel_id);
}

std::vector<std::shared_ptr<Control::ChannelState>> GPU::ChannelStates()
{
    return impl->ChannelStates();
}

ExecutionLock GPU::LockExecution() {
    return impl->gpu_thread.LockExecution();
}

void GPU::ChangeMapping(const MappingChange& change) {
    impl->gpu_thread.ChangeMapping(change);
}

VideoCommon::GPUThread::BackQueue& GPU::BackQueue() {
    return impl->gpu_thread.Back();
}

void GPU::PushGPUEntries(int32_t channel, Tegra::CommandList && entries)
{
    impl->PushGPUEntries(channel, std::move(entries));
}

void GPU::PushCommandBuffer(uint32_t id, Tegra::ChCommandHeaderList & entries, std::shared_ptr<void> resources)
{
    impl->PushCommandBuffer(id, entries, std::move(resources));
}

void GPU::ClearCdmaInstance(uint32_t id)
{
    impl->ClearCdmaInstance(id);
}

RasterizerDownloadArea GPU::OnCPURead(DAddr addr, uint64_t size, bool release)
{
    return impl->OnCPURead(addr, size, release);
}

bool GPU::AwaitPendingResult(DAddr addr, uint64_t size, bool kick)
{
    return impl->AwaitPendingResult(addr, size, kick);
}

void GPU::WaitPendingResults(DAddr addr, uint64_t size)
{
    // Bounded: the GPU thread can be blocked on a semaphore this CPU core releases,
    // or a backend's inline wait may hit its timeout if the host GPU stalls.
    constexpr std::chrono::milliseconds max_wait{100};
    const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    if (!impl->AwaitPendingResult(addr, size, true))
    {
        return;
    }
    while (true)
    {
        if (std::chrono::steady_clock::now() - started >= max_wait)
        {
            LOG_WARNING(HW_GPU, "Query result at 0x{:x} still pending after {} ms, reading it stale", addr, max_wait.count());
            return;
        }
        std::this_thread::yield();
        if (!impl->AwaitPendingResult(addr, size, false))
        {
            return;
        }
    }
}

bool GPU::HasReadCachedProtectedDownloads() const
{
    return impl->rasterizer->HasReadCachedProtectedDownloads();
}

void GPU::WaitProtectedBufferDownloads(DAddr addr, uint64_t size)
{
    // Unbounded: the fencing thread publishes a committed download once the host GPU reaches its
    // fence, which was submitted with it, so the wait never depends on this core
    impl->rasterizer->WaitProtectedBufferDownloads(addr, size);
}

bool GPU::FetchDeferredReadbacks(DAddr addr, uint64_t size)
{
    if (!impl->rasterizer->MayDeferReadback(addr, size)) [[likely]]
    {
        return false;
    }
    // No access to watched pages waits for the GPU
    impl->rasterizer->OpenWatchedReadbacks(addr, size);
    if (impl->rasterizer->MayDeferReadback(addr, size))
    {
        impl->FetchDeferredReadbacks(addr, size);
    }
    return true;
}

bool GPU::OnNativeCPURead(DAddr addr, uint64_t size, bool shared_page)
{
    if (shared_page)
    {
        return impl->SynchronizeSharedPage(addr, size);
    }
    impl->OnNativeCPURead(addr, size);
    return false;
}

void GPU::FlushRegion(DAddr addr, uint64_t size)
{
    impl->FlushRegion(addr, size);
}

void GPU::InvalidateRegion(DAddr addr, uint64_t size)
{
    impl->InvalidateRegion(addr, size);
}

uint64_t GPU::InvalidateRegionAhead(DAddr addr, uint64_t size)
{
    return impl->rasterizer != nullptr ? impl->rasterizer->OnCacheInvalidationAhead(addr, size) : 0;
}

bool GPU::OnCPUWrite(DAddr addr, uint64_t size)
{
    return impl->OnCPUWrite(addr, size);
}

bool GPU::IsReadCachedOnlyForQueryResults(DAddr addr, uint64_t size)
{
    return impl->IsReadCachedOnlyForQueryResults(addr, size);
}
bool GPU::IsCachedOnlyForQueryResults(DAddr addr, uint64_t size)
{
    return impl->IsCachedOnlyForQueryResults(addr, size);
}

void GPU::WaitInPlaceReads(DAddr addr, uint64_t size)
{
    impl->WaitInPlaceReads(addr, size);
}

void GPU::WakeGpuThread()
{
    impl->gpu_thread.WakeForService();
}

void GPU::FlushAndInvalidateRegion(DAddr addr, uint64_t size)
{
    impl->FlushAndInvalidateRegion(addr, size);
}

void GPU::RegisterHostThread()
{
    impl->RegisterHostThread();
}
} // namespace Tegra
