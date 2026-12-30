// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdlib>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "yuzu_video_core/frame_journal.h"

namespace VideoCommon {

/// The journal of the GPU thread, in the log. Off by default, and then only a test of a flag: set
/// NXEMU_FRAME_JOURNAL=1, or on Android run "adb shell setprop debug.nxemu.frame_journal 1" before
/// the emulator starts.
namespace FrameLog {

inline bool IsRequested() {
#ifdef __ANDROID__
    char property[PROP_VALUE_MAX]{};
    if (__system_property_get("debug.nxemu.frame_journal", property) > 0) {
        return property[0] == '1';
    }
#endif
    const char* const value = std::getenv("NXEMU_FRAME_JOURNAL");
    return value != nullptr && value[0] == '1';
}

inline const bool enabled = IsRequested();

/// These do nothing on the other threads than the GPU thread
void Begin(FrameTime part);
void End(FrameTime part);
void EndFrame();

void BeginDecode();
void EndDecode();
void AddRecorderShaders(FrameJournal::Duration duration);

/// Time the GPU thread spends on one thing
class Part {
public:
    explicit Part(FrameTime part_) : part{part_} {
        if (enabled) [[unlikely]] {
            Begin(part);
        }
    }
    ~Part() {
        if (enabled) [[unlikely]] {
            End(part);
        }
    }
    Part(const Part&) = delete;
    Part& operator=(const Part&) = delete;

private:
    const FrameTime part;
};

/// The decode thread has commands to decode
class DecodeWork {
public:
    DecodeWork() {
        if (enabled) [[unlikely]] {
            BeginDecode();
        }
    }
    ~DecodeWork() {
        if (enabled) [[unlikely]] {
            EndDecode();
        }
    }
    DecodeWork(const DecodeWork&) = delete;
    DecodeWork& operator=(const DecodeWork&) = delete;
};

/// The thread that records the host commands waits for a shader
class RecorderShaderWait {
public:
    RecorderShaderWait() : begin{enabled ? FrameJournal::Clock::now() : FrameJournal::Clock::time_point{}} {}
    ~RecorderShaderWait() {
        if (enabled) [[unlikely]] {
            AddRecorderShaders(FrameJournal::Clock::now() - begin);
        }
    }
    RecorderShaderWait(const RecorderShaderWait&) = delete;
    RecorderShaderWait& operator=(const RecorderShaderWait&) = delete;

private:
    const FrameJournal::Clock::time_point begin;
};

} // namespace FrameLog
} // namespace VideoCommon
