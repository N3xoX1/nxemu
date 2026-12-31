// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <concepts>
#include <cstdlib>
#include <cstring>
#include <span>
#include <type_traits>

#include <cstdint>

namespace VideoCommon {

template <class Runtime>
concept StreamUniformReusable = requires(Runtime& runtime, uint32_t size) {
    typename Runtime::StreamUniformRef;
    requires std::is_trivially_copyable_v<typename Runtime::StreamUniformRef>;
    { runtime.LastStreamUniformRef() } -> std::same_as<typename Runtime::StreamUniformRef>;
    runtime.RebindStreamUniform(runtime.LastStreamUniformRef(), size);
    { runtime.CurrentTick() } -> std::convertible_to<uint64_t>;
};

template <class Runtime>
concept UniformPrefetchable = requires(Runtime& runtime, uint32_t size, uint32_t& offset, uint8_t*& pointer) {
    { runtime.AllocatePrefetch(size, offset, pointer) } -> std::same_as<bool>;
    { runtime.PrefetchPosition() } -> std::convertible_to<uint64_t>;
    runtime.ReleasePrefetch(uint64_t{});
    runtime.BindPrefetchedUniform(size, size);
};

struct UniformPrefetch {
    uint64_t device_addr;
    uint32_t size;
    uint32_t offset;
};

template <class Runtime, bool Supported = StreamUniformReusable<Runtime>>
class UniformStreamReuse {
public:
    template <class Memory>
    [[nodiscard]] bool Bind(Runtime&, Memory&, size_t, uint32_t, uint64_t, uint32_t) {
        return false;
    }
};

template <class Runtime>
class UniformStreamReuse<Runtime, true> {
public:
    static constexpr uint32_t MaxBytes = 4096;
    static constexpr size_t NumStages = 5;
    static constexpr size_t NumSlots = 18;

    UniformStreamReuse() noexcept : enabled{[] {
        const char* value = std::getenv("NXEMU_UNIFORM_STREAM_REUSE");
        return value == nullptr || value[0] != '0';
    }()} {}

    template <class Memory>
    [[nodiscard]] bool Bind(Runtime& runtime, Memory& memory, size_t stage, uint32_t index,
                            uint64_t device_addr, uint32_t size) {
        if (!enabled || size == 0 || size > MaxBytes || stage >= NumStages || index >= NumSlots) {
            return false;
        }

        Slot& slot = slots[stage][index];
        const uint64_t tick = runtime.CurrentTick();
        if (slot.size == size && slot.tick == tick && slot.misses >= MaxConsecutiveMisses) {
            return false;
        }
        if (slot.size == size && slot.tick == tick && slot.misses < MaxConsecutiveMisses) {
            // Contents, not just guest address, determine whether an allocation may be reused.
            const uint8_t* current = memory.GetSpan(device_addr, size);
            if (current == nullptr) {
                memory.ReadBlockUnsafe(device_addr, scratch.data(), size);
                current = scratch.data();
            }
            if (std::memcmp(slot.bytes.data(), current, size) == 0) {
                slot.misses = 0;
                runtime.RebindStreamUniform(slot.ref, size);
                return true;
            }
            ++slot.misses;
            const std::span<uint8_t> mapped = runtime.BindMappedUniformBuffer(size);
            if (slot.misses < MaxConsecutiveMisses) {
                // Upload the snapshot: the next compare must see what the GPU reads
                std::memcpy(slot.bytes.data(), current, size);
                std::memcpy(mapped.data(), slot.bytes.data(), size);
            } else {
                // Subsequent draws in this tick skip reuse; avoid dead snapshot copy
                std::memcpy(mapped.data(), current, size);
            }
        } else {
            // A new tick can never reuse the old allocation. Prime the next comparison.
            if (slot.tick != tick || slot.size != size) {
                slot.misses = 0;
            }
            const std::span<uint8_t> mapped = runtime.BindMappedUniformBuffer(size);
            // Upload memory may be uncached/write-combined: never read it back on the CPU.
            // Keep the snapshot in ordinary CPU memory and only write to the mapped buffer.
            memory.ReadBlockUnsafe(device_addr, slot.bytes.data(), size);
            std::memcpy(mapped.data(), slot.bytes.data(), size);
        }
        slot.ref = runtime.LastStreamUniformRef();
        slot.size = size;
        slot.tick = tick;
        return true;
    }

private:
    static constexpr uint8_t MaxConsecutiveMisses = 2;

    struct Slot {
        typename Runtime::StreamUniformRef ref{};
        uint64_t tick{};
        uint32_t size{};
        uint8_t misses{};
        std::array<uint8_t, MaxBytes> bytes{};
    };

    const bool enabled;
    std::array<std::array<Slot, NumSlots>, NumStages> slots{};
    std::array<uint8_t, MaxBytes> scratch{};
};

} // namespace VideoCommon
