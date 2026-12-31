// SPDX-License-Identifier: GPL-2.0-or-later
//
// A frontend that is not Maxwell, over the same GPU IR: it takes API calls (as NVN has), keeps
// objects and has no register. This file must never need an engine header.
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <span>
#include <tuple>
#include <type_traits>
#include <vector>

#include "video_settings.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/guest_pipeline_state.h"
#include "yuzu_video_core/ir/block_sender.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/texture_cache/image_info.h"

VideoSettings videoSettings{};

namespace {

using namespace VideoCommon::IR;
using VideoCore::Surface::PixelFormat;

unsigned failures = 0;
void Check(bool ok, const char* label) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", label);
    }
}

/// What a game sets with the API, in the shape of the API
struct Device {
    struct Texture {
        GpuAddress address;
        std::uint32_t width;
        std::uint32_t height;
    };
    struct VertexBuffer {
        GpuAddress address;
        std::uint64_t size;
        std::uint32_t stride;
    };
    Texture target{};
    std::array<VertexBuffer, 4> vertex_buffers{};
    std::uint32_t attribute_count = 0;
    ProgramSource vertex_program{};
    ProgramSource fragment_program{};
    CullFace cull = CullFace::Back;
    bool blends = false;
    CompareOp depth_compare = CompareOp::Less;
};

class ApiFrontend {
public:
    explicit ApiFrontend(GraphicsState& state_) : state{state_} {}

    void SetTarget(const Device::Texture& texture) {
        device.target = texture;
        changed |= KindBit(BlockKind::Targets);
    }
    void SetVertexBuffer(std::size_t index, const Device::VertexBuffer& buffer) {
        device.vertex_buffers[index] = buffer;
        changed |= RegisterUse{KindBit(BlockKind::VertexBuffers)} | UseOfBuffer(index);
    }
    void SetAttributes(std::uint32_t count) {
        device.attribute_count = count;
        changed |= AllUses & ~RegisterUse{AllKinds} | KindBit(BlockKind::VertexInput);
    }
    void SetPrograms(const ProgramSource& vertex, const ProgramSource& fragment) {
        device.vertex_program = vertex;
        device.fragment_program = fragment;
        changed |= KindBit(BlockKind::Programs);
    }
    void SetCull(CullFace face) {
        device.cull = face;
        changed |= KindBit(BlockKind::Raster);
    }
    void SetBlend(bool blends) {
        device.blends = blends;
        changed |= KindBit(BlockKind::Blend);
    }
    void SetDepthCompare(CompareOp op) {
        device.depth_compare = op;
        changed |= KindBit(BlockKind::DepthStencil);
    }

    /// Both sides at once: a real frontend queues the words between them
    std::size_t Draw(const DrawArgs& args) {
        const KindMask build = static_cast<KindMask>(changed & AllKinds);
        words.resize(BlockSender::MaxWords(build));
        const std::uint32_t* const end = sender.Send(Source{*this}, build, changed, words.data());
        const std::uint32_t count = static_cast<std::uint32_t>(end - words.data());
        changed = 0;
        if (count != 0) {
            state.Apply(words.data(), count);
        }
        state.OnDraw(args);
        return count;
    }
    void Reset() {
        sender.Reset();
        state.Reset();
        changed = AllUses;
    }

    /// The blocks of the API state, made at once
    template <typename Block>
    Block Whole() {
        Block block;
        std::memset(&block, 0, sizeof(block));
        Source source{*this};
        if constexpr (HasParts<Block>) {
            StateChanges changes{};
            source.LowerParts(~0U, block, changes);
        } else {
            source.Lower(block);
        }
        return block;
    }

private:
    struct Source {
        ApiFrontend& api;

        template <typename Block>
        void Lower(Block& block) {
            const Device& device = api.device;
            if constexpr (std::is_same_v<Block, TargetsBlock>) {
                block.colors[0] = {
                    .address = device.target.address,
                    .format = PixelFormat::A8B8G8R8_UNORM,
                    .width = device.target.width,
                    .height = device.target.height,
                    .layers = 1,
                    .tiling = SurfaceTiling::Block,
                };
            } else if constexpr (std::is_same_v<Block, ProgramsBlock>) {
                ProgramTable& table = api.state.Programs();
                block.programs[static_cast<std::size_t>(ProgramSlot::VertexB)] =
                    table.Handle(device.vertex_program);
                block.programs[static_cast<std::size_t>(ProgramSlot::Fragment)] =
                    table.Handle(device.fragment_program);
            } else if constexpr (std::is_same_v<Block, RasterBlock>) {
                block.polygon_mode = PolygonMode::Fill;
                block.cull_enable = 1;
                block.cull_face = device.cull;
            } else if constexpr (std::is_same_v<Block, BlendBlock>) {
                block.targets[0].enable = device.blends ? 1 : 0;
            } else if constexpr (std::is_same_v<Block, DepthStencilBlock>) {
                block.depth_test = 1;
                block.depth_compare = device.depth_compare;
            }
        }

        template <typename Block>
        std::uint32_t LowerParts(std::uint32_t parts, Block& block, StateChanges& changes) {
            const Device& device = api.device;
            std::uint32_t changed = 0;
            for (std::uint32_t index = 0; index < Block::Count; ++index) {
                if ((parts >> index & 1) == 0) {
                    continue;
                }
                if constexpr (std::is_same_v<Block, VertexBuffersBlock>) {
                    VertexBuffersBlock::Buffer next{};
                    if (index < device.vertex_buffers.size()) {
                        const Device::VertexBuffer& from = device.vertex_buffers[index];
                        next = {.address = from.address, .size = from.size, .stride = from.stride};
                    }
                    StateChanges own{};
                    own.AddBuffer(index, block.buffers[index], next);
                    changes.Add(own);
                    changed |= own.vertex_buffers;
                    block.buffers[index] = next;
                } else {
                    VertexInputBlock::Attribute next{};
                    if (index < device.attribute_count) {
                        next = {.offset = static_cast<std::uint16_t>(index * 16),
                                .enable = 1,
                                .layout = VertexLayout::R32G32B32A32,
                                .numeric = VertexNumeric::Float};
                    }
                    if (std::memcmp(&block.attributes[index], &next, sizeof(next)) != 0) {
                        const VertexInputBlock before = block;
                        block.attributes[index] = next;
                        changes.Add(ChangesBetween(before, block));
                        changed |= 1U << index;
                    }
                }
            }
            return changed;
        }

        template <typename Block>
        bool StaysOff(const Block&) const {
            return false;
        }
    };

    GraphicsState& state;
    Device device;
    BlockSender sender;
    RegisterUse changed = AllUses;
    std::vector<std::uint32_t> words;
};

DrawArgs Triangles(std::uint32_t count) {
    return {.count = count, .instance_count = 1, .topology = Topology::Triangles};
}

/// The current blocks are the ones the API state gives
void CheckBlocks(ApiFrontend& api, const DrawBlocks& blocks) {
    const auto same = [&]<typename Block>(const Block* block) {
        const Block expected = api.Whole<Block>();
        return block != nullptr && std::memcmp(block, &expected, sizeof(Block)) == 0;
    };
    Check(same(blocks.targets) && same(blocks.viewports) && same(blocks.vertex_buffers) &&
              same(blocks.programs) && same(blocks.raster) && same(blocks.depth_stencil) &&
              same(blocks.blend) && same(blocks.vertex_input) && same(blocks.resource_tables) &&
              same(blocks.transform_feedback),
          "the blocks of a draw differ from the state of the API");
}

void TestDraw() {
    const std::unique_ptr<GraphicsState> state = std::make_unique<GraphicsState>();
    ApiFrontend api{*state};
    const ProgramSource vertex{0x10000, 0x10100};
    const ProgramSource fragment{0x20000, 0x20800};
    api.SetTarget({0x400000, 1280, 720});
    api.SetVertexBuffer(0, {0x8000, 0x1000, 32});
    api.SetAttributes(2);
    api.SetPrograms(vertex, fragment);
    api.Draw(Triangles(3));

    const DrawBlocks& blocks = state->Blocks();
    CheckBlocks(api, blocks);
    Check(blocks.command.args.count == 3, "the arguments of the draw");
    Check((state->TakeChanges().groups & GroupsOf(BlockKind::Targets)) != 0,
          "the first draw changes everything");
    Check(state->Programs().Source(
              blocks.programs->programs[static_cast<std::size_t>(ProgramSlot::Fragment)]) ==
              fragment,
          "the shader cache finds the code of a program");
    Check(state->Checker() == nullptr, "no register to compare with");

    // Nothing set: nothing sent
    Check(api.Draw(Triangles(6)) == 0 && !state->HasChanges(), "a draw with the same state");
    api.SetCull(CullFace::Back);
    Check(api.Draw(Triangles(6)) == 0, "the same value again");

    // One buffer moves: only it is sent
    api.SetVertexBuffer(1, {0x9000, 0x100, 16});
    api.Draw(Triangles(6));
    const StateChanges changes = state->TakeChanges();
    Check(changes.vertex_buffers == 2 && (changes.groups & GroupsOf(BlockKind::Targets)) == 0,
          "only the vertex buffer changed");

    // The caches read the blocks: the pipeline key and the image of the target
    VideoCommon::FixedPipelineState key{};
    VideoCommon::FixedPipelineState::RefreshFlags dirty{true, true, true, true};
    key.RefreshFromBlocks(blocks, {}, dirty);
    Check(key.Topology() == Topology::Triangles && key.PolygonMode() == PolygonMode::Fill,
          "the pipeline key");
    const VideoCommon::ImageInfo info{blocks.targets->colors[0], true, 1};
    Check(info.size.width == 1280 && info.size.height == 720 &&
              info.format == PixelFormat::A8B8G8R8_UNORM,
          "the image of the target");
}

void TestBindings() {
    const std::unique_ptr<GraphicsState> state = std::make_unique<GraphicsState>();
    state->dirty.pipeline_key_changed = false;
    state->BindConstantBuffer(0, 3, {.address = 0x5000, .size = 256, .enabled = true});
    Check(state->dirty.pipeline_key_changed && state->constant_buffers[0][3].address == 0x5000,
          "a new constant buffer");
    state->dirty.pipeline_key_changed = false;
    state->BindConstantBuffer(0, 3, {.address = 0x6000, .size = 256, .enabled = true});
    Check(!state->dirty.pipeline_key_changed && state->constant_buffers[0][3].address == 0x6000,
          "a constant buffer that only moves keeps the pipeline");
}

/// Random calls: what was sent bit by bit is always the whole state, and every change is told
void TestRandomCalls() {
    const std::unique_ptr<GraphicsState> state = std::make_unique<GraphicsState>();
    ApiFrontend api{*state};
    std::mt19937 random{0x5EED};
    TargetsBlock targets{};
    VertexBuffersBlock buffers{};
    bool has_previous = false;
    for (int step = 0; step < 4000; ++step) {
        if (step % 1000 == 999) {
            api.Reset();
            has_previous = false;
        }
        for (std::uint32_t calls = random() % 4; calls != 0; --calls) {
            switch (random() % 7) {
            case 0:
                api.SetTarget({0x100000ULL * (random() % 4), 640, 360 + random() % 2});
                break;
            case 1:
                api.SetVertexBuffer(random() % 4,
                                    {0x1000ULL * (random() % 4), 64 + random() % 2, random() % 32});
                break;
            case 2:
                api.SetAttributes(random() % 33);
                break;
            case 3:
                api.SetPrograms({0, 0x100 * (1 + random() % 8)}, {0, 0x10000 * (1 + random() % 8)});
                break;
            case 4:
                api.SetCull(random() % 2 != 0 ? CullFace::Back : CullFace::Front);
                break;
            case 5:
                api.SetBlend(random() % 2 != 0);
                break;
            default:
                api.SetDepthCompare(static_cast<CompareOp>(random() % 8));
                break;
            }
        }
        api.Draw(Triangles(3 + step));
        const DrawBlocks& blocks = state->Blocks();
        CheckBlocks(api, blocks);
        const StateChanges changes = state->TakeChanges();
        if (has_previous) {
            Check(changes.Covers(ChangesBetween(targets, *blocks.targets)) &&
                      changes.Covers(ChangesBetween(buffers, *blocks.vertex_buffers)),
                  "a change was not told to the backend");
        }
        targets = *blocks.targets;
        buffers = *blocks.vertex_buffers;
        has_previous = true;
        if (failures != 0) {
            std::fprintf(stderr, "stopped at step %d\n", step);
            return;
        }
    }
}

} // namespace

int main() {
    TestDraw();
    TestBindings();
    TestRandomCalls();
    if (failures == 0) {
        std::puts("a frontend without registers: ok");
    }
    return failures != 0;
}
