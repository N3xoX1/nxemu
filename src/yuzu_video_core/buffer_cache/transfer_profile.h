// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstdlib>
#include <iterator>
#include <string>

#include <fmt/format.h>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include <cstdint>

namespace VideoCommon {

/// What the bytes copied between guest memory and the buffers of the host are for.
enum class TransferUse : uint8_t {
    Vertex,
    Index,
    Uniform,         ///< Uploaded to the buffer
    UniformStream,   ///< Copied for one draw, next to its commands
    Storage,         ///< Only read by the shader
    WrittenStorage,  ///< Also written by the shader
    Texel,
    Other,           ///< Copies, indirect arguments, transform feedback
    Readback,        ///< Read back without a wait
    WaitedReadback,  ///< Read back while the guest waits
    Count,
};

/// Counts the bytes that memory shared with the GPU would not copy. Off by default: set
/// NXEMU_TRANSFER_PROFILE=1, or on Android run "adb shell setprop debug.nxemu.transfer_profile 1"
/// before the emulator starts. Not thread safe: guarded by the buffer cache.
class TransferProfile {
public:
    using Clock = std::chrono::steady_clock;

    explicit TransferProfile(bool enabled_ = IsRequested()) : enabled{enabled_} {}

    static bool IsRequested() {
#ifdef __ANDROID__
        char property[PROP_VALUE_MAX]{};
        if (__system_property_get("debug.nxemu.transfer_profile", property) > 0) {
            return property[0] == '1';
        }
#endif
        const char* const value = std::getenv("NXEMU_TRANSFER_PROFILE");
        return value != nullptr && value[0] == '1';
    }

    void Add(TransferUse use, uint64_t bytes) {
        if (enabled) [[unlikely]] {
            Total& total = totals[static_cast<size_t>(use)];
            ++total.copies;
            total.bytes += bytes;
        }
    }

    /// Ends a frame. Empty until the interval has passed, then the counts since the last report.
    [[nodiscard]] std::string Frame(Clock::time_point now) {
        ++frames;
        if (now - reported < INTERVAL) {
            return {};
        }
        static constexpr const char* NAMES[] = {"vertex",         "index",   "uniform",
                                                "uniform-stream", "storage", "written-storage",
                                                "texel",          "other",   "readback",
                                                "waited-readback"};
        static_assert(std::size(NAMES) == static_cast<size_t>(TransferUse::Count));
        std::string text;
        for (size_t index = 0; index < std::size(NAMES); ++index) {
            text += fmt::format("{}{}={:.1f}KiB({:.1f})", index == 0 ? "" : " ", NAMES[index],
                                PerFrame(totals[index].bytes) / 1024.0,
                                PerFrame(totals[index].copies));
            totals[index] = {};
        }
        frames = 0;
        reported = now;
        return text;
    }

    [[nodiscard]] bool Enabled() const noexcept {
        return enabled;
    }

private:
    struct Total {
        uint64_t copies{};
        uint64_t bytes{};
    };

    static constexpr std::chrono::seconds INTERVAL{5};

    double PerFrame(uint64_t value) const {
        return static_cast<double>(value) / static_cast<double>(frames);
    }

    Total totals[static_cast<size_t>(TransferUse::Count)]{};
    uint64_t frames{};
    Clock::time_point reported{};
    bool enabled;
};

} // namespace VideoCommon
