// SPDX-FileCopyrightText: Copyright 2026 Valiantsin Dzerakh, Copyright 2026 MacNativeGames contributors
// SPDX-License-Identifier: MIT
//
// Adapted from totk-pc-recomp runtime/frame_rate.c frame_step_present (MIT), itself adapted from
// MacNativeGames games/totk/runtime/game_patches.c runtime_frame_step_update (MIT).

#include <algorithm>
#include <bit>
#include <cstring>

#include "core/frame_step.h"
#include "core/memory.h"
#include "module_common/log.h"

namespace Core {

namespace {

constexpr double StepMaxS = 1.0 / 15.0;
constexpr double PauseS = 0.25;
constexpr double StepFirstS = 1.0 / 60.0;
// Tears of the Kingdom's physics runs out of memory with shorter steps
constexpr double StepMinS = 1.0 / 240.0;
constexpr double ReportS = 10.0;
constexpr uint32_t GpuCompletedOffset = 16;
constexpr uint32_t GpuSubmittedOffset = 20;
constexpr uint32_t TicksOffset = 24;

} // namespace

void FrameStep::Reset()
{
    std::scoped_lock lock{m_mutex};
    m_addresses.clear();
    m_pages.clear();
    // Not the GPU counts: a list submitted before the reset can still complete after it
    m_active.store(false, std::memory_order_relaxed);
    m_present_rate.store(0, std::memory_order_relaxed);
    m_page_values.clear();
    m_step = static_cast<float>(StepFirstS);
    m_video_playing = false;
    m_has_last = false;
    m_count = m_next = 0;
    m_ticks_rest = 0;
    m_report_frames = 0;
}

void FrameStep::AddAddress(Memory::Memory & memory, uint64_t address)
{
    std::scoped_lock lock{m_mutex};
    if (std::find(m_addresses.begin(), m_addresses.end(), address) != m_addresses.end())
    {
        return;
    }
    // Now rather than at the next present: the game reads the step before its first present
    if (!Write(memory, address, m_step, m_video_playing))
    {
        LOG_ERROR(Core, "Frame step: {:#x} is not mapped; nothing is written there", address);
        return;
    }
    memory.Write32(address + TicksOffset, 1);
    m_addresses.push_back(address);
    for (const auto & [offset, value] : m_page_values)
    {
        memory.Write32(address + offset, value);
    }
    if (uint8_t * const page = memory.GetPointer(address))
    {
        m_pages.push_back(page);
        const uint32_t completed = m_gpu_completed.load(std::memory_order_relaxed);
        const uint32_t submitted = m_gpu_submitted.load(std::memory_order_relaxed);
        std::memcpy(page + GpuCompletedOffset, &completed, sizeof(completed));
        std::memcpy(page + GpuSubmittedOffset, &submitted, sizeof(submitted));
    }
    m_active.store(true, std::memory_order_relaxed);
    LOG_INFO(Core, "Frame step at {:#x}", address);
}

void FrameStep::SetPresentRate(uint32_t hz)
{
    if (m_present_rate.exchange(hz, std::memory_order_relaxed) != hz)
    {
        LOG_INFO(Core, "Patch sets: present rate {}", hz != 0 ? fmt::format("{} Hz", hz) : std::string("60 Hz (the game's own)"));
    }
}

void FrameStep::SetPageValue(Memory::Memory & memory, uint32_t offset, uint32_t value)
{
    std::scoped_lock lock{m_mutex};
    const auto found = std::find_if(m_page_values.begin(), m_page_values.end(), [offset](const auto & entry) { return entry.first == offset; });
    if (found != m_page_values.end())
    {
        found->second = value;
    }
    else
    {
        m_page_values.emplace_back(offset, value);
    }
    for (const uint64_t address : m_addresses)
    {
        memory.Write32(address + offset, value);
    }
    LOG_INFO(Core, "Patch sets: page +{:#x} = {}", offset, value);
}

bool FrameStep::Active() const
{
    return m_active.load(std::memory_order_relaxed);
}

void FrameStep::OnGpuListSubmitted()
{
    StoreGpuCount(GpuSubmittedOffset, m_gpu_submitted.fetch_add(1, std::memory_order_relaxed) + 1);
}

void FrameStep::OnGpuListCompleted()
{
    StoreGpuCount(GpuCompletedOffset, m_gpu_completed.fetch_add(1, std::memory_order_relaxed) + 1);
}

// The GPU thread calls this, so it writes the pages' host memory rather than going through Memory
void FrameStep::StoreGpuCount(uint32_t offset, uint32_t count)
{
    std::scoped_lock lock{m_mutex};
    for (uint8_t * const page : m_pages)
    {
        std::memcpy(page + offset, &count, sizeof(count));
    }
}

void FrameStep::OnPresent(Memory::Memory & memory, bool video_playing)
{
    if (!Active())
    {
        return;
    }
    std::scoped_lock lock{m_mutex};
    if (video_playing != m_video_playing)
    {
        m_video_playing = video_playing;
        LOG_INFO(Core, video_playing ? "Frame step: a video plays" : "Frame step: the video ended");
        Store(memory, m_step);
    }
    const auto now = std::chrono::steady_clock::now();
    if (m_has_last)
    {
        double dt = std::chrono::duration<double>(now - m_last).count();
        if (dt > PauseS || dt < 0.001)
        {
            m_count = m_next = 0;
        }
        else
        {
            m_samples[m_next++ % m_samples.size()] = std::min(dt, StepMaxS);
            m_count = std::min<uint32_t>(m_count + 1, static_cast<uint32_t>(m_samples.size()));
            double sum = 0;
            for (uint32_t i = 0; i < m_count; i++)
            {
                sum += m_samples[i];
            }
            Store(memory, static_cast<float>(std::max(sum / m_count, StepMinS)));
        }
    }
    m_last = now;
    m_has_last = true;

    // Whole 60 Hz ticks for this frame, the remainder carried to the next: a counter that adds them advances 60 times
    // a second at any frame rate (1 then 2 in turn at 40 fps). The margin keeps a measured step a hair short of a
    // whole number of ticks from giving 0 then 2.
    m_ticks_rest += m_step * 60.0;
    const uint32_t ticks = static_cast<uint32_t>(m_ticks_rest + 0.01);
    m_ticks_rest -= ticks;
    for (const uint64_t address : m_addresses)
    {
        memory.Write32(address + TicksOffset, ticks);
    }

    if (m_report_frames == 0)
    {
        m_report_start = now;
        m_report_stepped = 0;
    }
    m_report_frames++;
    m_report_stepped += m_step;
    const double wall = std::chrono::duration<double>(now - m_report_start).count();
    if (wall >= ReportS)
    {
        LOG_INFO(Core, "Frame step: {} frames in {:.2f} s ({:.1f} fps), {:.2f} s stepped (speed {:.3f}), step now {:.2f} ms",
                 m_report_frames - 1, wall, (m_report_frames - 1) / wall, m_report_stepped, m_report_stepped / wall, m_step * 1000.0f);
        m_report_frames = 0;
    }
}

// Two 64-bit stores: the game reads the values on its own threads, and each stays finite and in range whichever store
// it sees.
bool FrameStep::Write(Memory::Memory & memory, uint64_t address, float seconds, bool video_playing)
{
    if (!memory.IsValidVirtualAddressRange(address, 16))
    {
        return false;
    }
    const float ratio = seconds * 30.0f, interval = seconds * 60.0f;
    memory.Write64(address, static_cast<uint64_t>(std::bit_cast<uint32_t>(ratio)) | static_cast<uint64_t>(std::bit_cast<uint32_t>(seconds)) << 32);
    memory.Write64(address + 8, static_cast<uint64_t>(std::bit_cast<uint32_t>(interval)) | static_cast<uint64_t>(video_playing ? 1 : 0) << 32);
    return true;
}

void FrameStep::Store(Memory::Memory & memory, float seconds)
{
    for (const uint64_t address : m_addresses)
    {
        Write(memory, address, seconds, m_video_playing);
    }
    m_step = seconds;
}

} // namespace Core
