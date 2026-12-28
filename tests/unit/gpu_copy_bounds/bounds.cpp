// SPDX-License-Identifier: GPL-2.0-or-later
// - swizzle: tiled copies against a texel by texel model of block linear memory, from any slice of
//   a volume, with lines that go on in the next slices and rows wider than the surface.
// - dma: the same through the DMA engine, with the layer of the surface and negative pitches.
// - blit: software blits that are mirrored, empty or past the last line of their surface.
// - syncpoints: ids past the table.
// - texture buffers: a stage with more of them than the cache has bindings is refused.
// - present: corners of the screen for each transform of a framebuffer.
// An optional argument runs only the section of that name.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "../fast_copy/fixture.h"
#include "nxemu-video/video_settings.h"

VideoSettings videoSettings{};
#include "yuzu_video_core/buffer_cache/buffer_cache_base.h"
#include "yuzu_video_core/engines/maxwell_dma.h"
#include "yuzu_video_core/engines/sw_blitter/blitter.h"
#include "yuzu_video_core/framebuffer_config.h"
#include "yuzu_video_core/host1x/syncpoint_manager.h"
#include "yuzu_video_core/textures/decoders.h"

namespace {
using Tegra::Engines::Fermi2D;
using Tegra::Engines::MaxwellDMA;

unsigned failures{};
void Check(bool ok, const std::string& label) {
    if (!ok && ++failures <= 30) {
        std::printf("FAIL: %s\n", label.c_str());
    }
}

struct Tiled {
    uint32_t bpp, width, height, depth, block_height, block_depth;

    size_t Size() const {
        return Tegra::Texture::CalculateSize(true, bpp, width, height, depth, block_height,
                                             block_depth);
    }
    uint32_t RowBytes() const {
        return (width * bpp + 63) / 64 * 64;
    }
    /// Address of a byte, from the description of block linear memory in the TRM
    size_t Address(uint32_t x_bytes, uint32_t y, uint32_t z) const {
        const size_t gob_rows{size_t{1} << block_height}, gob_slices{size_t{1} << block_depth};
        const size_t block_size{512 * gob_rows * gob_slices};
        const size_t blocks_x{RowBytes() / 64};
        const size_t blocks_y{(height + 8 * gob_rows - 1) / (8 * gob_rows)};
        const size_t block{(z / gob_slices * blocks_y + y / (8 * gob_rows)) * blocks_x +
                           x_bytes / 64};
        const size_t gob{z % gob_slices * gob_rows + y / 8 % gob_rows};
        const uint32_t x{x_bytes % 64}, line{y % 8};
        return block * block_size + gob * 512 + x / 32 * 256 + line / 2 * 64 + x % 32 / 16 * 32 +
               line % 2 * 16 + x % 16;
    }
};

struct Rect {
    uint32_t x, y, z, extent_x, lines, pitch;
};

/// Calls func(tiled address, linear address) for each byte of the lines the surface has
template <typename Func>
void ForEachByte(const Tiled& t, const Rect& r, Func&& func) {
    uint32_t y{r.y}, z{r.z};
    for (uint32_t line = 0; line < r.lines; ++line, ++y) {
        if (y >= t.height) {
            y = r.y;
            ++z;
        }
        if (y >= t.height || z >= t.depth) {
            return;
        }
        for (uint32_t column = 0; column < r.extent_x * t.bpp; ++column) {
            const uint32_t x{r.x * t.bpp + column};
            if (x < t.RowBytes()) {
                func(t.Address(x, y, z), size_t{line} * r.pitch + column);
            }
        }
    }
}

std::vector<uint8_t> Pattern(size_t size, uint32_t seed) {
    std::vector<uint8_t> data(size);
    for (size_t i = 0; i < size; ++i) {
        data[i] = static_cast<uint8_t>((i * 2654435761U + seed) >> 13);
    }
    return data;
}

void Swizzle() {
    std::mt19937 rng{7};
    // Room on both sides, to see what is written out of the buffers without a crash
    constexpr size_t margin{1 << 20};
    for (int round = 0; round < 3000; ++round) {
        Tiled t{};
        t.bpp = std::array{1U, 2U, 4U, 8U, 16U}[rng() % 5];
        t.width = 1 + rng() % 70;
        t.height = 1 + rng() % 40;
        t.depth = 1 + rng() % 6;
        t.block_height = rng() % 3;
        t.block_depth = rng() % 3;
        Rect r{};
        r.x = rng() % (t.width + 2);
        r.y = rng() % (t.height + 1);
        r.z = rng() % (t.depth + 1);
        r.extent_x = 1 + rng() % (t.width + 8);
        r.lines = 1 + rng() % (2 * t.height + 4);
        r.pitch = r.extent_x * t.bpp + rng() % 32;
        const std::string name{"round " + std::to_string(round)};
        const size_t linear_size{size_t{r.pitch} * r.lines};

        const std::vector<uint8_t> tiled{Pattern(t.Size(), 1)}, linear{Pattern(linear_size, 2)};
        std::vector<uint8_t> expected(margin + linear_size + margin, 0xA5);
        std::vector<uint8_t> result{expected};
        ForEachByte(t, r, [&](size_t from, size_t to) { expected[margin + to] = tiled[from]; });
        std::vector<uint8_t> padded_tiled(margin + tiled.size() + margin, 0x5A);
        std::ranges::copy(tiled, padded_tiled.begin() + margin);
        Tegra::Texture::UnswizzleSubrect(
            std::span{result}.subspan(margin), std::span<const uint8_t>{padded_tiled}.subspan(margin),
            t.bpp, t.width, t.height, t.depth, r.x, r.y, r.extent_x, r.lines, t.block_height,
            t.block_depth, r.pitch, r.z);
        Check(result == expected, name + ": from tiled");

        std::vector<uint8_t> expected_tiled{padded_tiled};
        ForEachByte(t, r, [&](size_t to, size_t from) {
            expected_tiled[margin + to] = linear[from];
        });
        std::vector<uint8_t> padded_linear(margin + linear.size() + margin, 0x5A);
        std::ranges::copy(linear, padded_linear.begin() + margin);
        Tegra::Texture::SwizzleSubrect(
            std::span{padded_tiled}.subspan(margin),
            std::span<const uint8_t>{padded_linear}.subspan(margin), t.bpp, t.width, t.height, t.depth,
            r.x, r.y, r.extent_x, r.lines, t.block_height, t.block_depth, r.pitch, r.z);
        Check(padded_tiled == expected_tiled, name + ": to tiled");
    }
    Check(Tegra::Texture::CalculateSize(true, 16, 16384, 16384, 4, 4, 0) == (size_t{1} << 34),
          "size of a tiled surface past 4 GiB");
    Check(Tegra::Texture::CalculateSize(false, 16, 16384, 16384, 4, 0, 0) == (size_t{1} << 34),
          "size of a linear surface past 4 GiB");
}

struct Transfer {
    bool from_tiled;
    int32_t pitch;
    uint64_t linear_address;
};

void LaunchDma(MaxwellDMA& engine, const Tiled& t, const Rect& r, const Transfer& transfer) {
    const auto call{[&](uint32_t offset, uint32_t value) { engine.CallMethod(offset / 4, value, true); }};
    Tegra::DMA::Parameters p{};
    p.width = t.width * t.bpp;
    p.height = t.height;
    p.depth = t.depth;
    p.layer = r.z;
    p.block_size.height.Assign(t.block_height);
    p.block_size.depth.Assign(t.block_depth);
    p.origin.x.Assign(static_cast<uint16_t>(r.x * t.bpp));
    p.origin.y.Assign(static_cast<uint16_t>(r.y));
    const auto words{std::bit_cast<std::array<uint32_t, 6>>(p)};
    for (uint32_t i = 0; i < words.size(); ++i) {
        call((transfer.from_tiled ? 0x728 : 0x70C) + i * 4, words[i]);
    }
    const uint64_t tiled{transfer.from_tiled ? CopyFixture::Source : CopyFixture::Destination};
    const uint64_t in{transfer.from_tiled ? tiled : transfer.linear_address};
    const uint64_t out{transfer.from_tiled ? transfer.linear_address : tiled};
    call(0x400, static_cast<uint32_t>(in >> 32));
    call(0x404, static_cast<uint32_t>(in));
    call(0x408, static_cast<uint32_t>(out >> 32));
    call(0x40C, static_cast<uint32_t>(out));
    call(0x410, static_cast<uint32_t>(transfer.pitch));
    call(0x414, static_cast<uint32_t>(transfer.pitch));
    call(0x418, r.extent_x * t.bpp);
    call(0x41C, r.lines);
    using Launch = MaxwellDMA::LaunchDMA;
    Launch launch{};
    launch.multi_line_enable.Assign(1);
    launch.data_transfer_type.Assign(Launch::DataTransferType::NON_PIPELINED);
    launch.src_memory_layout.Assign(transfer.from_tiled ? Launch::MemoryLayout::BLOCKLINEAR
                                                        : Launch::MemoryLayout::PITCH);
    launch.dst_memory_layout.Assign(transfer.from_tiled ? Launch::MemoryLayout::PITCH
                                                        : Launch::MemoryLayout::BLOCKLINEAR);
    call(0x300, std::bit_cast<uint32_t>(launch));
}

void Dma() {
    const auto fixture{std::make_unique<CopyFixture>()};
    CopyFixture& f{*fixture};
    MaxwellDMA engine{f.gpu};
    engine.BindRasterizer(&f.rasterizer);
    std::mt19937 rng{11};
    constexpr size_t region{1 << 20};
    for (int round = 0; round < 1500; ++round) {
        Tiled t{};
        t.bpp = std::array{1U, 4U, 16U}[rng() % 3];
        t.width = 4 + rng() % 60;
        t.height = 8 + rng() % 32;
        t.depth = 1 + rng() % 5;
        t.block_height = rng() % 3;
        t.block_depth = rng() % 3;
        Rect r{};
        r.x = rng() % 3;
        r.y = rng() % 6;
        r.z = rng() % t.depth;
        r.extent_x = t.width - r.x;
        r.lines = 1 + rng() % (2 * t.height);
        r.pitch = r.extent_x * t.bpp;
        const bool from_tiled{(rng() & 1) != 0}, negative{(rng() & 1) != 0};
        const uint32_t pitch{r.pitch + rng() % 3 * 16};
        const uint64_t linear_base{(from_tiled ? CopyFixture::Destination : CopyFixture::Source) +
                              region / 2};
        const Transfer transfer{from_tiled,
                                negative ? -static_cast<int32_t>(pitch) : static_cast<int32_t>(pitch),
                                linear_base};
        uint8_t* const source{f.physical.bytes.data() + CopyFixture::Source};
        uint8_t* const destination{f.physical.bytes.data() + CopyFixture::Destination};
        const std::vector<uint8_t> input{Pattern(region, static_cast<uint32_t>(round))};
        std::ranges::copy(input, source);
        std::fill_n(destination, region, uint8_t{0xA5});
        std::vector<uint8_t> expected(region, 0xA5);
        ForEachByte(t, r, [&](size_t tiled, size_t linear) {
            const int64_t line{static_cast<int64_t>(linear / r.pitch)};
            const size_t address{static_cast<size_t>(int64_t{region / 2} + line * transfer.pitch) +
                                 linear % r.pitch};
            if (from_tiled) {
                expected[address] = input[tiled];
            } else {
                expected[tiled] = input[address];
            }
        });
        LaunchDma(engine, t, r, transfer);
        f.gpu.FlushCaching();
        Check(std::equal(expected.begin(), expected.end(), destination),
              "round " + std::to_string(round) + (from_tiled ? ": from tiled" : ": to tiled") +
                  (negative ? " with a negative pitch" : "") + " layer " + std::to_string(r.z));
    }
}

void Blit() {
    const auto fixture{std::make_unique<CopyFixture>()};
    CopyFixture& f{*fixture};
    Tegra::Engines::Blitter::SoftwareBlitEngine blitter{f.gpu};
    Fermi2D::Surface src{};
    src.format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
    src.linear = Fermi2D::MemoryLayout::Pitch;
    src.width = 16;
    src.height = 16;
    src.depth = 1;
    src.pitch = 64;
    src.addr_lower = CopyFixture::Source;
    Fermi2D::Surface dst{src};
    dst.addr_lower = CopyFixture::Destination;
    uint8_t* const input{f.physical.bytes.data() + CopyFixture::Source};
    uint8_t* const output{f.physical.bytes.data() + CopyFixture::Destination};
    const std::vector<uint8_t> data{Pattern(1 << 16, 3)};
    std::ranges::copy(data, input);

    struct Case {
        const char* name;
        std::array<int32_t, 4> to, from; // x0 y0 x1 y1
        size_t copied;               // Bytes written from the start of the destination
    };
    for (const Case& c : {
             Case{"whole surface", {0, 0, 16, 16}, {0, 0, 16, 16}, 1024},
             Case{"past the last line", {0, 0, 16, 24}, {0, 0, 16, 24}, 1536},
             Case{"empty destination", {4, 4, 4, 4}, {0, 0, 16, 16}, 0},
             Case{"empty source", {0, 0, 16, 16}, {3, 3, 3, 3}, 0},
             Case{"mirrored source", {0, 0, 16, 16}, {16, 0, 0, 16}, 0},
             Case{"mirrored destination", {0, 16, 16, 0}, {0, 0, 16, 16}, 0},
             Case{"negative destination", {-4, 0, 12, 16}, {0, 0, 16, 16}, 0},
             Case{"huge", {0, 0, 0x7FFFFFFF, 0x7FFFFFFF}, {0, 0, 16, 16}, 0},
         }) {
        std::fill_n(output, 1 << 16, uint8_t{0xA5});
        std::vector<uint8_t> expected(1 << 16, 0xA5);
        std::copy_n(data.begin(), c.copied, expected.begin());
        Fermi2D::Config config{
            .operation = Fermi2D::Operation::SrcCopy,
            .filter = Fermi2D::Filter::Point,
            .must_accelerate = false,
            .dst_x0 = c.to[0],
            .dst_y0 = c.to[1],
            .dst_x1 = c.to[2],
            .dst_y1 = c.to[3],
            .src_x0 = c.from[0],
            .src_y0 = c.from[1],
            .src_x1 = c.from[2],
            .src_y1 = c.from[3],
        };
        std::printf("blit: %s\n", c.name);
        std::fflush(stdout);
        try {
            (void)blitter.Blit(src, dst, config);
        } catch (const std::exception& e) {
            Check(false, std::string{"blit "} + c.name + " threw " + e.what());
        }
        f.gpu.FlushCaching();
        Check(std::equal(expected.begin(), expected.end(), output),
              std::string{"blit "} + c.name);
    }
}

void Syncpoints() {
    Tegra::Host1x::SyncpointManager manager;
    constexpr uint32_t last{191};
    manager.IncrementHost(last);
    Check(manager.GetHostSyncpointValue(last) == 1 && manager.IsReadyHost(last, 1),
          "the last syncpoint counts");
    for (const uint32_t id : {last + 1, 0x7FFFFFFFU, 0xFFFFFFFFU}) {
        const std::string name{"syncpoint " + std::to_string(id)};
        manager.IncrementGuest(id);
        manager.IncrementHost(id);
        Check(manager.GetGuestSyncpointValue(id) == 0 && manager.GetHostSyncpointValue(id) == 0,
              name + " doesn't count");
        Check(manager.IsReadyGuest(id, 5) && manager.IsReadyHost(id, 5),
              name + " makes no one wait");
        manager.WaitGuest(id, 5);
        manager.WaitHost(id, 5);
        unsigned calls{};
        manager.RegisterGuestAction(id, 5, [&] { ++calls; });
        manager.RegisterHostAction(id, 5, [&] { ++calls; });
        Check(calls == 2, name + " runs its actions at once");
        manager.DeregisterGuestAction(id, 1);
        manager.DeregisterHostAction(id, 1);
    }
}

void TextureBuffers() {
    for (const uint32_t textures : {0U, 1U, 31U, 32U, 33U, 0xFFFFFFFFU}) {
        for (const uint32_t images : {0U, 1U, 32U}) {
            Shader::Info info{};
            info.texture_buffer_descriptors.push_back({.count = textures});
            info.image_buffer_descriptors.push_back({.count = images});
            Check(VideoCommon::FitsTextureBufferLimit(info) == (uint64_t{textures} + images <= 32),
                  std::to_string(textures) + " texture buffers and " + std::to_string(images) +
                      " image buffers");
        }
    }
}

void Present() {
    using Flags = Service::android::BufferTransformFlags;
    // An image of 2x2 texels: A B / C D, sampled at the centre of each quarter of the screen
    const auto screen{[](Flags flags) {
        Tegra::FramebufferConfig config{};
        config.width = 2;
        config.height = 2;
        config.transform_flags = flags;
        const auto corners{
            Tegra::ScreenTexCoords(Tegra::NormalizeCrop(config, 2, 2), flags)};
        std::string image;
        for (const float y : {0.25f, 0.75f}) {
            for (const float x : {0.25f, 0.75f}) {
                std::array<float, 2> at{};
                for (size_t i = 0; i < 2; ++i) {
                    const float top{corners[0][i] * (1 - x) + corners[1][i] * x};
                    const float bottom{corners[2][i] * (1 - x) + corners[3][i] * x};
                    at[i] = top * (1 - y) + bottom * y;
                }
                image += static_cast<char>('A' + (at[1] < 0.5f ? 0 : 2) + (at[0] < 0.5f ? 0 : 1));
            }
        }
        return image;
    }};
    // NATIVE_WINDOW_TRANSFORM_*: the flips come first, then the clockwise quarter turn
    Check(screen(Flags::Unset) == "ABCD", "no transform: " + screen(Flags::Unset));
    Check(screen(Flags::FlipH) == "BADC", "horizontal flip: " + screen(Flags::FlipH));
    Check(screen(Flags::FlipV) == "CDAB", "vertical flip: " + screen(Flags::FlipV));
    Check(screen(Flags::Rotate90) == "CADB", "rotation by 90: " + screen(Flags::Rotate90));
    Check(screen(Flags::Rotate180) == "DCBA", "rotation by 180: " + screen(Flags::Rotate180));
    Check(screen(Flags::Rotate270) == "BDAC", "rotation by 270: " + screen(Flags::Rotate270));
}
} // Anonymous namespace

int main(int argc, char** argv) {
    const std::string_view only{argc > 1 ? argv[1] : ""};
    const std::array<std::pair<std::string_view, void (*)()>, 6> sections{{
        {"swizzle", Swizzle},
        {"dma", Dma},
        {"blit", Blit},
        {"syncpoints", Syncpoints},
        {"texture buffers", TextureBuffers},
        {"present", Present},
    }};
    for (const auto& [name, run] : sections) {
        if (only.empty() || only == name) {
            run();
        }
    }
    if (failures != 0) {
        std::printf("%u checks failed\n", failures);
        return 1;
    }
    std::puts("ok");
    return 0;
}
