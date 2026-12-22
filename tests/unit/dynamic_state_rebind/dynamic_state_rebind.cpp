// Some Qualcomm drivers lose dynamic state when the pipeline changes: the next draw must record it again.
#include <cstdio>

#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"

namespace
{

int failures = 0;

void Check(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAILED: %s\n", what);
        ++failures;
    }
}

// What a draw does with stencil reference 1, write mask 2 and compare mask 3
bool TouchStencil(Vulkan::StateTracker & tracker)
{
    if (!tracker.TouchStencilProperties())
    {
        return false;
    }
    const bool changed = tracker.CheckStencilReferenceFront(1) | tracker.CheckStencilReferenceBack(1) |
                         tracker.CheckStencilWriteMaskFront(2) | tracker.CheckStencilWriteMaskBack(2) |
                         tracker.CheckStencilCompareMaskFront(3) | tracker.CheckStencilCompareMaskBack(3);
    tracker.ClearStencilReset();
    return changed;
}

struct Touched
{
    bool viewports, scissors, depth_bias, blend_constants, depth_bounds, line_width, stencil;
};

Touched TouchAll(Vulkan::StateTracker & tracker)
{
    return {tracker.TouchViewports(), tracker.TouchScissors(), tracker.TouchDepthBias(), tracker.TouchBlendConstants(),
            tracker.TouchDepthBounds(), tracker.TouchLineWidth(), TouchStencil(tracker)};
}

} // namespace

int main()
{
    Vulkan::StateTracker tracker;
    tracker.InvalidateCommandBufferState();
    TouchAll(tracker);

    const Touched clean = TouchAll(tracker);
    Check(!clean.viewports && !clean.scissors && !clean.depth_bias && !clean.blend_constants && !clean.depth_bounds &&
              !clean.line_width && !clean.stencil,
          "a second draw records nothing");

    tracker.InvalidateDynamicState();
    Check(tracker.HasDynamicChanges(), "the next draw checks its dynamic state");
    const Touched again = TouchAll(tracker);
    Check(again.viewports && again.scissors && again.depth_bias && again.blend_constants && again.depth_bounds &&
              again.line_width,
          "viewport, scissor, depth and blend state are recorded again");
    Check(again.stencil, "unchanged stencil values are recorded again");
    Check(!TouchAll(tracker).stencil, "and only once");

    if (failures == 0)
    {
        std::puts("dynamic state rebind tests passed");
    }
    return failures == 0 ? 0 : 1;
}
