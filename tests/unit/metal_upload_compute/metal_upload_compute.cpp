// SPDX-License-Identifier: GPL-2.0-or-later
// The arguments of an indirect draw with emulated geometry are the same on the upload command
// buffer, ahead of the render pass, as in the command buffer of the draw. Runs on the GPU.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "module_common/log.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/metal_common/metal_memory_allocator.h"
#include "yuzu_video_core/renderer_metal/mtl_index_pass.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"

IModuleSettings* g_settings{};
IModuleNotification* g_notify{};

namespace {

using Commands = std::array<uint32_t, 11>;

Commands Prepare(Metal::Scheduler& scheduler, Metal::MemoryAllocator& allocator,
                 Metal::IndexPass& pass, uint32_t vertices, uint32_t instances, uint32_t capacity,
                 bool ahead) {
    using Metal::MemoryUsage;
    const Metal::Owned<MTL::Buffer> args = allocator.CreateBuffer(16, MemoryUsage::Upload);
    const Metal::Owned<MTL::Buffer> info = allocator.CreateBuffer(256, MemoryUsage::Upload);
    const Metal::Owned<MTL::Buffer> feedback = allocator.CreateBuffer(8, MemoryUsage::Download);
    const Metal::Owned<MTL::Buffer> result =
        allocator.CreateBuffer(sizeof(Commands), MemoryUsage::Download);
    if (!args || !info || !feedback || !result) {
        std::fprintf(stderr, "FAIL: buffers\n");
        std::exit(EXIT_FAILURE);
    }
    const std::array<uint32_t, 4> draw{vertices, instances, 0, 0};
    std::memcpy(args->contents(), draw.data(), sizeof(draw));
    std::memset(info->contents(), 0, 256);
    std::memset(feedback->contents(), 0, 8);
    std::memset(result->contents(), 0xFF, sizeof(Commands));

    constexpr uint32_t TRIANGLES = 4;
    const Metal::PatchedIndirect commands = pass.PrepareVtgIndirect(
        args.get(), 0, info.get(), 0, feedback.get(), 0, TRIANGLES, capacity, 3, 0xFFFF, ahead);
    if (!commands.valid) {
        std::fprintf(stderr, "FAIL: no commands\n");
        std::exit(EXIT_FAILURE);
    }
    scheduler.Record([src = commands.buffer, offset = commands.offset,
                      dst = result.get()](Metal::CommandContext& context) {
        Metal::BlitEncoder blit = context.RequestBlit();
        blit->copyFromBuffer(src, offset, dst, 0, sizeof(Commands));
    });
    scheduler.Finish();
    Commands out;
    std::memcpy(out.data(), result->contents(), sizeof(out));
    return out;
}

} // Anonymous namespace

int main() {
    std::fill(std::begin(Common::Log::g_classLevel), std::end(Common::Log::g_classLevel),
              LogLevel::Warning);
    if (!Metal::IsMetal4Supported()) {
        std::printf("SKIP: Metal 4 unavailable on this host\n");
        return EXIT_SUCCESS;
    }
    Metal::Device device(0);
    Metal::Scheduler scheduler(device);
    Metal::MemoryAllocator allocator(device);
    Metal::StagingBufferPool staging(device, allocator, scheduler);
    Metal::IndexPass pass(device, scheduler, staging);

    struct Case {
        uint32_t vertices, instances, capacity;
        Commands expected;
    };
    const std::array<Case, 3> cases{{
        {96, 2, 1024, {6, 1, 1, 2, 1, 1, 192, 1, 0, 0, 0}},
        // Only the instances that fit in the capacity are drawn
        {96, 5, 300, {9, 1, 1, 3, 1, 1, 288, 1, 0, 0, 0}},
        {0, 1, 1024, {0, 1, 1, 0, 1, 1, 0, 1, 0, 0, 0}},
    }};
    int failures = 0;
    for (const Case& test : cases) {
        for (const bool ahead : {false, true}) {
            const Commands got = Prepare(scheduler, allocator, pass, test.vertices, test.instances,
                                         test.capacity, ahead);
            if (got != test.expected) {
                ++failures;
                std::fprintf(stderr, "FAIL: %u vertices, %u instances, %s:", test.vertices,
                             test.instances, ahead ? "ahead" : "in order");
                for (const uint32_t word : got) {
                    std::fprintf(stderr, " %u", word);
                }
                std::fprintf(stderr, "\n");
            }
        }
    }
    if (failures != 0) {
        return EXIT_FAILURE;
    }
    std::printf("Metal upload compute tests: all passed\n");
    return EXIT_SUCCESS;
}
