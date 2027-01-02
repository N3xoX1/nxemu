// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <optional>
#include <vector>

namespace VideoCommon {

/// Semaphore values the GPU released, but that guest memory does not hold yet. The commands after
/// an acquire already run after those before the release: they need not wait for the write.
class PendingPayloads {
public:
    /// Returns the ticket to retire the value with
    uint64_t Add(uint64_t address, uint32_t value) {
        std::scoped_lock lock{mutex};
        entries.push_back({address, ++last_ticket, value});
        return last_ticket;
    }

    /// A partial overwrite of the semaphore word invalidates the whole comparison.
    /// The timestamp of a long report is independent of its low word.
    void Invalidate(uint64_t address, uint64_t size) {
        if (size == 0) {
            return;
        }
        std::scoped_lock lock{mutex};
        std::erase_if(entries, [=](const Entry& entry) {
            return entry.address < address ? address - entry.address < sizeof(entry.value)
                                           : entry.address - address < size;
        });
    }

    /// The value reached guest memory, or never will
    void Retire(uint64_t ticket) {
        std::scoped_lock lock{mutex};
        std::erase_if(entries, [ticket](const Entry& entry) { return entry.ticket == ticket; });
    }

    /// Returns the last value released at the address
    [[nodiscard]] std::optional<uint32_t> Find(uint64_t address) const {
        std::scoped_lock lock{mutex};
        const std::vector<Entry>::const_reverse_iterator it =
            std::find_if(entries.rbegin(), entries.rend(),
                         [address](const Entry& entry) { return entry.address == address; });
        return it != entries.rend() ? std::optional{it->value} : std::nullopt;
    }

private:
    struct Entry {
        uint64_t address;
        uint64_t ticket;
        uint32_t value;
    };

    mutable std::mutex mutex;
    std::vector<Entry> entries;
    uint64_t last_ticket{};
};

} // namespace VideoCommon
