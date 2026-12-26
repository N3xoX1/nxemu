// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <optional>
#include <limits>
#include <cstdint>

namespace Core::Timing {

// Native CPU time, not wall time or calibrated guest cycles. A missing sample
// must not silently become wall time (which would charge waits as CPU work).
std::optional<uint64_t> ReadNativeThreadTimeNs();

// One handler's logical execution across guest fiber switches. Each resumed
// segment starts a new native-thread sample, including after a core migration.
class HleExecutionTime {
public:
    void Begin(std::optional<uint64_t> sample) {
        collecting = true;
        running = false;
        valid = sample.has_value();
        accumulated = 0;
        Resume(sample);
    }
    void Suspend(std::optional<uint64_t> sample) {
        if (!collecting || !running) return;
        valid &= sample.has_value() && *sample >= anchor;
        if (valid) {
            const auto elapsed = *sample - anchor;
            valid = elapsed <= std::numeric_limits<uint64_t>::max() - accumulated;
            if (valid) accumulated += elapsed;
        }
        running = false;
    }
    void Resume(std::optional<uint64_t> sample) {
        if (!collecting || running) return;
        valid &= sample.has_value();
        if (sample) anchor = *sample;
        running = true;
    }
    std::optional<uint64_t> Finish(std::optional<uint64_t> sample) {
        Suspend(sample);
        collecting = false;
        return valid ? std::optional<uint64_t>{accumulated} : std::nullopt;
    }
    bool IsCollecting() const { return collecting; }

private:
    uint64_t anchor{}, accumulated{};
    bool collecting{}, running{}, valid{};
};

} // namespace Core::Timing
