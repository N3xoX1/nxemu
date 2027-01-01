// SPDX-License-Identifier: GPL-2.0-or-later
// GPU capture: saves and loads the engine state of a channel, so a capture can start in the
// middle of a game. See docs/gpu-capture.md.

#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace Tegra::Control {
struct ChannelState;
}
namespace Tegra::Host1x {
class SyncpointManager;
}

namespace VideoCapture {

/// Friend of the engines whose private state a snapshot needs. Every call needs the engines
/// idle: run them on the GPU thread after the pushed work (GPU::RunOnGpuThread).
class StateAccess {
public:
    /// Payload of a ChannelState record, after its bind id
    static void SaveChannel(Tegra::Control::ChannelState& channel, std::vector<uint8_t>& out);
    /// The channel has to be the bound one
    static bool LoadChannel(Tegra::Control::ChannelState& channel, std::span<const uint8_t> data);

    /// Payload of a SyncpointState record
    static void SaveSyncpoints(const Tegra::Host1x::SyncpointManager& syncpoints,
                               std::vector<uint8_t>& out);
    static bool LoadSyncpoints(Tegra::Host1x::SyncpointManager& syncpoints,
                               std::span<const uint8_t> data);
};

} // namespace VideoCapture
