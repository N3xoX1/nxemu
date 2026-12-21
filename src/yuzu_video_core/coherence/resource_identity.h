// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>

namespace VideoCommon::Coherence {

// Keep cache objects movable. Only observers of a dependency need an ID.
class ResourceIdentity {
public:
    [[nodiscard]] std::uint64_t Get() const noexcept {
        std::atomic_ref<std::uint64_t> id{value};
        std::uint64_t current = id.load(std::memory_order_relaxed);
        if (current != 0) {
            return current;
        }
        static std::atomic<std::uint64_t> next{1};
        const std::uint64_t fresh = next.fetch_add(1, std::memory_order_relaxed);
        return id.compare_exchange_strong(current, fresh, std::memory_order_relaxed)
                   ? fresh : current;
    }

private:
    alignas(std::atomic_ref<std::uint64_t>::required_alignment) mutable std::uint64_t value{};
};

} // namespace VideoCommon::Coherence
