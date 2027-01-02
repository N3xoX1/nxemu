// SPDX-License-Identifier: GPL-2.0-or-later
// - A service declares channels while the GPU thread lists them: the list needs its own lock.
// - A compute launch that only invalidates its description must not run it.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "../fast_copy/fixture.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/control/scheduler.h"
#include "yuzu_video_core/engines/fermi_2d.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/kepler_memory.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/maxwell_dma.h"

IModuleSettings* g_settings{};     // read by video_settings.cpp
IModuleNotification* g_notify{}; // read by vulkan_device.cpp

namespace {

unsigned failures{};
void Check(bool ok, const char* message) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", message);
    }
}

using Tegra::Control::ChannelState;

void ListWhileDeclaring() {
    // The scheduler only uses its GPU to run commands
    alignas(std::max_align_t) static std::byte no_gpu[64];
    Tegra::Control::Scheduler scheduler{reinterpret_cast<Tegra::GPU&>(no_gpu)};
    constexpr int32_t Count = 2000;
    std::atomic<bool> done{};
    std::jthread service([&] {
        for (int32_t id = Count; id > 0; --id) {
            scheduler.DeclareChannel(std::make_shared<ChannelState>(id));
        }
        done = true;
    });
    bool valid = true;
    size_t previous = 0;
    while (!done) {
        const std::vector<std::shared_ptr<ChannelState>> channels = scheduler.Channels();
        valid &= channels.size() >= previous && std::ranges::all_of(channels, [](const std::shared_ptr<ChannelState>& channel) {
            return channel != nullptr && channel->bind_id > 0 && channel->bind_id <= Count;
        });
        previous = channels.size();
    }
    service.join();
    Check(valid, "a list taken meanwhile holds whole channels");
    const std::vector<std::shared_ptr<ChannelState>> channels = scheduler.Channels();
    bool in_order = channels.size() == static_cast<size_t>(Count);
    for (size_t i = 0; i < channels.size(); ++i) {
        in_order &= channels[i]->bind_id == static_cast<int32_t>(i) + 1;
    }
    Check(in_order, "every channel is listed, sorted by id");
    Check(channels.size() > 6 && scheduler.FindChannel(7) == channels[6], "a channel is found by its id");
    Check(scheduler.FindChannel(Count + 1) == nullptr, "an unknown channel is not found");
}

struct CountingRasterizer final : TestRasterizer {
    int dispatches{};
    std::optional<uint64_t> indirect_address;
    void DispatchCompute(const VideoCommon::IR::ComputeCommand& command) override {
        ++dispatches;
        indirect_address = command.indirect_address;
    }
};

void ComputeLaunches() {
    CopyFixture fixture;
    CountingRasterizer rasterizer;
    Tegra::Engines::KeplerCompute engine{fixture.gpu};
    engine.BindRasterizer(&rasterizer);
    engine.regs.launch_desc_loc.address = static_cast<uint32_t>(CopyFixture::Source >> 8);
    const auto launch = [&](uint32_t bits) {
        const int before = rasterizer.dispatches;
        engine.CallMethod(KEPLER_COMPUTE_REG_INDEX(launch), bits, true);
        return rasterizer.dispatches - before;
    };
    Check(launch(1) == 0, "invalidating a launch description runs nothing");
    Check(launch(2) == 1, "scheduling runs it");
    Check(launch(3) == 1, "invalidating and scheduling runs it");
    Check(launch(0) == 0, "neither runs nothing");

    // The GPU wrote the size of the launch, and the game copies it into the description
    constexpr GPUVAddr Counts = CopyFixture::Destination;
    engine.current_dma_segment = Counts;
    engine.current_dirty = true;
    engine.CallMethod(KEPLER_COMPUTE_REG_INDEX(data_upload), 1, true);
    engine.regs.upload.line_length_in = 3 * sizeof(uint32_t);
    engine.regs.upload.line_count = 1;
    engine.regs.upload.dest.address_low =
        static_cast<uint32_t>(CopyFixture::Source) + LAUNCH_REG_INDEX(grid_dim_x) * sizeof(uint32_t);
    engine.CallMethod(KEPLER_COMPUTE_REG_INDEX(exec_upload), 1, true);
    Check(launch(1) == 0 && launch(2) == 1 && rasterizer.indirect_address == Counts,
          "an invalidation before the launch keeps the size the GPU wrote");
    Check(launch(2) == 1 && !rasterizer.indirect_address, "the next launch does not use it again");
}

} // namespace

int main() {
    ListWhileDeclaring();
    ComputeLaunches();
    if (failures == 0) {
        std::puts("GPU channel tests passed");
    }
    return failures == 0 ? 0 : 1;
}
