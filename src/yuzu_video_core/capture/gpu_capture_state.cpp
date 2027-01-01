// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/capture/gpu_capture_state.h"

#include <cstring>
#include <type_traits>

#include "module_common/log.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dma_pusher.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/fermi_2d.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/kepler_memory.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/maxwell_dma.h"
#include "yuzu_video_core/engines/puller.h"
#include "yuzu_video_core/host1x/syncpoint_manager.h"
#include "yuzu_video_core/macro/macro.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/rasterizer_interface.h"

namespace VideoCapture {

namespace {

// Bumped when the payload layout or an engine register block changes size
constexpr uint32_t ChannelStateVersion = 1;

class Writer {
public:
    explicit Writer(std::vector<uint8_t>& out_) : out{out_} {}

    void Raw(const void* data, size_t size) {
        if (size == 0) {
            return;
        }
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        out.insert(out.end(), bytes, bytes + size);
    }
    template <typename T>
    void Value(const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        Raw(&value, sizeof(T));
    }
    /// Size-tagged block, so a reader can reject a block of another layout
    template <typename T>
    void Block(const T& value) {
        Value(static_cast<uint32_t>(sizeof(T)));
        Value(value);
    }

private:
    std::vector<uint8_t>& out;
};

class Reader {
public:
    explicit Reader(std::span<const uint8_t> data_) : data{data_} {}

    bool Raw(void* dst, size_t size) {
        if (failed || data.size() - pos < size) {
            failed = true;
            return false;
        }
        std::memcpy(dst, data.data() + pos, size);
        pos += size;
        return true;
    }
    template <typename T>
    bool Value(T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        return Raw(&value, sizeof(T));
    }
    template <typename T>
    bool Block(T& value) {
        uint32_t size = 0;
        if (!Value(size) || size != sizeof(T)) {
            failed = true;
            return false;
        }
        return Value(value);
    }
    bool Failed() const {
        return failed;
    }

private:
    std::span<const uint8_t> data;
    size_t pos = 0;
    bool failed = false;
};

} // namespace

void StateAccess::SaveChannel(Tegra::Control::ChannelState& channel, std::vector<uint8_t>& out) {
    Writer w{out};
    w.Value(ChannelStateVersion);

    // Maxwell 3D: the registers are the ones of the decode side, which is idle here
    Tegra::Engines::Maxwell3D& m3d = *channel.maxwell_3d;
    w.Block(m3d.front_regs);
    w.Block(m3d.shadow_state);
    w.Block(m3d.graphics.constant_buffers);
    w.Block(m3d.macro_positions);
    w.Value(static_cast<uint8_t>(m3d.execute_on ? 1 : 0));
    const std::unordered_map<uint32_t, std::vector<uint32_t>>& macro_code =
        m3d.macro_engine->uploaded_macro_code;
    w.Value(static_cast<uint32_t>(macro_code.size()));
    for (const auto& [method, code] : macro_code) {
        w.Value(method);
        w.Value(static_cast<uint32_t>(code.size()));
        w.Raw(code.data(), code.size() * sizeof(uint32_t));
    }

    w.Block(channel.fermi_2d->regs);
    w.Block(channel.kepler_compute->regs);
    w.Block(channel.maxwell_dma->regs);
    w.Block(channel.kepler_memory->regs);

    // Puller and subchannel bindings
    const Tegra::Engines::Puller& puller = channel.dma_pusher->puller;
    w.Block(puller.regs);
    w.Block(puller.bound_engines);
    w.Block(channel.dma_pusher->dma_state);
    w.Value(static_cast<uint8_t>(channel.dma_pusher->dma_increment_once ? 1 : 0));
}

bool StateAccess::LoadChannel(Tegra::Control::ChannelState& channel,
                              std::span<const uint8_t> data) {
    Reader r{data};
    uint32_t version = 0;
    if (!r.Value(version) || version != ChannelStateVersion) {
        LOG_ERROR(Render, "GPU capture: channel state version {} (expected {})", version,
                  ChannelStateVersion);
        return false;
    }

    Tegra::Engines::Maxwell3D& m3d = *channel.maxwell_3d;
    r.Block(m3d.regs);
    r.Block(m3d.shadow_state);
    r.Block(m3d.graphics.constant_buffers);
    r.Block(m3d.macro_positions);
    uint8_t execute_on = 1;
    r.Value(execute_on);
    m3d.execute_on = execute_on != 0;
    uint32_t macro_count = 0;
    r.Value(macro_count);
    for (uint32_t i = 0; i < macro_count && !r.Failed(); ++i) {
        uint32_t method = 0;
        uint32_t size = 0;
        if (!r.Value(method) || !r.Value(size)) {
            return false;
        }
        m3d.macro_engine->ClearCode(method);
        for (uint32_t j = 0; j < size; ++j) {
            uint32_t word;
            if (!r.Value(word)) {
                return false;
            }
            m3d.macro_engine->AddCode(method, word);
        }
    }
    m3d.front_regs = m3d.regs;
    // Both IR sides start again from the restored registers
    m3d.ir_dirty = VideoCommon::IR::AllUses;
    m3d.ir_decode->Reset();
    m3d.graphics.Reset();
    m3d.front_feedback = {};
    m3d.graphics.feedback = {};
    m3d.graphics.predicate = VideoCommon::IR::LowerPredicate(m3d.front_regs);
    m3d.upload_regs = m3d.front_regs.upload;
    for (size_t stage = 0; stage < m3d.front_uniforms.size(); ++stage) {
        for (size_t index = 0; index < m3d.front_uniforms[stage].size(); ++index) {
            const VideoCommon::IR::ConstantBuffer& buffer =
                m3d.graphics.constant_buffers[stage][index];
            m3d.front_uniforms[stage][index] =
                buffer.enabled ? Tegra::Engines::Maxwell3D::FrontUniform{buffer.address, buffer.size}
                               : Tegra::Engines::Maxwell3D::FrontUniform{};
        }
    }
    // Everything changed for the rasterizer
    m3d.graphics.dirty.SetAll();
    m3d.graphics.InvalidateBindingSignals();
    // The rasterizer keeps the uniform buffers and the predicate itself. A game may set them once
    // for all its frames.
    for (size_t stage = 0; stage < m3d.graphics.constant_buffers.size(); ++stage) {
        for (uint32_t slot = 0; slot < m3d.graphics.constant_buffers[stage].size(); ++slot) {
            const VideoCommon::IR::ConstantBuffer buffer = m3d.graphics.constant_buffers[stage][slot];
            m3d.ProcessCBBind(stage, slot, buffer.enabled, buffer.address, buffer.size);
        }
    }
    m3d.rasterizer->AccelerateConditionalRendering();

    r.Block(channel.fermi_2d->regs);
    r.Block(channel.kepler_compute->regs);
    r.Block(channel.maxwell_dma->regs);
    r.Block(channel.kepler_memory->regs);

    Tegra::Engines::Puller& puller = channel.dma_pusher->puller;
    r.Block(puller.regs);
    std::array<Tegra::EngineID, 8> bound{};
    r.Block(bound);
    r.Block(channel.dma_pusher->dma_state);
    uint8_t increment_once = 0;
    r.Value(increment_once);
    channel.dma_pusher->dma_increment_once = increment_once != 0;
    if (r.Failed()) {
        LOG_ERROR(Render, "GPU capture: channel state of another build (register block sizes)");
        return false;
    }
    for (uint32_t subchannel = 0; subchannel < bound.size(); ++subchannel) {
        if (static_cast<uint32_t>(bound[subchannel]) != 0) {
            puller.ProcessBindMethod(Tegra::Engines::Puller::MethodCall{
                0, static_cast<uint32_t>(bound[subchannel]), subchannel});
        }
    }
    return true;
}

void StateAccess::SaveSyncpoints(const Tegra::Host1x::SyncpointManager& syncpoints,
                                 std::vector<uint8_t>& out) {
    Writer w{out};
    const uint32_t count = static_cast<uint32_t>(syncpoints.syncpoints_guest.size());
    w.Value(count);
    for (const std::atomic<uint32_t>& value : syncpoints.syncpoints_guest) {
        w.Value(value.load(std::memory_order_acquire));
    }
    for (const std::atomic<uint32_t>& value : syncpoints.syncpoints_host) {
        w.Value(value.load(std::memory_order_acquire));
    }
    for (const std::atomic<uint32_t>& value : syncpoints.syncpoints_completed) {
        w.Value(value.load(std::memory_order_acquire));
    }
}

bool StateAccess::LoadSyncpoints(Tegra::Host1x::SyncpointManager& syncpoints,
                                 std::span<const uint8_t> data) {
    Reader r{data};
    uint32_t count = 0;
    if (!r.Value(count) || count != syncpoints.syncpoints_guest.size()) {
        return false;
    }
    const size_t legacy_size = sizeof(uint32_t) * (1 + 2 * count);
    if (data.size() != legacy_size && data.size() != legacy_size + sizeof(uint32_t) * count) {
        return false;
    }
    for (std::atomic<uint32_t>& value : syncpoints.syncpoints_guest) {
        uint32_t v = 0;
        r.Value(v);
        value.store(v, std::memory_order_release);
    }
    for (std::atomic<uint32_t>& value : syncpoints.syncpoints_host) {
        uint32_t v = 0;
        r.Value(v);
        value.store(v, std::memory_order_release);
    }
    for (size_t i = 0; i < count; ++i) {
        // Older captures only carried the host counter at this drained boundary.
        uint32_t v = syncpoints.syncpoints_host[i].load(std::memory_order_relaxed);
        if (data.size() != legacy_size) {
            r.Value(v);
        }
        syncpoints.syncpoints_completed[i].store(v, std::memory_order_release);
    }
    return !r.Failed();
}

} // namespace VideoCapture
