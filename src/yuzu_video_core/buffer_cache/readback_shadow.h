// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include "yuzu_video_core/buffer_cache/readback_reference.h"
#include "yuzu_video_core/ir/buffer_access.h"

namespace VideoCommon {

/// Device memory that the copies kept for differential readbacks may use.
class ReadbackShadowBudget {
public:
    explicit ReadbackShadowBudget(uint64_t device_local_memory) noexcept
        : capacity{std::min<uint64_t>(uint64_t{512} << 20, device_local_memory / 16)} {}

    [[nodiscard]] bool Fits(uint64_t bytes) const noexcept {
        return FitsWith(used.load(std::memory_order_relaxed), bytes);
    }

private:
    friend class ReadbackShadowLease;

    [[nodiscard]] bool FitsWith(uint64_t current, uint64_t bytes) const noexcept {
        return current <= capacity && bytes <= capacity - current;
    }

    std::atomic<uint64_t> used{};
    uint64_t capacity{};
};

/// A part of the budget, given back when the lease goes away.
class ReadbackShadowLease {
public:
    [[nodiscard]] static std::optional<ReadbackShadowLease> Take(
        std::shared_ptr<ReadbackShadowBudget> budget, uint64_t bytes) noexcept {
        uint64_t used = budget->used.load(std::memory_order_relaxed);
        do {
            if (!budget->FitsWith(used, bytes)) {
                return std::nullopt;
            }
        } while (!budget->used.compare_exchange_weak(used, used + bytes,
                                                     std::memory_order_relaxed));
        return ReadbackShadowLease{std::move(budget), bytes};
    }

    ReadbackShadowLease(ReadbackShadowLease&&) noexcept = default;
    ReadbackShadowLease(const ReadbackShadowLease&) = delete;
    ReadbackShadowLease& operator=(const ReadbackShadowLease&) = delete;
    ReadbackShadowLease& operator=(ReadbackShadowLease&&) = delete;

    ~ReadbackShadowLease() {
        if (budget) {
            budget->used.fetch_sub(bytes, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] uint64_t Bytes() const noexcept {
        return bytes;
    }

private:
    ReadbackShadowLease(std::shared_ptr<ReadbackShadowBudget> budget_, uint64_t bytes_) noexcept
        : budget{std::move(budget_)}, bytes{bytes_} {}

    std::shared_ptr<ReadbackShadowBudget> budget;
    uint64_t bytes{};
};

/// What a buffer held at its last readback, on the host GPU and on the CPU, so the next one brings
/// back only the blocks that changed.
template <typename HostBuffer>
struct ReadbackShadow {
    ReadbackShadow(ReadbackShadowLease lease_, HostBuffer buffer_)
        : lease{std::move(lease_)}, buffer{std::move(buffer_)},
          cpu_reference{std::make_shared<Common::ReadbackCpuReference>(lease.Bytes())} {}

    ReadbackShadowLease lease;
    HostBuffer buffer;
    Common::ReadbackReference reference;
    std::shared_ptr<Common::ReadbackCpuReference> cpu_reference;
};

/// The range changes without a readback: the next one brings it back whole
template <typename Buffer>
void InvalidateReadbackReference(Buffer& buffer, uint64_t offset, uint64_t size) {
    if (buffer.readback_shadow) {
        buffer.readback_shadow->reference.Invalidate(offset, size);
    }
}

/// Readback shaders copy whole words.
[[nodiscard]] constexpr bool IsWordCopy(const IR::BufferCopy& copy) noexcept {
    return ((copy.src_offset | copy.dst_offset | copy.size) & 3) == 0;
}

/// Whether comparing with the last readback can pay for @p copy: small copies are cheaper whole,
/// and a large buffer would need too much memory for its shadow.
[[nodiscard]] constexpr bool SuitsDifferentialReadback(const IR::BufferCopy& copy,
                                                       uint64_t buffer_size) noexcept {
    return copy.size >= (uint64_t{1} << 20) &&
           copy.size <= Common::ReadbackReference::MaxCopySize && IsWordCopy(copy) &&
           buffer_size <= (uint64_t{128} << 20);
}

/// The shadows that the buffers of a runtime keep, within the budget of the device
class ReadbackShadows {
public:
    explicit ReadbackShadows(uint64_t device_local_memory)
        : budget{std::make_shared<ReadbackShadowBudget>(device_local_memory)} {}

    /// Readbacks go back to whole copies for good, after the host failed one
    void Disable() noexcept {
        enabled = false;
    }

    /// True once a buffer has a shadow
    [[nodiscard]] bool Any() const noexcept {
        return any;
    }

    template <typename Buffer>
    [[nodiscard]] bool CanCompare(const Buffer& buffer, const IR::BufferCopy& copy) const {
        return enabled && SuitsDifferentialReadback(copy, buffer.SizeBytes()) &&
               (buffer.readback_shadow || budget->Fits(buffer.SizeBytes()));
    }

    /// Gives the buffer a shadow if it has none. create(lease, bytes) makes it, or returns null.
    template <typename Buffer, typename Create>
    [[nodiscard]] bool Ensure(Buffer& buffer, Create&& create) {
        if (buffer.readback_shadow) {
            return true;
        }
        const uint64_t bytes = buffer.SizeBytes();
        std::optional<ReadbackShadowLease> lease = ReadbackShadowLease::Take(budget, bytes);
        if (!lease) {
            return false;
        }
        buffer.readback_shadow = create(std::move(*lease), bytes);
        any |= buffer.readback_shadow != nullptr;
        return buffer.readback_shadow != nullptr;
    }

private:
    std::shared_ptr<ReadbackShadowBudget> budget;
    bool enabled{true};
    bool any{};
};

} // namespace VideoCommon
