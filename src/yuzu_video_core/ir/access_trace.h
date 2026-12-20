// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include "yuzu_video_core/lifetime/resource_lifetime.h"

namespace VideoCommon::IR {

/// A diagnostic window of physical device-memory accesses, never a barrier-elision oracle.
/// A mapping change, an unknown access or a full window ends the sample.
struct AccessTrace {
    using Word = std::uint64_t;
    enum class Stage { Transfer, Indirect, Compute, Query, Attachment };
    enum class Intent { Read, Write, ReadWrite };
    struct Access {
        Word address;
        Word bytes;
        Intent intent;
        Stage stage;
        bool Valid() const {
            return bytes != 0 && address <= std::numeric_limits<Word>::max() - bytes;
        }
    };
    struct Command {
        Word generation;
        Word tick;
        QueueId queue;
        Word serial;
    };
    struct Entry {
        Command command;
        Access access;
    };
    std::array<Entry, 64> pending{};
    std::size_t count{};
    Word snapshots{}, ordered_uploads{};
    Word sequence{}, ranges{}, unknown{}, resets{}, raw{}, war{}, waw{}, page_only{}, cross_tick{};

    Command Begin(Word generation, Word tick, QueueId queue = QueueId::Graphics) {
        if (count && pending[0].command.generation != generation) {
            Reset();
        }
        return {generation, tick, queue, ++sequence};
    }

    void Reset() {
        count = 0;
        ++resets;
    }

    void Unknown() {
        ++unknown;
        Reset();
    }

    template <class Memory>
    void Guest(Command command, Memory& memory, Word address, Word bytes, Intent intent, Stage stage) {
        const Access range{address, bytes, intent, stage};
        if (!range.Valid() || memory.MaxContinuousRange(address, bytes) != bytes) {
            Unknown();
            return;
        }
        const std::optional<Word> physical = memory.GpuToCpuAddress(address);
        if (!physical || memory.MappingGeneration() != command.generation) {
            Unknown();
            return;
        }
        Record(command, {*physical, bytes, intent, stage});
    }

    void Record(Command command, Access next) {
        if (!next.Valid()) {
            Unknown();
            return;
        }
        ++ranges;
        for (std::size_t i = 0; i < count;) {
            const Entry& producer = pending[i];
            const Access& prev = producer.access;
            if (producer.command.serial == command.serial ||
                (prev.intent == Intent::Read && next.intent == Intent::Read)) {
                ++i;
                continue;
            }
            if (next.address >= prev.address + prev.bytes ||
                prev.address >= next.address + next.bytes) {
                // How many disjoint pairs would a 4 KiB page tracker serialize?
                page_only += (next.address >> 12) <= ((prev.address + prev.bytes - 1) >> 12) &&
                             (prev.address >> 12) <= ((next.address + next.bytes - 1) >> 12);
                ++i;
                continue;
            }
            raw += prev.intent != Intent::Read && next.intent != Intent::Write;
            war += prev.intent != Intent::Write && next.intent != Intent::Read;
            waw += prev.intent != Intent::Read && next.intent != Intent::Read;
            cross_tick += producer.command.tick != command.tick || producer.command.queue != command.queue;
            // Each sampled range reports its first conflicting consumer only.
            pending[i] = pending[--count];
        }
        if (count == pending.size()) {
            Reset();
        }
        pending[count++] = {command, next};
    }
};

inline AccessTrace& VerificationTrace() {
    static thread_local AccessTrace trace;
    return trace;
}

} // namespace VideoCommon::IR
