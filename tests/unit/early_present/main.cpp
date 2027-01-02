// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <memory>
#include <optional>
#include <vector>

#include "core/frame_lead.h"
#include "core/hle/service/nvdrv/devices/nvdisp_disp0.h"
#include "core/hle/service/nvnflinger/hardware_composer.h"
#include "core/hle/service/nvnflinger/ui/graphic_buffer.h"

// The compositor of the emulator with the frames that FrameLead picks: every frame of the game has to
// reach the display once, in order.

using Core::FrameLead;
using namespace Service;
using Nvidia::Devices::nvdisp_disp0;

namespace {

int failures = 0;

void Check(bool condition, const char* what, double value) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s (%g)\n", what, value);
        ++failures;
    }
}

constexpr int64_t MS = 1'000'000;
constexpr int64_t PERIOD = 16'666'667;
constexpr int32_t CONSUMER = 7;

struct Scene {
    std::shared_ptr<android::BufferItemConsumer> consumer =
        std::make_shared<android::BufferItemConsumer>();
    Nvnflinger::Display display{0};
    Nvnflinger::HardwareComposer composer;
    nvdisp_disp0 nvdisp;
    uint32_t last_queued = 0;

    Scene() {
        display.stack.layers.push_back(std::make_shared<Nvnflinger::Layer>(consumer, CONSUMER));
    }

    void Queue(int32_t swap_interval = 1) {
        android::BufferItem item{};
        item.graphic_buffer = std::make_shared<android::GraphicBuffer>(++last_queued);
        item.frame_number = last_queued;
        item.swap_interval = swap_interval;
        consumer->queue.push_back(std::move(item));
    }

    void Refresh() {
        float speed_scale;
        composer.ComposeLocked(&speed_scale, display, nvdisp,
                               composer.NeedsFramebufferUpdate(display));
    }

    bool ShowEarly(int32_t depth) {
        if (!composer.HasEarlyFrame(display, depth)) {
            return false;
        }
        composer.ShowEarlyLocked(display, nvdisp, depth);
        return true;
    }
};

/// The steps of Conductor for a game with `ahead` more frames in its queue. The frame that comes at
/// refresh `slow` is a whole refresh late. Returns the depth that was used last.
int32_t Play(Scene& scene, int seconds, int interval, int ahead, int64_t reserve, int slow) {
    FrameLead lead;
    const int64_t period = interval * PERIOD;
    int32_t depth = 0;
    for (int i = 0; i <= ahead; i++) {
        scene.Queue(interval);
    }
    for (int n = 1; n <= seconds * 60 / interval; n++) {
        const int64_t refresh = 1000 * MS + n * period;
        scene.Refresh();
        if (n == slow + 1) {
            // The one that did not come in time
            scene.Queue(interval);
        }
        const std::optional<Nvnflinger::ShownFrame> shown =
            scene.composer.GetShownFrame(scene.display);
        if (!shown) {
            continue;
        }
        const std::optional<FrameLead::EarlyFrame> early = lead.OnRefresh(
            refresh, period, shown->consumer_id, shown->frame_number, true, reserve);
        if (early && early->depth > 1) {
            scene.ShowEarly(1);
        }
        if (n != slow) {
            scene.Queue(interval);
            lead.OnFrameReady(refresh + 2 * MS, CONSUMER, scene.last_queued);
        }
        if (early) {
            scene.ShowEarly(early->depth);
            depth = early->depth;
        }
    }
    return depth;
}

void CheckAllShown(const Scene& scene, const char* what) {
    int wrong = scene.nvdisp.shown.size() < 1000;
    for (std::size_t i = 0; i < scene.nvdisp.shown.size(); i++) {
        wrong += scene.nvdisp.shown[i] != i + 1;
    }
    Check(wrong == 0, what, wrong);
}

} // namespace

int main() {
    for (const int interval : {1, 2}) {
        for (const int64_t reserve : {int64_t{0}, FrameLead::ONE_PICTURE_NS}) {
            for (const int ahead : {0, 1}) {
                for (const int slow : {-1, 2000 / interval}) {
                    Scene scene;
                    const int32_t depth = Play(scene, 80, interval, ahead, reserve, slow);
                    CheckAllShown(scene, "each frame is shown once, in order");
                    // The game makes up for a late frame, which leaves one more in its queue
                    const int expected = (ahead + (slow > 0) > 0 ? 2 : 1) -
                                         (interval == 1 && reserve != 0 ? 1 : 0);
                    Check(depth == expected, "the frame that is shown early", depth);
                }
            }
        }
    }
    {
        // The second frame is asked for while the first one was never shown
        Scene scene;
        scene.Queue();
        scene.Refresh();
        scene.Queue();
        scene.Queue();
        Check(scene.ShowEarly(2) && scene.nvdisp.shown.back() == 2, "the first one comes first",
              scene.nvdisp.shown.back());
        Check(scene.ShowEarly(2) && scene.nvdisp.shown.back() == 3, "then the second one",
              scene.nvdisp.shown.back());
        Check(!scene.ShowEarly(2), "and each one once", scene.nvdisp.shown.back());
        scene.Refresh();
        scene.Refresh();
        Check(scene.nvdisp.shown.size() == 3, "the refresh does not show them again",
              static_cast<double>(scene.nvdisp.shown.size()));
        Check(scene.nvdisp.steps == 3, "the game gets one step for each", scene.nvdisp.steps);
    }
    for (int peeks = 0; peeks < 4; peeks++) {
        // The game empties its queue at any time
        Scene scene;
        scene.Queue();
        scene.Refresh();
        scene.Queue();
        scene.Queue();
        scene.consumer->peeks_left = peeks;
        scene.ShowEarly(2);
        scene.Refresh();
        Check(scene.nvdisp.shown.size() <= 2, "no frame that is gone is shown", peeks);
    }
    {
        // The GPU thread reads the buffer later, when the queue may be empty
        Scene scene;
        scene.Queue();
        scene.Refresh();
        scene.Queue();
        const std::weak_ptr<android::GraphicBuffer> buffer =
            scene.consumer->queue.front().graphic_buffer;
        scene.ShowEarly(1);
        scene.consumer->queue.clear();
        Check(!buffer.expired(), "the buffer of an early frame stays", 0);
        scene.Queue();
        scene.Refresh();
        Check(buffer.expired(), "until a later one is acquired", 0);
        Check(scene.nvdisp.shown.back() == 3, "which is shown", scene.nvdisp.shown.back());
    }
    if (failures == 0) {
        std::puts("early_present: all checks passed");
    }
    return failures != 0;
}
