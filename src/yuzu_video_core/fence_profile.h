// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>

#include <fmt/format.h>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include <cstdint>

namespace VideoCommon {

/// Why a guest fence is signaled only once the host GPU has completed the work before it.
enum class FenceDelay : uint8_t {
    None,
    Requested, ///< Query, memory operation or explicit wait
    Exact,     ///< Exact readback
    Readback,  ///< It carries a readback the CPU could read too early: no page protection here
    Behind,    ///< Only behind an earlier delayed fence
    Count,
};

/// Counts the guest fences and how long the delayed ones wait. Off by default: set
/// NXEMU_FENCE_PROFILE=1, or on Android run "adb shell setprop debug.nxemu.fence_profile 1"
/// before the emulator starts. Not thread safe: guarded by the fence manager.
class FenceProfile {
public:
    using Clock = std::chrono::steady_clock;

    static bool IsRequested() {
#ifdef __ANDROID__
        char property[PROP_VALUE_MAX]{};
        if (__system_property_get("debug.nxemu.fence_profile", property) > 0) {
            return property[0] == '1';
        }
#endif
        const char* const value = std::getenv("NXEMU_FENCE_PROFILE");
        return value != nullptr && value[0] == '1';
    }

    void Queued(FenceDelay delay) {
        ++reasons[static_cast<size_t>(delay)].fences;
    }

    void Retired(FenceDelay delay, Clock::duration wait) {
        Reason& reason = reasons[static_cast<size_t>(delay)];
        reason.wait += wait;
        reason.longest = std::max(reason.longest, wait);
    }

    void Frame() {
        ++frames;
    }

    /// Empty until the interval has passed, then the counts since the last report.
    [[nodiscard]] std::string Report(Clock::time_point now) {
        if (now - reported < INTERVAL || frames == 0) {
            return {};
        }
        static constexpr const char* NAMES[] = {"early", "requested", "exact", "readback", "behind"};
        std::string text;
        for (size_t index = 0; index < std::size(NAMES); ++index) {
            const Reason& reason = reasons[index];
            text += fmt::format("{}{}={:.1f}", index == 0 ? "" : " ", NAMES[index],
                                PerFrame(static_cast<double>(reason.fences)));
            if (index != 0) {
                text += fmt::format("({:.2f}ms max {:.1f}ms)", PerFrame(Milliseconds(reason.wait)),
                                    Milliseconds(reason.longest));
            }
        }
        *this = {};
        reported = now;
        return text;
    }

private:
    struct Reason {
        uint64_t fences{};
        Clock::duration wait{};
        Clock::duration longest{};
    };

    static constexpr std::chrono::seconds INTERVAL{5};

    static double Milliseconds(Clock::duration duration) {
        return std::chrono::duration<double, std::milli>(duration).count();
    }
    double PerFrame(double value) const {
        return value / static_cast<double>(frames);
    }

    Reason reasons[static_cast<size_t>(FenceDelay::Count)]{};
    uint64_t frames{};
    Clock::time_point reported{};
};

} // namespace VideoCommon
