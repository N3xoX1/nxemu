// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <vector>

#include "common/scope_exit.h"
#include "nxemu-audio/audio_settings.h"
#include "nxemu-audio/common/common.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "nxemu-audio/sink/sink_stream.h"

namespace
{
// Rounds to the nearest value: truncating would bias every sample towards zero.
int16_t Clamp(float sample)
{
    constexpr float min = std::numeric_limits<int16_t>::min(), max = std::numeric_limits<int16_t>::max();
    return static_cast<int16_t>(std::lrint(std::clamp(sample, min, max)));
}

// Writes frames of `in_channels` samples as frames of `out_channels` samples (2 or 6).
// No upmix: a stereo source plays on the front speakers of a 5.1 output.
void ConvertFrames(const int16_t * in, uint32_t in_channels, int16_t * out, uint32_t out_channels, uint64_t frames)
{
    // Default 5.1 to stereo weights of the console: center and back -3 dB, LFE -12 dB.
    constexpr float front = 1.0f, center = 0.707f, lfe = 0.251f, back = 0.707f;
    for (uint64_t i = 0; i < frames; i++, in += in_channels, out += out_channels)
    {
        if (out_channels == 2 && in_channels == 6)
        {
            const float common = in[2] * center + in[3] * lfe;
            out[0] = Clamp(in[0] * front + common + in[4] * back);
            out[1] = Clamp(in[1] * front + common + in[5] * back);
            continue;
        }
        if (out_channels == 2 && in_channels == 4)
        {
            out[0] = Clamp(in[0] * front + in[2] * back);
            out[1] = Clamp(in[1] * front + in[3] * back);
            continue;
        }
        std::fill_n(out, out_channels, int16_t{0});
        switch (in_channels)
        {
        case 1:
            out[0] = out[1] = in[0];
            break;
        case 4: // Front and back pairs, into a 5.1 frame.
            out[0] = in[0];
            out[1] = in[1];
            out[4] = in[2];
            out[5] = in[3];
            break;
        default:
            std::copy_n(in, std::min(in_channels, out_channels), out);
            break;
        }
    }
}
} // namespace

void AudioSinkStream::AppendBuffer(AudioSinkBuffer & buffer, std::span<int16_t> samples)
{
    SCOPE_EXIT
    {
        queue.enqueue(buffer);
        ++queued_buffers;
    };

    if (type == AudioStreamType::In)
    {
        return;
    }

    // Samples stay in the layout of the game; the callback converts them to the
    // device's, which can change while they wait.
    const uint32_t channels = GetSystemChannels();
    buffer.channels = channels;
    buffer.stored_frames = 0;
    if (channels == 0 || channels > MaxChannels)
    {
        return;
    }
    // The buffer keeps the length the game submitted: the played count must reach its end for
    // the game to get it back. Frames past the free room in the ring play as silence.
    const uint64_t free_frames = (samples_buffer.Capacity() - samples_buffer.Size()) / channels;
    buffer.stored_frames = std::min<uint64_t>({buffer.frames, samples.size() / channels, free_frames});
    samples = samples.first(buffer.stored_frames * channels);

    float user_volume = audioSettings.muted ? 0.0f : audioSettings.volume / 100.0f;
    if (user_volume > 1.0f)
    {
        user_volume = 0.6f + 20 * std::log10(user_volume);
    }
    const float volume = system_volume * device_volume * user_volume;
    if (volume != 1.0f)
    {
        for (int16_t & sample : samples)
        {
            sample = Clamp(static_cast<float>(sample) * volume);
        }
    }

    samples_buffer.Push(samples);
}

std::vector<int16_t> AudioSinkStream::ReleaseBuffer(uint64_t num_samples)
{
    constexpr int32_t min = std::numeric_limits<int16_t>::min();
    constexpr int32_t max = std::numeric_limits<int16_t>::max();

    std::vector<int16_t> samples{samples_buffer.Pop(num_samples)};

    // Mic input is very quiet, hence the extra factor of 8.
    float volume{system_volume * device_volume * 8};
    for (uint32_t i = 0; i < samples.size(); i++)
    {
        samples[i] = static_cast<int16_t>(std::clamp(static_cast<int32_t>(static_cast<float>(samples[i]) * volume), min, max));
    }

    if (samples.size() < num_samples)
    {
        samples.resize(num_samples, 0);
    }
    return samples;
}

void AudioSinkStream::ClearQueue()
{
    samples_buffer.Pop();
    while (queue.pop())
    {
    }
    queued_buffers = 0;
    playing_buffer = {};
    playing_buffer.consumed = true;
}

void AudioSinkStream::ProcessAudioIn(std::span<const int16_t> input_buffer, uint64_t num_frames)
{
    const uint64_t num_channels = GetDeviceChannels();
    const uint64_t frame_size = num_channels;
    const uint64_t frame_size_bytes = frame_size * sizeof(int16_t);
    uint64_t frames_written{0};

    // Core timing is paused, so consuming buffers now would desync.
    if (host.IsPaused() || host.IsShuttingDown())
    {
        return;
    }

    while (frames_written < num_frames)
    {
        if (playing_buffer.consumed || playing_buffer.frames == 0)
        {
            if (!queue.try_dequeue(playing_buffer))
            {
                // No buffer to fill: keep the samples in the ring anyway.
                samples_buffer.Push(&input_buffer[frames_written * frame_size], (num_frames - frames_written) * frame_size);
                frames_written = num_frames;
                continue;
            }
            queued_buffers--;
        }

        uint64_t frames_available{std::min<uint64_t>(playing_buffer.frames - playing_buffer.frames_played, num_frames - frames_written)};

        samples_buffer.Push(&input_buffer[frames_written * frame_size], frames_available * frame_size);

        frames_written += frames_available;
        playing_buffer.frames_played += frames_available;

        if (playing_buffer.frames_played >= playing_buffer.frames)
        {
            playing_buffer.consumed = true;
        }
    }

    if (frames_written > 0)
    {
        std::memcpy(&last_frame[0], &input_buffer[(frames_written - 1) * frame_size], frame_size_bytes);
    }

    {
        std::scoped_lock lk{sample_count_lock};
        last_sample_count_update_time = std::chrono::nanoseconds{host.GlobalTimeNs()};
        min_played_sample_count = max_played_sample_count;
        max_played_sample_count += frames_written;
    }
}

void AudioSinkStream::ProcessAudioOutAndRender(std::span<int16_t> output_buffer, uint64_t num_frames)
{
    const uint64_t num_channels = GetDeviceChannels();
    const uint64_t frame_size = num_channels;
    const uint64_t frame_size_bytes = frame_size * sizeof(int16_t);
    uint64_t frames_written{0};
    uint64_t actual_frames_written{0};
    if (num_frames == 0)
    {
        return;
    }

    // Core timing is paused, so consuming buffers now would desync; play silence.
    if (host.IsPaused() || host.IsShuttingDown())
    {
        if (host.IsShuttingDown())
        {
            {
                std::scoped_lock lk{release_mutex};
                queued_buffers.store(0);
            }
            release_cv.notify_one();
        }

        // Silence must cover the negotiated channel count, not a fixed six-sample array.
        for (uint64_t i = frames_written; i < num_frames; i++)
        {
            std::memset(&output_buffer[i * frame_size], 0, frame_size_bytes);
        }
        last_frame.fill(0);
        had_underrun = false;
        return;
    }

    while (frames_written < num_frames)
    {
        if (playing_buffer.consumed || playing_buffer.frames == 0)
        {
            if (!queue.try_dequeue(playing_buffer))
            {
                // Underrun: fade last_frame out over ~5 ms, not hold a DC offset; a faster fall is
                // itself a click, and resuming cross-fades from this level.
                for (uint64_t i = frames_written; i < num_frames; i++)
                {
                    for (uint64_t ch = 0; ch < frame_size; ch++)
                    {
                        const int32_t s = last_frame[ch];
                        last_frame[ch] = static_cast<int16_t>((s * 255) / 256);
                        output_buffer[i * frame_size + ch] = last_frame[ch];
                    }
                }
                had_underrun = true;
                frames_written = num_frames;
                continue;
            }
            queued_buffers--;

            {
                std::unique_lock lk{release_mutex};
            }

            release_cv.notify_one();
        }

        uint64_t frames_available{std::min<uint64_t>(playing_buffer.frames - playing_buffer.frames_played, num_frames - frames_written)};

        int16_t * out = &output_buffer[frames_written * frame_size];
        const uint32_t channels = playing_buffer.channels;
        // Only the frames this buffer stored are read from the ring, so that the samples of the
        // next buffer stay for it.
        const uint64_t stored_left = playing_buffer.stored_frames > playing_buffer.frames_played ? static_cast<uint64_t>(playing_buffer.stored_frames - playing_buffer.frames_played) : 0;
        const uint64_t stored = std::min(frames_available, stored_left);
        if (channels == frame_size)
        {
            const uint64_t wanted = frames_available * frame_size;
            const uint64_t read = samples_buffer.Pop(out, stored * frame_size);
            std::fill(out + read, out + wanted, int16_t{0});
        }
        else
        {
            const uint64_t chunk_frames = static_cast<uint64_t>(convert_buffer.size()) / MaxChannels;
            for (uint64_t done = 0; done < frames_available; done += chunk_frames)
            {
                const uint64_t frames = std::min(chunk_frames, frames_available - done);
                const uint64_t from_ring = stored > done ? std::min(frames, stored - done) : 0;
                const uint64_t wanted = frames * channels;
                const uint64_t read = from_ring > 0 ? samples_buffer.Pop(convert_buffer.data(), from_ring * channels) : 0;
                std::fill(convert_buffer.begin() + read, convert_buffer.begin() + wanted, int16_t{0});
                ConvertFrames(convert_buffer.data(), channels, out + done * frame_size, static_cast<uint32_t>(frame_size), frames);
            }
        }

        if (had_underrun && frames_available > 0)
        {
            // Short ~2 ms linear cross-fade from the decayed underrun level into the
            // resumed signal to eliminate step-discontinuity pops.
            constexpr uint64_t FADE_FRAMES = 96;
            const uint64_t ramp = std::min(frames_available, FADE_FRAMES);
            const int32_t denom = static_cast<int32_t>(ramp + 1);
            for (uint64_t f = 0; f < ramp; ++f)
            {
                const int32_t alpha = static_cast<int32_t>(f + 1);
                for (uint64_t ch = 0; ch < frame_size; ++ch)
                {
                    const int32_t prev = last_frame[ch];
                    const int32_t curr = out[f * frame_size + ch];
                    out[f * frame_size + ch] = static_cast<int16_t>(prev + ((curr - prev) * alpha) / denom);
                }
            }
            had_underrun = false;
        }

        frames_written += frames_available;
        actual_frames_written += frames_available;
        playing_buffer.frames_played += frames_available;

        if (playing_buffer.frames_played >= playing_buffer.frames)
        {
            playing_buffer.consumed = true;
        }
    }

    std::memcpy(&last_frame[0], &output_buffer[(frames_written - 1) * frame_size], frame_size_bytes);

    {
        std::scoped_lock lk{sample_count_lock};
        last_sample_count_update_time = std::chrono::nanoseconds{host.GlobalTimeNs()};
        min_played_sample_count = max_played_sample_count;
        max_played_sample_count += actual_frames_written;
    }
}

uint64_t AudioSinkStream::GetExpectedPlayedSampleCount()
{
    std::scoped_lock lk{sample_count_lock};
    std::chrono::nanoseconds cur_time{std::chrono::nanoseconds{host.GlobalTimeNs()}};
    std::chrono::nanoseconds time_delta{cur_time - last_sample_count_update_time};
    uint64_t exp_played_sample_count{min_played_sample_count + (TargetSampleRate * time_delta) / std::chrono::seconds{1}};

    // Add 15ms of latency in sample reporting to allow for some leeway in scheduler timings
    return std::min<uint64_t>(exp_played_sample_count, max_played_sample_count) + TargetSampleCount * 3;
}

void AudioSinkStream::WaitFreeSpace(std::stop_token stop_token)
{
    std::unique_lock lk{release_mutex};
    release_cv.wait_for(lk, std::chrono::milliseconds(5), [this]() { return paused || queued_buffers < max_queue_size; });
    if (queued_buffers > max_queue_size + 3)
    {
        Common::CondvarWait(release_cv, lk, stop_token, [this] { return paused || queued_buffers < max_queue_size; });
    }
}

void AudioSinkStream::ResetDeviceChannels(uint32_t channels)
{
    device_channels.store(channels, std::memory_order_relaxed);
    last_frame.fill(0);
}

void AudioSinkStream::SignalPause()
{
    {
        std::scoped_lock lk{release_mutex};
        paused = true;
    }
    release_cv.notify_one();
}
