// SPDX-License-Identifier: GPL-2.0-or-later
// The production Maxwell 3D draw methods, Host1x command decoder, VP9 range encoder and software
// blitter converters and the Vulkan quad table, driven without a renderer.

#include "../fast_copy/fixture.h"
#include "nxemu-module-spec/base.h"

#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <random>
#include <span>
#include <vector>

#include "yuzu_video_core/cdma_pusher.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/sw_blitter/converter.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/host1x/codecs/vp9.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/renderer_vulkan/draw_params.h"
#include "yuzu_video_core/renderer_vulkan/quad_index_table.h"

IModuleSettings* g_settings{}; // read by video_settings.cpp
IModuleNotification* g_notify{}; // read by vulkan_device.cpp

// Only some of the files are built with the sanitizer: the others grow a vector without telling it
#ifndef _MSC_VER
__attribute__((used, visibility("default")))
#endif
extern "C" const char* __asan_default_options();
extern "C" const char* __asan_default_options() {
    return "detect_container_overflow=0";
}

namespace {

void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

using Tegra::Engines::Maxwell3D;
using Regs = Maxwell3D::Regs;

struct DrawRecorder : TestRasterizer {
    struct Call {
        bool indexed;
        std::uint32_t first, count;
        bool inline_indices;
    };
    Maxwell3D* engine{};
    std::vector<Call> draws;

    void Draw(bool indexed, std::uint32_t) override {
        const auto& state = engine->draw_manager->GetDrawState();
        draws.push_back({indexed, indexed ? state.index_buffer.first : state.vertex_buffer.first,
                         indexed ? state.index_buffer.count : state.vertex_buffer.count,
                         !state.inline_index_draw_indexes.empty()});
    }
};

void TestInlineIndices() {
    CopyFixture fixture;
    DrawRecorder recorder;
    auto engine = std::make_unique<Maxwell3D>(fixture.gpu);
    engine->BindRasterizer(&recorder);
    recorder.engine = engine.get();

    const auto call = [&](std::size_t method, std::uint32_t argument) {
        engine->CallMethod(static_cast<std::uint32_t>(method), argument, true);
    };
    const auto begin = [&](Regs::Draw::InstanceId instance) {
        call(MAXWELL3D_REG_INDEX(draw.begin), static_cast<std::uint32_t>(Regs::PrimitiveTopology::Triangles)
                                                  | static_cast<std::uint32_t>(instance) << 26);
    };
    const auto end = [&] { call(MAXWELL3D_REG_INDEX(draw.end), 0); };

    // An indexed draw leaves its first index in the registers
    begin(Regs::Draw::InstanceId::First);
    call(MAXWELL3D_REG_INDEX(index_buffer.first), 100);
    call(MAXWELL3D_REG_INDEX(index_buffer.count), 6);
    end();
    begin(Regs::Draw::InstanceId::First);
    for (std::uint32_t index : {0u, 1u, 2u}) {
        call(MAXWELL3D_REG_INDEX(draw_inline_index), index);
    }
    end();
    // Instance id unchanged: draw.begin keeps the draw mode
    begin(Regs::Draw::InstanceId::Unchanged);
    call(MAXWELL3D_REG_INDEX(vertex_buffer.first), 7);
    call(MAXWELL3D_REG_INDEX(vertex_buffer.count), 9);
    end();
    begin(Regs::Draw::InstanceId::First);
    end();
    // Hands the queued methods to the draw manager
    engine->Publish();

    Check(recorder.draws.size() >= 3, "every draw reaches the rasterizer");
    Check(recorder.draws[0].indexed && recorder.draws[0].first == 100 && recorder.draws[0].count == 6,
          "an indexed draw starts at the register's first index");
    Check(recorder.draws[1].indexed && recorder.draws[1].inline_indices && recorder.draws[1].count == 3,
          "inline indices are drawn");
    Check(recorder.draws[1].first == 0, "inline indices start at 0, whatever the last indexed draw used");
    Check(!recorder.draws[2].indexed && recorder.draws[2].first == 7 && recorder.draws[2].count == 9,
          "the draw after inline indices is a plain vertex draw");
}

void TestCdmaBounds() {
    CopyFixture fixture;
    Tegra::Host1x::Host1x host1x{fixture.physical};
    // On the heap, so that the sanitizer sees a write past the object
    auto pusher = std::make_unique<Tegra::CDmaPusher>(host1x);
    const auto header = [](Tegra::ChSubmissionMode mode, std::uint32_t offset, std::uint32_t value) {
        Tegra::ChCommandHeader result{};
        result.value.Assign(value);
        result.method_offset.Assign(offset);
        result.submission_mode.Assign(mode);
        return result;
    };
    using Mode = Tegra::ChSubmissionMode;
    for (const Tegra::ChClassId id : {Tegra::ChClassId::NvDec, Tegra::ChClassId::GraphicsVic}) {
        const std::uint32_t class_id = static_cast<std::uint32_t>(id);
        Tegra::ChCommandHeaderList list;
        list.push_back(header(Mode::SetClass, 0, class_id << 6));
        list.push_back(header(Mode::Immediate, 0xFFF, 0xABC));
        // Reaches past the last register, where the sequence state of the pusher itself lives
        constexpr std::uint32_t registers = sizeof(Tegra::ThiRegisters) / sizeof(std::uint32_t);
        list.push_back(header(Mode::Incrementing, registers - 1, 0x100));
        for (std::uint32_t i = 0; i < 0x100; ++i) {
            list.push_back(Tegra::ChCommandHeader{.raw = 0xFFFFFFFF});
        }
        // The sequence ended where it should: this is a command again
        list.push_back(header(Mode::Mask, 0xFF0, 0xFFFF));
        for (std::uint32_t i = 0; i < 16; ++i) {
            list.push_back(Tegra::ChCommandHeader{.raw = 0});
        }
        list.push_back(header(Mode::SetClass, 0, class_id << 6));
        pusher->ProcessEntries(std::move(list));
    }

    // A register in range still works: increment syncpoint 5 at once
    Tegra::ChCommandHeaderList list;
    const std::uint32_t before = host1x.GetSyncpointManager().GetHostSyncpointValue(5);
    list.push_back(header(Mode::Immediate, static_cast<std::uint32_t>(Tegra::ThiMethod::IncSyncpt), 5));
    pusher->ProcessEntries(std::move(list));
    Check(host1x.GetSyncpointManager().GetHostSyncpointValue(5) == before + 1, "a valid method still runs");
}

// libvpx vpx_dsp/bitwriter.h, vpx_write
struct ReferenceWriter {
    std::vector<std::uint8_t> buffer;
    std::uint32_t low_value{};
    std::uint32_t range{255};
    std::int32_t count{-24};
    std::uint32_t carries{};

    void Write(bool bit, std::int32_t probability) {
        const std::uint32_t split = 1 + (((range - 1) * static_cast<std::uint32_t>(probability)) >> 8);
        std::uint32_t local_range = split;
        if (bit) {
            low_value += split;
            local_range = range - split;
        }
        std::int32_t shift = std::countl_zero(local_range) - 24;
        local_range <<= shift;
        count += shift;
        if (count >= 0) {
            const std::int32_t offset = shift - count;
            if ((low_value << (offset - 1)) & 0x80000000) {
                ++carries;
                std::size_t index = buffer.size() - 1;
                while (buffer[index] == 0xff) {
                    buffer[index--] = 0;
                }
                ++buffer[index];
            }
            buffer.push_back(static_cast<std::uint8_t>(low_value >> (24 - offset)));
            low_value <<= offset;
            shift = count;
            low_value &= 0xffffff;
            count -= 8;
        }
        low_value <<= shift;
        range = local_range;
    }
};

void TestVp9Carries() {
    std::mt19937 random(757);
    std::uint32_t carries = 0;
    for (int run = 0; run < 100; ++run) {
        Tegra::Decoder::VpxRangeEncoder encoder;
        ReferenceWriter reference;
        reference.Write(false, 128);
        // A carry needs an interval that straddles a byte boundary for three bytes or more, which
        // random bits almost never give: follow a point of the interval, then leave it.
        std::uint32_t distance = 0;
        for (int i = 0; i < 2000; ++i) {
            const auto probability = static_cast<std::int32_t>(1 + random() % 255);
            bool bit = random() % 256 >= static_cast<std::uint32_t>(probability);
            if (i % 200 == 0) {
                distance = 1 + random() % (reference.range - 1);
            }
            if (i % 200 < 60 + run) {
                const std::uint32_t split = 1 + (((reference.range - 1) * static_cast<std::uint32_t>(probability)) >> 8);
                bit = distance >= split;
                distance -= bit ? split : 0;
                distance <<= std::countl_zero(bit ? reference.range - split : split) - 24;
            }
            encoder.Write(bit, probability);
            reference.Write(bit, probability);
        }
        encoder.End();
        for (int i = 0; i < 32; ++i) {
            reference.Write(false, 128);
        }
        Check(encoder.GetBuffer() == reference.buffer, "the VP9 range encoder matches libvpx");
        carries += reference.carries;
    }
    Check(carries > 0, "the streams carry");
}

using Format = Tegra::RenderTargetFormat;
using Color = std::array<float, 4>;

Tegra::Engines::Blitter::Converter& ConverterOf(Format format) {
    static Tegra::Engines::Blitter::ConverterFactory factory;
    return *factory.GetFormatConverter(format);
}

template <typename T>
Color Read(Format format, T value) {
    std::array<std::uint8_t, sizeof(T)> bytes;
    std::memcpy(bytes.data(), &value, sizeof(T));
    Color color{9.0f, 9.0f, 9.0f, 9.0f};
    ConverterOf(format).ConvertTo(bytes, color);
    return color;
}

template <typename T>
T Write(Format format, const Color& color) {
    std::array<std::uint8_t, sizeof(T)> bytes{};
    ConverterOf(format).ConvertFrom(color, bytes);
    T value;
    std::memcpy(&value, bytes.data(), sizeof(T));
    return value;
}

void TestSoftwareBlitter() {
    constexpr Color red{1.0f, 0.0f, 0.0f, 0.0f}, blue{0.0f, 0.0f, 1.0f, 0.0f}, alpha{0.0f, 0.0f, 0.0f, 1.0f};
    constexpr Color opaque_red{1.0f, 0.0f, 0.0f, 1.0f}, opaque_blue{0.0f, 0.0f, 1.0f, 1.0f};
    using u16 = std::uint16_t;
    using u32 = std::uint32_t;

    Check(Write<u32>(Format::A8B8G8R8_UNORM, red) == 0x000000FF, "A8B8G8R8 red");
    Check(Write<u32>(Format::A8B8G8R8_UNORM, alpha) == 0xFF000000, "A8B8G8R8 alpha");
    Check(Write<u32>(Format::A8R8G8B8_UNORM, red) == 0x00FF0000, "A8R8G8B8 red");
    Check(Write<u32>(Format::A8R8G8B8_UNORM, blue) == 0x000000FF, "A8R8G8B8 blue");
    Check(Write<u32>(Format::A2B10G10R10_UNORM, red) == 0x000003FF, "A2B10G10R10 red");
    Check(Write<u32>(Format::A2B10G10R10_UNORM, alpha) == 0xC0000000, "A2B10G10R10 alpha");
    Check(Write<u16>(Format::R5G6B5_UNORM, red) == 0xF800, "R5G6B5 red");
    Check(Write<u16>(Format::R5G6B5_UNORM, blue) == 0x001F, "R5G6B5 blue");
    Check(Write<u16>(Format::A1R5G5B5_UNORM, alpha) == 0x8000, "A1R5G5B5 alpha");
    Check(Write<u16>(Format::A1R5G5B5_UNORM, red) == 0x7C00, "A1R5G5B5 red");

    Check(Read<u32>(Format::A8B8G8R8_UNORM, 0x000000FF) == red, "read A8B8G8R8");
    Check(Read<u32>(Format::A8R8G8B8_UNORM, 0x000000FF) == blue, "read A8R8G8B8");
    Check(Read<u32>(Format::A2B10G10R10_UNORM, 0xC0000000) == alpha, "read A2B10G10R10");
    Check(Read<u16>(Format::R5G6B5_UNORM, 0xF800) == opaque_red, "R5G6B5 is opaque");
    Check(Read<u32>(Format::X8R8G8B8_UNORM, 0x000000FF) == opaque_blue, "X8R8G8B8 is opaque");
    Check(Read<u32>(Format::X8B8G8R8_SRGB, 0x000000FF) == opaque_red, "X8B8G8R8 sRGB is opaque");
    Check(Read<std::uint8_t>(Format::R8_UNORM, 0xFF) == opaque_red, "R8 is opaque");
    Check(Read<u32>(Format::A8B8G8R8_UINT, 0xFF80017F) == Color{127.0f, 1.0f, 128.0f, 255.0f},
          "unsigned integers stay positive");
    Check(Read<u32>(Format::A8B8G8R8_SINT, 0xFF80017F) == Color{127.0f, 1.0f, -128.0f, -1.0f}, "signed integers");
    for (u32 value = 0; value < 256; ++value) {
        Check(Write<u32>(Format::A8B8G8R8_UNORM, Read<u32>(Format::A8B8G8R8_UNORM, value * 0x01010101)) == value * 0x01010101,
              "an 8-bit color survives a round trip");
        Check(Write<u32>(Format::A8B8G8R8_UINT, Read<u32>(Format::A8B8G8R8_UINT, value * 0x01010101)) == value * 0x01010101,
              "an 8-bit integer survives a round trip");
    }

    const auto encode = [](float value) { return Write<u16>(Format::R16_FLOAT, Color{value}); };
    const auto decode = [](u16 value) { return Read<u16>(Format::R16_FLOAT, value)[0]; };
    Check(encode(0.0f) == 0 && encode(-0.0f) == 0x8000 && encode(1.0f) == 0x3C00 && encode(-2.0f) == 0xC000, "simple halves");
    Check(encode(65504.0f) == 0x7BFF && encode(65520.0f) == 0x7C00 && encode(1.0e9f) == 0x7C00, "large halves");
    Check(encode(-std::numeric_limits<float>::infinity()) == 0xFC00, "infinite half");
    Check(encode(0x1.0p-24f) == 1 && encode(0x1.0p-25f) == 0 && encode(0x1.8p-25f) == 1, "subnormal halves");
    Check(decode(0x3E00) == 1.5f && decode(1) == 0x1.0p-24f, "decoded halves");
    for (u32 half = 0; half <= 0xFFFF; ++half) {
        const bool nan = (half & 0x7C00) == 0x7C00 && (half & 0x3FF) != 0;
        Check(nan || encode(decode(static_cast<u16>(half))) == half, "every half survives a round trip");
    }

    constexpr Format packed = Format::B10G11R11_FLOAT;
    Check(Write<u32>(packed, red) == 0x000003C0, "B10G11R11 red");
    Check(Write<u32>(packed, blue) == 0x78000000, "B10G11R11 blue");
    Check(Write<u32>(packed, Color{-1.0f, 0.0f, 0.0f, 0.0f}) == 0, "B10G11R11 has no negative value");
    Check(Read<u32>(packed, 0x780003C0) == Color{1.0f, 0.0f, 1.0f, 1.0f}, "read B10G11R11");
}

// First vertex of every quad of the index table, as QuadIndexBuffer fills it
std::vector<std::uint32_t> QuadTable(std::uint32_t vertices, bool is_strip) {
    std::vector<std::uint32_t> table;
    for (std::uint32_t part = 0; part < 4; ++part) {
        for (std::uint32_t quad = 0; quad < Vulkan::QuadCount(vertices, is_strip); ++quad) {
            table.push_back(part + quad * (is_strip ? 2 : 4));
        }
    }
    return table;
}

void TestQuadTable() {
    for (std::uint32_t vertices : {0u, 1u, 2u, 3u}) {
        Check(Vulkan::QuadCount(vertices, false) == 0 && Vulkan::QuadCount(vertices, true) == 0, "no quad below four vertices");
    }
    Check(Vulkan::QuadCount(8, false) == 2 && Vulkan::QuadCount(8, true) == 3, "quads of eight vertices");
    for (const bool is_strip : {false, true}) {
        for (std::uint32_t first = 0; first < 40; ++first) {
            for (std::uint32_t count = 4; count < 40; ++count) {
                const std::uint32_t vertices = first + count;
                const std::vector<std::uint32_t> table = QuadTable(vertices, is_strip);
                const std::size_t start = Vulkan::QuadTableStart(vertices, first, is_strip);
                for (std::uint32_t quad = 0; quad < Vulkan::QuadCount(count, is_strip); ++quad) {
                    Check(start + quad < table.size() && table[start + quad] == first + quad * (is_strip ? 2 : 4),
                          "a quad draw starts at its first vertex");
                }
            }
        }
    }
}

// The two triangles of a quad cover it once, face as it does and take their flat values from the
// vertex the guest asks for
void TestQuadCorners() {
    // Around a unit square, in the order of a list and of a strip
    constexpr std::array<std::array<int, 2>, 4> list{{{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
    constexpr std::array<std::array<int, 2>, 4> strip{{{0, 0}, {1, 0}, {0, 1}, {1, 1}}};
    for (const bool is_strip : {false, true}) {
        const auto& square = is_strip ? strip : list;
        for (const bool last : {false, true}) {
            const std::array<std::uint32_t, 6> corners = Vulkan::QuadCorners(is_strip, last);
            std::uint32_t used = 0;
            for (const std::size_t triangle : {0, 3}) {
                const auto& a = square[corners[triangle]];
                const auto& b = square[corners[triangle + 1]];
                const auto& c = square[corners[triangle + 2]];
                const int doubled_area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
                Check(doubled_area == 1, "each triangle is half of the quad and faces as it does");
                Check(corners[triangle + (last ? 2 : 0)] == (last ? 3u : 0u), "provoking vertex of the quad");
                used |= 1u << corners[triangle] | 1u << corners[triangle + 1] | 1u << corners[triangle + 2];
            }
            Check(used == 0xF, "all four vertices are drawn");
            const std::uint32_t packed = Vulkan::PackQuadCorners(corners);
            for (std::size_t i = 0; i < corners.size(); ++i) {
                Check(((packed >> (i * 2)) & 3) == corners[i], "corners given to the shader");
            }
        }
    }
}

template <typename T>
void TestQuadIndices() {
    const std::array<T, 9> indices{90, 91, 92, 93, 94, 95, 96, 97, 98};
    const auto* const bytes = reinterpret_cast<const std::uint8_t*>(indices.data());
    for (const bool is_strip : {false, true}) {
        const std::uint32_t step = Vulkan::QuadStep(is_strip);
        const std::uint32_t quads = Vulkan::QuadCount(8, is_strip);
        const std::array<std::uint32_t, 6> corners = Vulkan::QuadCorners(is_strip, false);
        std::vector<std::uint32_t> out(quads * 6 + 1, 0xDEAD);
        // One index in: not aligned for the wider types either
        Vulkan::ExpandQuadIndices<T>(bytes + sizeof(T), quads, step, corners, out.data());
        for (std::uint32_t i = 0; i < quads * 6; ++i) {
            Check(out[i] == 91 + i / 6 * step + corners[i % 6], "the values of the guest, from the first index");
        }
        Check(out.back() == 0xDEAD, "nothing is written past the last quad");
    }
}

void TestQuadDraws() {
    using VideoCommon::IR::Topology;
    VideoCommon::IR::DrawArgs args{};
    args.first = 6;
    args.count = 11;
    args.base_vertex = -3;
    args.base_instance = 5;
    args.instance_count = 2;
    for (const Topology topology : {Topology::Quads, Topology::QuadStrip}) {
        args.topology = topology;
        const std::uint32_t indices = topology == Topology::QuadStrip ? 24 : 12;
        args.indexed = 1;
        Vulkan::DrawParams draw = Vulkan::MakeDrawParams(args);
        Check(draw.is_indexed && draw.num_vertices == indices && draw.first_index == 0,
              "the generated indices begin at the first index of the draw");
        Check(static_cast<std::int32_t>(draw.base_vertex) == -3, "the base vertex of indexed quads is kept");
        Check(draw.base_instance == 5 && draw.num_instances == 2, "instances of quads");
        args.indexed = 0;
        draw = Vulkan::MakeDrawParams(args);
        Check(draw.is_indexed && draw.num_vertices == indices && draw.first_index == 0 && draw.base_vertex == 0,
              "the quad table holds the first vertex");
    }
    args.topology = Topology::Triangles;
    args.indexed = 1;
    Vulkan::DrawParams draw = Vulkan::MakeDrawParams(args);
    Check(draw.is_indexed && draw.num_vertices == 11 && draw.first_index == 6 &&
              static_cast<std::int32_t>(draw.base_vertex) == -3, "indexed triangles");
    args.indexed = 0;
    draw = Vulkan::MakeDrawParams(args);
    Check(!draw.is_indexed && draw.num_vertices == 11 && draw.base_vertex == 6, "triangles");
}

} // namespace

int main(int argc, char** argv) {
    // Each part can run alone: `engines draw`
    const auto selected = [&](const char* name) { return argc < 2 || std::strcmp(argv[1], name) == 0; };
    if (selected("draw")) TestInlineIndices();
    if (selected("cdma")) TestCdmaBounds();
    if (selected("vp9")) TestVp9Carries();
    if (selected("blit")) TestSoftwareBlitter();
    if (selected("quads")) {
        TestQuadTable();
        TestQuadCorners();
        TestQuadIndices<std::uint8_t>();
        TestQuadIndices<std::uint16_t>();
        TestQuadIndices<std::uint32_t>();
        TestQuadDraws();
    }
    std::puts("engine commands: OK");
}
