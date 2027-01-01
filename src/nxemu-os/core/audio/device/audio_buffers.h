// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <mutex>
#include <span>
#include <vector>
#include <boost/container/static_vector.hpp>

#include "audio_buffer.h"
#include "core/audio/device/device_session.h"
#include "core/core_timing.h"
#include "common/state_archive.h"

namespace AudioCore {

constexpr int32_t BufferAppendLimit = 4;

/**
 * A ringbuffer of N audio buffers.
 * The buffer contains 3 sections:
 *     Appended   - Buffers added to the ring, but have yet to be sent to the audio backend.
 *     Registered - Buffers sent to the backend and queued for playback.
 *     Released   - Buffers which have been played, and can now be recycled.
 * Any others are free/untracked.
 *
 * @tparam N - Maximum number of buffers in the ring.
 */
template <size_t N>
class AudioBuffers {
public:
    explicit AudioBuffers(size_t limit) : append_limit{static_cast<uint32_t>(limit)} {}

    /**
     * Append a new audio buffer to the ring.
     *
     * @param buffer - The new buffer.
     */
    void AppendBuffer(const AudioBuffer& buffer) {
        std::scoped_lock l{lock};
        buffers[appended_index] = buffer;
        appended_count++;
        appended_index = (appended_index + 1) % append_limit;
    }

    /**
     * Register waiting buffers, up to a maximum of BufferAppendLimit.
     *
     * @param out_buffers - The buffers which were registered.
     */
    void RegisterBuffers(boost::container::static_vector<AudioBuffer, N>& out_buffers) {
        std::scoped_lock l{lock};
        const int32_t to_register{std::min(std::min(appended_count, BufferAppendLimit),
                                       BufferAppendLimit - registered_count)};

        for (int32_t i = 0; i < to_register; i++) {
            int32_t index{appended_index - appended_count};
            if (index < 0) {
                index += N;
            }

            out_buffers.push_back(buffers[index]);
            registered_count++;
            registered_index = (registered_index + 1) % append_limit;

            appended_count--;
            if (appended_count == 0) {
                break;
            }
        }
    }

    /**
     * Release a single buffer. Must be already registered.
     *
     * @param index     - The buffer index to release.
     * @param timestamp - The released timestamp for this buffer.
     */
    void ReleaseBuffer(int32_t index, int64_t timestamp) {
        std::scoped_lock l{lock};
        buffers[index].played_timestamp = timestamp;

        registered_count--;
        released_count++;
        released_index = (released_index + 1) % append_limit;
    }

    /**
     * Release all registered buffers.
     *
     * @param core_timing - The CoreTiming instance
     * @param session     - The device session
     *
     * @return If any buffer was released.
     */
    bool ReleaseBuffers(const Core::Timing::CoreTiming& core_timing, const DeviceSession& session,
                        bool force) {
        std::scoped_lock l{lock};
        bool buffer_released{false};
        while (registered_count > 0) {
            auto index{registered_index - registered_count};
            if (index < 0) {
                index += N;
            }

            // Check with the backend if this buffer can be released yet.
            // If we're shutting down, we don't care if it's been played or not.
            if (!force && !session.IsBufferConsumed(buffers[index])) {
                break;
            }

            session.ReleaseBuffer(buffers[index]);

            ReleaseBuffer(index, core_timing.GetGlobalTimeNs().count());
            buffer_released = true;
        }

        return buffer_released || registered_count == 0;
    }

    /**
     * Get all released buffers.
     *
     * @param tags - Container to be filled with the released buffers' tags.
     * @return The number of buffers released.
     */
    uint32_t GetReleasedBuffers(std::span<uint64_t> tags) {
        std::scoped_lock l{lock};
        uint32_t released{0};

        while (released_count > 0) {
            auto index{released_index - released_count};
            if (index < 0) {
                index += N;
            }

            auto& buffer{buffers[index]};
            released_count--;

            auto tag{buffer.tag};
            buffer.played_timestamp = 0;
            buffer.samples = 0;
            buffer.tag = 0;
            buffer.size = 0;

            if (tag == 0) {
                break;
            }

            if (released < tags.size()) {
                tags[released] = tag;
            }

            released++;

            if (released >= tags.size()) {
                break;
            }
        }

        return released;
    }

    /**
     * Get all appended and registered buffers.
     *
     * @param buffers_flushed - Output vector for the buffers which are released.
     * @param max_buffers     - Maximum number of buffers to released.
     * @return The number of buffers released.
     */
    uint32_t GetRegisteredAppendedBuffers(
        boost::container::static_vector<AudioBuffer, N>& buffers_flushed, uint32_t max_buffers) {
        std::scoped_lock l{lock};
        if (registered_count + appended_count == 0) {
            return 0;
        }

        size_t buffers_to_flush{
            std::min(static_cast<uint32_t>(registered_count + appended_count), max_buffers)};
        if (buffers_to_flush == 0) {
            return 0;
        }

        while (registered_count > 0) {
            auto index{registered_index - registered_count};
            if (index < 0) {
                index += N;
            }

            buffers_flushed.push_back(buffers[index]);

            registered_count--;
            released_count++;
            released_index = (released_index + 1) % append_limit;

            if (buffers_flushed.size() >= buffers_to_flush) {
                break;
            }
        }

        while (appended_count > 0) {
            auto index{appended_index - appended_count};
            if (index < 0) {
                index += N;
            }

            buffers_flushed.push_back(buffers[index]);

            appended_count--;
            released_count++;
            released_index = (released_index + 1) % append_limit;

            if (buffers_flushed.size() >= buffers_to_flush) {
                break;
            }
        }

        return static_cast<uint32_t>(buffers_flushed.size());
    }

    /**
     * Check if the given tag is in the buffers.
     *
     * @param tag - Unique tag of the buffer to search for.
     * @return True if the buffer is still in the ring, otherwise false.
     */
    bool ContainsBuffer(const uint64_t tag) const {
        std::scoped_lock l{lock};
        const auto registered_buffers{appended_count + registered_count + released_count};

        if (registered_buffers == 0) {
            return false;
        }

        auto index{released_index - released_count};
        if (index < 0) {
            index += append_limit;
        }

        for (int32_t i = 0; i < registered_buffers; i++) {
            if (buffers[index].tag == tag) {
                return true;
            }
            index = (index + 1) % append_limit;
        }

        return false;
    }

    /**
     * Get the number of active buffers in the ring.
     * That is, appended, registered and released buffers.
     *
     * @return Number of active buffers.
     */
    uint32_t GetAppendedRegisteredCount() const {
        std::scoped_lock l{lock};
        return appended_count + registered_count;
    }

    /**
     * Get the total number of active buffers in the ring.
     * That is, appended, registered and released buffers.
     *
     * @return Number of active buffers.
     */
    uint32_t GetTotalBufferCount() const {
        std::scoped_lock l{lock};
        return static_cast<uint32_t>(appended_count + registered_count + released_count);
    }

    /**
     * Flush all of the currently appended and registered buffers
     *
     * @param buffers_released - Output count for the number of buffers released.
     * @return True if buffers were successfully flushed, otherwise false.
     */
    bool FlushBuffers(uint32_t& buffers_released) {
        std::scoped_lock l{lock};
        boost::container::static_vector<AudioBuffer, N> buffers_flushed{};

        buffers_released = GetRegisteredAppendedBuffers(buffers_flushed, append_limit);

        if (registered_count > 0) {
            return false;
        }

        if (static_cast<uint32_t>(released_count + appended_count) > append_limit) {
            return false;
        }

        return true;
    }

    uint64_t GetNextTimestamp() const {
        // Iterate backwards through the buffer queue, and take the most recent buffer's end
        std::scoped_lock l{lock};
        auto index{appended_index - 1};
        if (index < 0) {
            index += append_limit;
        }
        return buffers[index].end_timestamp;
    }

    // The device starts from zero after a load. So what it had not played goes back to the buffers that
    // are not registered yet, with the time counted from there. Returns the time that was taken off.
    uint64_t Restart() {
        std::scoped_lock l{lock};
        appended_count += registered_count;
        registered_count = 0;
        registered_index = (appended_index + static_cast<int32_t>(append_limit) - appended_count) %
                           static_cast<int32_t>(append_limit);
        const uint64_t played{appended_count > 0 ? buffers[registered_index].start_timestamp
                                                 : GetNextTimestamp()};
        for (AudioBuffer& buffer : buffers) {
            buffer.start_timestamp -= std::min(buffer.start_timestamp, played);
            buffer.end_timestamp -= std::min(buffer.end_timestamp, played);
        }
        return played;
    }

    void Serialize(Common::StateArchive& ar) {
        std::scoped_lock l{lock};
        for (AudioBuffer& buffer : buffers) {
            ar(buffer.start_timestamp, buffer.end_timestamp, buffer.played_timestamp, buffer.samples,
               buffer.tag, buffer.size);
        }
        ar(released_index, released_count, registered_index, registered_count, appended_index,
           appended_count);
        for (const int32_t index : {released_index, registered_index, appended_index}) {
            if (index < 0 || index >= static_cast<int32_t>(append_limit)) {
                throw Common::StateError("The state of the audio buffers is damaged");
            }
        }
        for (const int32_t count : {released_count, registered_count, appended_count}) {
            if (count < 0 || count > static_cast<int32_t>(append_limit)) {
                throw Common::StateError("The state of the audio buffers is damaged");
            }
        }
    }

private:
    /// Buffer lock
    mutable std::recursive_mutex lock{};
    /// The audio buffers
    std::array<AudioBuffer, N> buffers{};
    /// Current released index
    int32_t released_index{};
    /// Number of released buffers
    int32_t released_count{};
    /// Current registered index
    int32_t registered_index{};
    /// Number of registered buffers
    int32_t registered_count{};
    /// Current appended index
    int32_t appended_index{};
    /// Number of appended buffers
    int32_t appended_count{};
    /// Maximum number of buffers (default 32)
    uint32_t append_limit{};
};

} // namespace AudioCore
