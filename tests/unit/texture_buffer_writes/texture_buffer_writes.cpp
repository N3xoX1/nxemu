// SPDX-License-Identifier: GPL-2.0-or-later
// Work moved ahead of the submission being recorded must not read a texture buffer it writes.
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "yuzu_video_core/written_buffers.h"

namespace {

template <typename Func>
void ForEachEnabledBit(uint32_t mask, Func&& func) {
    for (; mask != 0; mask &= mask - 1) {
        func(static_cast<uint32_t>(std::countr_zero(mask)));
    }
}

struct Buffer {
    int Handle() const {
        return handle;
    }
    int handle{};
};

struct Runtime {
    bool IsHostWritten(const Buffer& buffer) const {
        return written.Contains(buffer.Handle());
    }
    VideoCommon::WrittenBuffers<int> written;
};

struct Binding {
    size_t buffer_id{};
    bool is_sparse{};
};

struct ChannelState {
    std::array<uint32_t, 2> enabled_texture_buffers{};
    std::array<std::array<Binding, 4>, 2> texture_buffers{};
};

template <class P>
struct BufferCache {
    using TextureBufferBinding = Binding;
    bool TextureBuffersWrittenInSubmission(size_t stage) const;

    ChannelState* channel_state{};
    std::array<Buffer, 4> slot_buffers{{{1}, {2}, {3}, {4}}};
    Runtime runtime;
};

#include "texture_buffer_writes.inc"

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

} // namespace

int main() {
    ChannelState state;
    BufferCache<void> cache{.channel_state = &state};
    cache.runtime.written.Mark(3);
    Check(!cache.TextureBuffersWrittenInSubmission(0), "a stage without texture buffers reads none");

    state.enabled_texture_buffers[0] = 0b11;
    state.texture_buffers[0] = {{{0}, {1}, {2}}};
    Check(!cache.TextureBuffersWrittenInSubmission(0), "a binding left from another draw is not read");
    state.enabled_texture_buffers[0] = 0b101;
    Check(cache.TextureBuffersWrittenInSubmission(0), "a written buffer is seen behind another one");
    Check(!cache.TextureBuffersWrittenInSubmission(1), "the other stage does not read it");
    cache.runtime.written.Clear();
    Check(!cache.TextureBuffersWrittenInSubmission(0), "the next submission can read it early");

    state.texture_buffers[0][0].is_sparse = true;
    Check(cache.TextureBuffersWrittenInSubmission(0), "a sparse one is assembled by this submission");
    return failures == 0 ? 0 : 1;
}
