// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <condition_variable>
#include <mutex>
#include <stop_token>

#include "common/polyfill_thread.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class MemoryAllocator;

/// Takes the GPU out of its power saving state before a burst of work.
///
/// A loading screen gives the GPU so little to do that a desktop card lowers its clocks, the ones
/// of its memory most of all. It then needs a few hundred milliseconds of work to raise them, and
/// the first frames of the game take up to ten times longer. Small fills in a row are enough work
/// to raise the clocks and to keep them up until the game uses what it loaded.
class ClockWaker {
public:
    explicit ClockWaker(const Device& device, const MemoryAllocator& allocator);
    ~ClockWaker();

    /// Returns at once. Stops by itself when the game gives enough work to the card.
    void Wake();

private:
    void Run(std::stop_token stop_token);

    /// Waits for the GPU to fill the buffer. Returns false when it could not.
    [[nodiscard]] bool Fill();

    const Device& device;

    vk::Buffer buffer;
    vk::Fence fence;
    vk::CommandPool command_pool;
    vk::CommandBuffers command_buffers;

    std::mutex mutex;
    std::condition_variable_any condition;
    bool is_requested = false;
    std::jthread thread;
};

} // namespace Vulkan
