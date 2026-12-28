// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A game draws one mip level of a cube, then the emulator writes it back to guest memory. The image of that
// level has the layer spacing of the cube: it must reach each face, and stop before the end of the cube.

#include "../fast_copy/fixture.h"
#include "nxemu-video/video_settings.h"
#include "common/scratch_buffer.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/texture_cache/image_info.h"
#include "yuzu_video_core/texture_cache/util.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

VideoSettings videoSettings{};

int main() {
    using namespace VideoCommon;
    CopyFixture fixture;
    constexpr GPUVAddr base = CopyFixture::Source;
    constexpr int32_t levels = 8, faces = 6;
    ImageInfo cube;
    cube.format = VideoCore::Surface::PixelFormat::B10G11R11_FLOAT;
    cube.type = ImageType::e2D;
    cube.resources = {.levels = levels, .layers = faces};
    cube.size = {128, 128, 1};
    cube.block = {0, 2, 0};
    cube.layer_stride = CalculateLayerStride(cube);
    const uint32_t cube_bytes = cube.layer_stride * faces;
    const std::span<uint8_t> guest{fixture.physical.bytes.data() + base, cube_bytes};
    const LevelArray offsets = CalculateMipLevelOffsets(cube);
    Common::ScratchBuffer<uint8_t> scratch;

    for (int32_t level = 0; level < levels; ++level) {
        ImageInfo target = cube;
        target.resources.levels = 1;
        target.size = {128U >> level, 128U >> level, 1};
        target.block = MipBlockSize(cube, level);
        const uint32_t target_bytes = CalculateGuestSizeInBytes(target);
        if (offsets[level] + target_bytes > cube_bytes) {
            std::printf("FAIL: level %d ends %u bytes after the cube\n", level, offsets[level] + target_bytes - cube_bytes);
            return 1;
        }

        std::ranges::fill(guest, uint8_t{0xEE});
        const uint32_t texels = target.size.width * target.size.height;
        std::vector<uint32_t> drawn(texels * faces);
        for (uint32_t i = 0; i < drawn.size(); ++i) {
            drawn[i] = 0x01000000 * (i / texels + 1) + i % texels;
        }
        const std::span<const uint8_t> drawn_bytes{reinterpret_cast<const uint8_t*>(drawn.data()), drawn.size() * 4};
        SwizzleImage(fixture.gpu, base + offsets[level], target, FullDownloadCopies(target), drawn_bytes, scratch);

        // Read as the cube: this level holds what was drawn, the others did not change
        std::vector<uint8_t> whole(CalculateUnswizzledSizeBytes(cube));
        const auto copies = UnswizzleImage(fixture.gpu, base, cube, guest, whole);
        for (int32_t other = 0; other < levels; ++other) {
            const uint8_t* const data = whole.data() + copies[other].buffer_offset;
            if (other == level ? std::memcmp(data, drawn_bytes.data(), drawn_bytes.size()) != 0
                               : std::any_of(data, data + copies[other].buffer_size, [](uint8_t b) { return b != 0xEE; })) {
                std::printf("FAIL: level %d after drawing level %d\n", other, level);
                return 1;
            }
        }
        // Read back alone
        std::vector<uint8_t> alone(drawn_bytes.size());
        UnswizzleImage(fixture.gpu, base + offsets[level], target, guest.subspan(offsets[level], target_bytes), alone);
        if (std::memcmp(alone.data(), drawn_bytes.data(), alone.size()) != 0) {
            std::printf("FAIL: level %d read back alone\n", level);
            return 1;
        }
    }
    std::puts("PASS: array mip footprint");
    return 0;
}
