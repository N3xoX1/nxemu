// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <mutex>
#include <cstdint>
#include "core/wall_clock.h"
#include "yuzu_common/hardware_properties.h"

namespace Core::Timing {

// Events follow the least advanced participating CPU. Scheduler-ready cores
// remain participants across SVCs and fiber switches; cold JIT compilation is
// excluded. Idle time follows the host, and pause freezes every participant.
// This orders timed events without serializing CPU execution or guest memory.
class SharedCpuClock {
    struct alignas(64) Slot {
        std::atomic<uint64_t> base_ns{}, anchor{};
        std::atomic<bool> compiling{};
    };
public:
    void Reset(const Common::WallClock* clock) {
        std::scoped_lock lock{writers};
        host_clock = clock;
        for (auto& slot : slots) {
            slot.base_ns.store(0);
            slot.anchor.store(0);
            slot.compiling.store(false);
        }
        published.store(0);
        active.store(0);
        running.store(0);
        runnable.store(0);
        idle_base.store(0);
        idle_anchor.store(HostNow());
        pace_base.store(0);
        pace_anchor.store(HostNow());
        paused.store(true);
        sequence.store(0);
    }

    // With `lag`, also returns how far the clock is behind the reference, taken
    // from the same host sample so a caught-up clock never looks behind.
    uint64_t Now(uint64_t* lag = nullptr) const {
        if (lag) *lag = 0;
        const auto version = sequence.load(std::memory_order_acquire);
        if ((version & 1) || paused.load(std::memory_order_acquire))
            return published.load(std::memory_order_acquire);
        const auto host = HostNow();
        const uint32_t mask = active.load(std::memory_order_acquire);
        const uint64_t reference = Reference(host);
        uint64_t candidate = std::numeric_limits<uint64_t>::max();
        if (!mask) {
            candidate = CatchUp(idle_base.load(std::memory_order_relaxed),
                                host - idle_anchor.load(std::memory_order_relaxed), reference);
        } else {
            for (uint32_t core = 0; core < slots.size(); ++core) {
                if (!(mask & (1U << core))) continue;
                // Not paused here: the same loads as a plain clock, plus one compare.
                const auto& slot = slots[core];
                const uint64_t base = slot.base_ns.load(std::memory_order_relaxed);
                candidate = std::min(candidate, slot.compiling.load(std::memory_order_relaxed) ? base :
                    CatchUp(base, host - slot.anchor.load(std::memory_order_relaxed), reference));
            }
        }
        candidate = std::min(candidate, reference);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (sequence.load(std::memory_order_acquire) != version)
            return published.load(std::memory_order_acquire);
        auto previous = published.load(std::memory_order_relaxed);
        while (previous < candidate && !published.compare_exchange_weak(
            previous, candidate, std::memory_order_release, std::memory_order_relaxed)) {}
        const uint64_t result = std::max(previous, candidate);
        if (lag && result < reference) *lag = reference - result;
        return result;
    }

    // A frozen participant cannot reach this deadline until compilation ends.
    // Take a consistent snapshot; a racing transition simply retries normally.
    bool CompilationBlocks(uint64_t deadline) const {
        const auto version = sequence.load(std::memory_order_acquire);
        if (version & 1) return false;
        const auto mask = active.load(std::memory_order_acquire);
        bool blocked{};
        for (uint32_t core = 0; core < slots.size(); ++core) {
            if ((mask & (1U << core)) && slots[core].compiling.load(std::memory_order_relaxed) &&
                slots[core].base_ns.load(std::memory_order_relaxed) < deadline) blocked = true;
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        return blocked && sequence.load(std::memory_order_acquire) == version;
    }

    // Host time to sleep until guest `deadline`. While a debt is being repaid the
    // clock advances CatchUpRate times faster, so only that part of the wait is
    // shortened. Waking early only makes the caller check its deadline again.
    int64_t HostWaitNs(uint64_t deadline) const {
        uint64_t lag;
        const uint64_t now = Now(&lag);
        if (deadline <= now) return 0;
        const uint64_t guest_ns = deadline - now;
        const uint64_t catch_up_host = lag / (CatchUpRate - 1);
        const uint64_t catch_up_guest = catch_up_host * CatchUpRate;
        if (guest_ns <= catch_up_guest)
            return static_cast<int64_t>((guest_ns + CatchUpRate - 1) / CatchUpRate);
        return static_cast<int64_t>(guest_ns - catch_up_guest + catch_up_host);
    }

    void Begin(uint32_t core) {
        std::scoped_lock lock{writers};
        const auto now = Now();
        sequence.fetch_add(1, std::memory_order_acq_rel);
        // Pair relaxed payload stores with the reader's acquire fence, so a
        // reader observing a new field also observes the odd sequence.
        std::atomic_thread_fence(std::memory_order_release);
        auto& slot = slots.at(core);
        const auto host = HostNow();
        const bool participates = active.load(std::memory_order_relaxed) & (1U << core);
        const uint64_t own = !participates ? now : SlotTime(slot, host, Reference(host));
        slot.base_ns.store(std::max(now, own), std::memory_order_relaxed);
        slot.anchor.store(host, std::memory_order_relaxed);
        slot.compiling.store(false, std::memory_order_relaxed);
        running.fetch_or(1U << core, std::memory_order_relaxed);
        active.fetch_or(1U << core, std::memory_order_relaxed);
        sequence.fetch_add(1, std::memory_order_release);
    }

    void End(uint32_t core) {
        std::scoped_lock lock{writers};
        const auto now = Now();
        sequence.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_release);
        auto& slot = slots.at(core);
        const auto host = HostNow();
        Accumulate(slot, host);
        const auto runs = running.load(std::memory_order_relaxed) & ~(1U << core);
        running.store(runs, std::memory_order_relaxed);
        active.store(runs | runnable.load(std::memory_order_relaxed), std::memory_order_relaxed);
        idle_base.store(now, std::memory_order_relaxed);
        idle_anchor.store(host, std::memory_order_relaxed);
        sequence.fetch_add(1, std::memory_order_release);
    }

    void Pause(bool value) {
        std::scoped_lock lock{writers};
        const auto now = Now();
        const auto host = HostNow();
        sequence.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_release);
        idle_base.store(now, std::memory_order_relaxed);
        idle_anchor.store(host, std::memory_order_relaxed);
        pace_base.store(now, std::memory_order_relaxed);
        pace_anchor.store(host, std::memory_order_relaxed);
        for (uint32_t core = 0; core < slots.size(); ++core) {
            auto& slot = slots[core];
            if (active.load(std::memory_order_relaxed) & (1U << core)) Accumulate(slot, host);
            slot.base_ns.store(std::max(now, slot.base_ns.load(std::memory_order_relaxed)), std::memory_order_relaxed);
            slot.anchor.store(host, std::memory_order_relaxed);
        }
        paused.store(value, std::memory_order_relaxed);
        sequence.fetch_add(1, std::memory_order_release);
    }

    // Moves the paused clock to another time, also back.
    void SetTime(uint64_t time) {
        std::scoped_lock lock{writers};
        const uint64_t host = HostNow();
        sequence.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_release);
        idle_base.store(time, std::memory_order_relaxed);
        idle_anchor.store(host, std::memory_order_relaxed);
        pace_base.store(time, std::memory_order_relaxed);
        pace_anchor.store(host, std::memory_order_relaxed);
        for (Slot& slot : slots) {
            slot.base_ns.store(time, std::memory_order_relaxed);
            slot.anchor.store(host, std::memory_order_relaxed);
        }
        published.store(time, std::memory_order_relaxed);
        sequence.fetch_add(1, std::memory_order_release);
    }

    // Apply one scheduler snapshot after migrations. A CPU leaves only after
    // its JIT run has also returned; a newly ready CPU starts at common time.
    void SetRunnableMask(uint32_t mask) {
        if (runnable.load(std::memory_order_relaxed) == mask) return;
        std::scoped_lock lock{writers};
        if (runnable.load(std::memory_order_relaxed) == mask) return;
        const auto now = Now();
        const auto host = HostNow();
        sequence.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_release);
        const auto previous = active.load(std::memory_order_relaxed);
        for (uint32_t core = 0; core < slots.size(); ++core) {
            if (!(mask & (1U << core)) || (previous & (1U << core))) continue;
            auto& slot = slots[core];
            slot.base_ns.store(now, std::memory_order_relaxed);
            slot.anchor.store(host, std::memory_order_relaxed);
            slot.compiling.store(false, std::memory_order_relaxed);
        }
        runnable.store(mask, std::memory_order_relaxed);
        active.store(mask | running.load(std::memory_order_relaxed), std::memory_order_relaxed);
        idle_base.store(now, std::memory_order_relaxed);
        idle_anchor.store(host, std::memory_order_relaxed);
        sequence.fetch_add(1, std::memory_order_release);
    }

    void Compile(uint32_t core, bool value) {
        std::scoped_lock lock{writers};
        if (!(running.load(std::memory_order_relaxed) & (1U << core))) return;
        // Accumulate preserves this slot's time at the transition. Unlike a
        // participant change, toggling compilation needs no global clock sample;
        // readers publish the unchanged minimum through their normal snapshot.
        sequence.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_release);
        auto& slot = slots.at(core);
        const auto host = HostNow();
        Accumulate(slot, host);
        slot.compiling.store(value, std::memory_order_relaxed);
        sequence.fetch_add(1, std::memory_order_release);
    }
private:
    void Accumulate(Slot& slot, uint64_t host) {
        slot.base_ns.store(SlotTime(slot, host, Reference(host)), std::memory_order_relaxed);
        slot.anchor.store(host, std::memory_order_relaxed);
    }

    // Host time since the last pause: the time a guest that never compiled would see.
    uint64_t Reference(uint64_t host) const {
        return pace_base.load(std::memory_order_relaxed) + host -
            pace_anchor.load(std::memory_order_relaxed);
    }

    // Time frozen during JIT compilation is a debt against the host clock. Without
    // repayment it stays forever, and anything the host plays in real time (audio
    // buffers, video synced to them) drifts ahead of guest timers. A running CPU
    // behind the reference advances CatchUpRate times faster until it reaches it.
    static uint64_t CatchUp(uint64_t base, uint64_t elapsed, uint64_t reference) {
        const uint64_t plain = base + elapsed;
        if (plain >= reference) [[likely]] return plain;
        return std::min(base + elapsed * CatchUpRate, reference);
    }

    uint64_t SlotTime(const Slot& slot, uint64_t host, uint64_t reference) const {
        const uint64_t base = slot.base_ns.load(std::memory_order_relaxed);
        if (paused.load(std::memory_order_relaxed) || slot.compiling.load(std::memory_order_relaxed))
            return base;
        return CatchUp(base, host - slot.anchor.load(std::memory_order_relaxed), reference);
    }

    static constexpr uint64_t CatchUpRate = 2;
    uint64_t HostNow() const { return host_clock->GetTimeNS().count(); }
    std::array<Slot, Hardware::NUM_CPU_CORES> slots{};
    mutable std::mutex writers;
    std::atomic<uint64_t> sequence{}, idle_base{}, idle_anchor{}, pace_base{}, pace_anchor{};
    std::atomic<uint32_t> active{}, running{}, runnable{};
    std::atomic<bool> paused{true};
    mutable std::atomic<uint64_t> published{};
    const Common::WallClock* host_clock{}; // Stable while CPU/timer threads run.
};
} // namespace Core::Timing
