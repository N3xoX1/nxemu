// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <limits>
#include <cstdint>

namespace VideoCommon {
// Only throttles repetitions of the same empty descriptor. A different descriptor
// is always reported immediately. Fixed storage, no allocation or hashing.
// Access follows the owning BufferCache's locking contract.
class EmptyStorageBufferWarningCounter {
public:
    // Returns the occurrence to report, or zero when this repetition is omitted.
    uint64_t Observe(const std::array<uint64_t, 4>& descriptor) {
        if (count == 0 || descriptor != previous) {
            previous = descriptor;
            count = 1;
            return count;
        }
        if (count == std::numeric_limits<uint64_t>::max()) {
            return 0;
        }
        ++count;
        return (count & (count - 1)) == 0 ? count : 0;
    }

private:
    std::array<uint64_t, 4> previous{};
    uint64_t count{};
};
} // namespace VideoCommon
