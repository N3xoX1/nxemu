// SPDX-FileCopyrightText: Copyright 2026 Valiantsin Dzerakh, Copyright 2026 MacNativeGames contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>

#include "yuzu_common/common_types.h"

namespace Core::Memory {
class Memory;
}

namespace Core {

// The measured frame step, for patch sets that make a game step by real time instead of whole vsyncs. The loader
// names the patch page of each module whose applied sets read it (nxemu-loader core/file_sys/patch_sets.h); at every
// present this writes at each: +0 the step in 30 Hz frames, +4 the step in seconds, +8 the step in 60 Hz frames
// (floats), +12 1 while a video plays, else 0, +24 the whole 60 Hz ticks of this frame, the fractions carried from
// frame to frame (32-bit integers), for a counter the game advances by whole ticks. The step is the average of the
// last five display intervals, at most 1/15 s (a slower frame slows the game down, as on the console) and at least
// 1/240 s. A set that lets a game run faster than it was made for can use +12 to step back while a video plays, for a
// game that shows one movie frame per game frame.
// The same pages count the command lists that signal a fence, for sets that wait for the GPU: +16 those whose fence
// has signalled, which waits only for the readbacks a list needs (with patches_wait_for_gpu_fences off, those the GPU
// thread has recorded), +20 those submitted (32-bit integers that wrap; completed - submitted < 0 while some are in
// flight).
class FrameStep
{
public:
    void Reset();
    void AddAddress(Memory::Memory & memory, u64 address);
    [[nodiscard]] bool Active() const;
    // video_playing: the game has a video decoder open
    void OnPresent(Memory::Memory & memory, bool video_playing);
    void OnGpuListSubmitted();
    void OnGpuListCompleted();

    // Patch set parameters (nxemu-loader core/file_sys/patch_sets.h bind lines), cleared by Reset. The present rate
    // (Hz) paces composition instead of 60 Hz, 0 for none; a page value is written at its offset of every page, now
    // and in pages added later.
    void SetPresentRate(u32 hz);
    [[nodiscard]] u32 PresentRate() const
    {
        return m_present_rate.load(std::memory_order_relaxed);
    }
    void SetPageValue(Memory::Memory & memory, u32 offset, u32 value);

private:
    static bool Write(Memory::Memory & memory, u64 address, f32 seconds, bool video_playing);
    void Store(Memory::Memory & memory, f32 seconds);
    void StoreGpuCount(u32 offset, u32 count);

    std::atomic<bool> m_active{false};
    std::mutex m_mutex;
    std::vector<u64> m_addresses;
    std::vector<u8 *> m_pages;
    std::atomic<u32> m_gpu_submitted{};
    std::atomic<u32> m_gpu_completed{};
    std::atomic<u32> m_present_rate{};
    std::vector<std::pair<u32, u32>> m_page_values; // offset, value
    bool m_has_last{};
    std::chrono::steady_clock::time_point m_last{};
    std::array<f64, 5> m_samples{};
    u32 m_count{};
    u32 m_next{};
    f32 m_step{1.0f / 60.0f};
    f64 m_ticks_rest{};
    bool m_video_playing{};
    std::chrono::steady_clock::time_point m_report_start{};
    u32 m_report_frames{};
    f64 m_report_stepped{};
};

} // namespace Core
