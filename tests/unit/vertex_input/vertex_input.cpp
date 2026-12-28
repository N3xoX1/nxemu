// SPDX-License-Identifier: GPL-2.0-or-later
// Real state blocks, format conversion and unchanged production method bodies.
// Only command recording and the host device are replaced; no GPU timing is claimed.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <boost/container/static_vector.hpp>
#include <vulkan/vulkan.h>
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/renderer_vulkan/graphics_dynamic_states.h"
#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"
#include "yuzu_video_core/renderer_vulkan/vertex_input_mapping.h"

using Vulkan::VertexInputMapping;
using boost::container::static_vector;
using Maxwell = Tegra::Engines::Maxwell3D::Regs;
namespace Dirty = Vulkan::Dirty;
namespace IR = VideoCommon::IR;
using Bindings = boost::container::static_vector<VkVertexInputBindingDescription2EXT, 32>;
using Attributes = boost::container::static_vector<VkVertexInputAttributeDescription2EXT, 32>;
void Require(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
struct Device {
    bool dynamic{true};
    uint32_t attributes{32}, bindings{32};
    bool depth_bounds{true};
    bool IsExtVertexInputDynamicStateSupported() const { return dynamic; }
    uint32_t GetMaxVertexInputAttributes() const { return attributes; }
    uint32_t GetMaxVertexInputBindings() const { return bindings; }
    bool MustEmulateScaledFormats() const { return false; }
    bool CanUseDepthBoundsDynamicState() const { return depth_bounds; }
    VkFormat GetSupportedFormat(VkFormat format, uint32_t, int) const { return format; }
};
namespace MaxwellToVK {
enum FormatType { Buffer };
// Invalid formats must fail, even in Release builds.
#undef ASSERT_MSG
#define ASSERT_MSG(condition, ...) Require(condition, "invalid format")
#undef UNIMPLEMENTED_MSG
#define UNIMPLEMENTED_MSG(...) Require(false, "unimplemented format")
#include "format.inc"
}
struct BufferCacheRuntime {
    bool track_vertex_input_strides{true};
    uint32_t known_vertex_input_strides{};
    std::array<uint32_t, 32> vertex_input_strides{};
    void NotifyVertexBufferStride(uint32_t index, uint32_t stride,
                                 Tegra::Engines::Maxwell3D::DirtyState::Flags& dirty) noexcept;
};
#include "notify.inc"
struct Capture {
    Bindings bindings;
    Attributes attributes;
    uint64_t commands{};
};
namespace vk {
struct CommandBuffer {
    Capture* capture;
    template <typename BindingList, typename AttributeList>
    void SetVertexInputEXT(const BindingList& bindings, const AttributeList& attributes) {
        capture->bindings.assign(bindings.begin(), bindings.end());
        capture->attributes.assign(attributes.begin(), attributes.end());
        ++capture->commands;
    }
};
}
struct Scheduler {
    Capture capture;
    template<class F>
    void Record(F callback) { callback(vk::CommandBuffer{&capture}); }
};
struct Engine {
    Tegra::Engines::Maxwell3D::DirtyState dirty{};
};
struct RasterizerVulkan {
    Device device;
    Engine engine;
    Engine* maxwell3d{&engine};
    BufferCacheRuntime buffer_cache_runtime;
    Scheduler scheduler;
    std::array<VkFormat, 512> vertex_format_cache{};
    IR::VertexInputBlock input{};
    IR::VertexBuffersBlock buffers{};
    void RefreshVertexInput(const IR::VertexInputBlock& input,
                            const IR::VertexBuffersBlock& buffers);
};
#include "update.inc"

void Layout(RasterizerVulkan& f, uint32_t count, bool shared = false) {
    for (uint32_t i = 0; i < 32; ++i) {
        IR::VertexInputBlock::Attribute& a = f.input.attributes[i];
        a = {};
        if (i < count) {
            a.enable = 1;
            a.buffer = static_cast<uint8_t>(shared ? 31 : i);
            a.numeric = IR::VertexNumeric::Float;
            a.layout = IR::VertexLayout::R32G32B32A32;
            a.offset = static_cast<uint16_t>(i * 16);
        }
        f.buffers.buffers[i].stride = 64;
    }
    f.engine.dirty.flags.set(Dirty::VertexInput);
}

void Check() {
    auto owned = std::make_unique<RasterizerVulkan>();
    auto& f = *owned;
    const auto draw = [&f] {
        Require(f.engine.dirty.flags[Dirty::VertexInput], "the caller saw a change");
        f.RefreshVertexInput(f.input, f.buffers);
        Require(!f.engine.dirty.flags[Dirty::VertexInput], "the change is recorded");
    };
    Layout(f, 32);
    f.engine.dirty.flags.set();
    draw();
    Require(f.scheduler.capture.attributes.size() == 32, "initial state includes attribute 31");
    Require(f.engine.dirty.flags[Dirty::Scissors], "unrelated flags preserved");
    f.input.attributes[0].offset = 12;
    f.engine.dirty.flags.set(Dirty::VertexInput);
    draw();
    Require(f.scheduler.capture.attributes.size() == 32 &&
            f.scheduler.capture.attributes[0].offset == 12, "attribute 0 update preserves full state");
    f.input.attributes[31].offset = 20;
    f.engine.dirty.flags.set(Dirty::VertexInput);
    draw();
    Require(f.scheduler.capture.attributes.back().offset == 20, "highest attribute updated");
    f.input.instanced_mask = 1U << 31;
    f.input.divisors[31] = 7;
    f.engine.dirty.flags.set(Dirty::VertexInput);
    draw();
    Require(f.scheduler.capture.attributes.size() == 32 &&
            f.scheduler.capture.bindings.back().divisor == 7 &&
            f.scheduler.capture.bindings.back().inputRate == VK_VERTEX_INPUT_RATE_INSTANCE,
            "binding-only update preserves attributes and updates divisor");
    f.buffers.buffers[31].stride = 80;
    f.buffer_cache_runtime.NotifyVertexBufferStride(31, 80, f.engine.dirty.flags);
    draw();
    Require(f.scheduler.capture.bindings.back().stride == 80, "stride-only refresh");
    Layout(f, 4, true);
    draw();
    Require(f.scheduler.capture.attributes.size() == 4 &&
            f.scheduler.capture.bindings.size() == 1 &&
            f.scheduler.capture.bindings[0].binding == 31, "shared sparse binding 31");
    Layout(f, 0);
    draw();
    Require(f.scheduler.capture.attributes.empty() && f.scheduler.capture.bindings.empty(),
            "all-constant layout removes previous state");
    // Invalidations (new command buffer / channel) must rebuild the whole state.
    Layout(f, 8);
    draw();
    f.engine.dirty.flags.set(Dirty::VertexInput);
    draw();
    Require(f.scheduler.capture.attributes.size() == 8, "command buffer invalidation");
    Layout(f, 2);
    draw();
    Require(f.scheduler.capture.attributes.size() == 2, "new channel layout");
}

void StridesAndPolicy() {
    BufferCacheRuntime runtime;
    Tegra::Engines::Maxwell3D::DirtyState::Flags dirty;
    runtime.NotifyVertexBufferStride(31, 0, dirty);
    Require(dirty[Dirty::VertexInput], "initial zero stride is known");
    dirty.reset(Dirty::VertexInput);
    runtime.NotifyVertexBufferStride(31, 0, dirty);
    Require(!dirty[Dirty::VertexInput], "rebasing unchanged stride records nothing");
    runtime.NotifyVertexBufferStride(31, 64, dirty);
    Require(dirty[Dirty::VertexInput], "stride change invalidates vertex input");
    dirty.reset(Dirty::VertexInput);
    runtime.track_vertex_input_strides = false;
    runtime.NotifyVertexBufferStride(0, 32, dirty);
    Require(!dirty[Dirty::VertexInput], "extended dynamic state needs no tracking");
    for (bool extension : {false, true}) {
        for (uint32_t attrs : {16U, 31U, 32U, 64U}) {
            for (uint32_t bindings : {16U, 31U, 32U, 64U}) {
                Device device{extension, attrs, bindings};
                Require(Vulkan::SupportsDirectVertexInput(device) ==
                        (extension && attrs >= 32 && bindings >= 32), "capability matrix");
            }
        }
    }
}

void PipelineStates() {
    for (bool extended : {false, true}) {
        for (bool dynamic : {false, true}) {
            for (bool depth : {false, true}) {
                VideoCommon::FixedPipelineState state{};
                state.extended_dynamic_state.Assign(extended);
                state.extended_dynamic_state_2.Assign(extended);
                state.extended_dynamic_state_2_extra.Assign(extended);
                state.extended_dynamic_state_3_blend.Assign(extended);
                state.extended_dynamic_state_3_enables.Assign(extended);
                state.dynamic_vertex_input.Assign(dynamic);
                const auto dynamic_states = Vulkan::BuildGraphicsDynamicStates(state, depth, extended, depth, depth);
                Require(std::count(dynamic_states.begin(), dynamic_states.end(),
                                   VK_DYNAMIC_STATE_VERTEX_INPUT_EXT) == (dynamic ? 1 : 0),
                        "vertex input declaration independent of extended state");
                Require(std::count(dynamic_states.begin(), dynamic_states.end(),
                                   VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE_EXT) ==
                        (extended ? 1 : 0), "dynamic stride declaration");
                Require(std::count(dynamic_states.begin(), dynamic_states.end(),
                                   VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT) ==
                        (extended && depth ? 1 : 0), "dynamic depth clip declaration");
                Require(std::count(dynamic_states.begin(), dynamic_states.end(),
                                   VK_DYNAMIC_STATE_COVERAGE_MODULATION_MODE_NV) ==
                        (extended && depth ? 1 : 0), "dynamic coverage modulation declaration");
            }
        }
    }
}

int main() {
    Check();
    StridesAndPolicy();
    PipelineStates();
    std::puts("PASS: vertex input regressions and capability matrix");
}
