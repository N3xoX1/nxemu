// SPDX-License-Identifier: GPL-2.0-or-later

// Bringing a texture and its rescaled aliases to the same scale deletes their views. These tests
// drive the production cache through its public interface, as the rasterizers do.

#include "backend.h"

#include "../fast_copy/fixture.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/dma_pusher.h"
#include "yuzu_video_core/engines/fermi_2d.h"
#include "yuzu_video_core/engines/kepler_memory.h"
#include "yuzu_video_core/engines/maxwell_dma.h"
#include "yuzu_video_core/texture_cache/tile_blocks.h"
#include "yuzu_video_core/texture_cache/tile_changes.h"
#include "yuzu_video_core/textures/decoders.h"

#include <array>
#include <cstring>
#include <deque>
#include <memory>
#include <numeric>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

IModuleNotification* g_notify{};
IModuleSettings* g_settings{};

namespace {

using Tegra::Texture::TICEntry;
using VideoCommon::ImageViewId;
using VideoCommon::ImageViewInOut;
using VideoCommon::RuntimeTextureTable;
using VideoCommon::IR::TargetsBlock;

unsigned failures{};

void Check(bool ok, const char* message) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", message);
    }
}

constexpr uint32_t WIDTH = 512;
// Both heights take three blocks of 128 rows, so the images alias without being the same
constexpr uint32_t TARGET_HEIGHT = 304;
constexpr uint32_t TEXTURE_HEIGHT = 320;
constexpr uint32_t BLOCK_HEIGHT = 4;
// Images this low are never rescaled
constexpr uint32_t NATIVE_HEIGHT = 128;
constexpr uint32_t NATIVE_LAYER_STRIDE = WIDTH * 4 * NATIVE_HEIGHT;
constexpr GPUVAddr SHARED_ADDRESS = CopyFixture::Source;
constexpr GPUVAddr OTHER_ADDRESS = CopyFixture::Source + 0x800000;
constexpr GPUVAddr TABLE_ADDRESS = CopyFixture::Destination;
constexpr uint32_t LAST_IMAGE = 7;

TICEntry MakeTexture(GPUVAddr address, uint32_t height) {
    TICEntry tic{};
    tic.format.Assign(Tegra::Texture::TextureFormat::A8B8G8R8);
    tic.r_type.Assign(Tegra::Texture::ComponentType::UNORM);
    tic.g_type.Assign(Tegra::Texture::ComponentType::UNORM);
    tic.b_type.Assign(Tegra::Texture::ComponentType::UNORM);
    tic.a_type.Assign(Tegra::Texture::ComponentType::UNORM);
    tic.x_source.Assign(Tegra::Texture::SwizzleSource::R);
    tic.y_source.Assign(Tegra::Texture::SwizzleSource::G);
    tic.z_source.Assign(Tegra::Texture::SwizzleSource::B);
    tic.w_source.Assign(Tegra::Texture::SwizzleSource::A);
    tic.address_low = static_cast<uint32_t>(address);
    tic.address_high.Assign(static_cast<uint32_t>(address >> 32));
    tic.header_version.Assign(Tegra::Texture::TICHeaderVersion::BlockLinear);
    tic.block_height.Assign(BLOCK_HEIGHT);
    tic.texture_type.Assign(Tegra::Texture::TextureType::Texture2D);
    tic.width_minus_one.Assign(WIDTH - 1);
    tic.height_minus_1.Assign(height - 1);
    tic.normalized_coords.Assign(1);
    return tic;
}

void LeaveMemoryManagerToFixture(Tegra::MemoryManager*) {}

struct Fixture {
    CopyFixture memory;
    std::shared_ptr<Tegra::MemoryManager> gpu_memory{&memory.gpu, LeaveMemoryManagerToFixture};
    Tegra::Control::ChannelState channel{0};
    TestBackend::Runtime runtime;
    std::unique_ptr<TestBackend::TextureCache> cache;
    TargetsBlock targets{};
    VideoCommon::IR::ResourceTablesBlock tables{};
    VideoCommon::IR::DrawBlocks blocks{};

    Fixture() {
        videoSettings.resolution_info = {.up_scale = 2, .up_factor = 2.0f, .down_factor = 0.5f,
                                         .active = true};
        channel.memory_manager = gpu_memory;
        channel.maxwell_3d = std::make_unique<Tegra::Engines::Maxwell3D>(memory.gpu);
        channel.kepler_compute = std::make_unique<Tegra::Engines::KeplerCompute>(memory.gpu);
        cache = std::make_unique<TestBackend::TextureCache>(runtime, memory.device);
        cache->CreateChannel(channel);
        cache->BindToChannel(0);
        tables.images = TABLE_ADDRESS;
        tables.samplers = TABLE_ADDRESS + 0x10000;
        tables.last_image = LAST_IMAGE;
        blocks.targets = &targets;
        blocks.resource_tables = &tables;
        cache->ir_draw = &blocks;
        channel.kepler_compute->regs.tic.address_low = static_cast<uint32_t>(tables.images);
        channel.kepler_compute->regs.tic.limit = LAST_IMAGE;
        channel.kepler_compute->regs.tsc.address_low = static_cast<uint32_t>(tables.samplers);
    }

    void WriteTexture(uint32_t index, const TICEntry& tic) {
        std::memcpy(memory.physical.bytes.data() + TABLE_ADDRESS + index * sizeof(TICEntry), &tic,
                    sizeof(TICEntry));
    }

    /// Tells the cache that the guest wrote its table within a frame
    void NotifyTableWrite() {
        cache->WriteMemory(memory.gpu.GpuToCpuAddress(TABLE_ADDRESS).value(), 0x1000);
    }

    static TargetsBlock::Surface MakeSurface(GPUVAddr address,
                                             VideoCore::Surface::PixelFormat format) {
        return {
            .address = address,
            .format = format,
            .width = WIDTH,
            .height = TARGET_HEIGHT,
            .layers = 1,
            .tiling = VideoCommon::IR::SurfaceTiling::Block,
            .kind = VideoCommon::IR::SurfaceKind::Layered,
            .block_bytes_log2 = Tegra::Texture::GOB_SIZE_X_SHIFT,
            .block_rows_log2 = Tegra::Texture::GOB_SIZE_Y_SHIFT + BLOCK_HEIGHT,
        };
    }

    void BindTargets() {
        targets.color_samples = 1;
        targets.depth_samples = 1;
        targets.render_width = WIDTH;
        targets.render_height = TARGET_HEIGHT;
        MarkTargetsDirty();
        cache->UpdateRenderTargets(false);
    }

    void MarkTargetsDirty() {
        channel.maxwell_3d->graphics.dirty.flags[VideoCommon::Dirty::RenderTargets] = true;
        channel.maxwell_3d->graphics.dirty.flags[VideoCommon::Dirty::RenderTargetControl] = true;
    }

    const TestBackend::ImageView& LookUpTexture(uint32_t index) {
        cache->SynchronizeGraphicsDescriptors();
        return cache->GetImageView(index);
    }

    void UnbindTargets() {
        targets.colors[0] = {};
        targets.depth = {};
        BindTargets();
    }

    void DrawScaledTarget(GPUVAddr address) {
        targets.colors[0] = MakeSurface(address, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
        BindTargets();
        cache->TickFrame();
        BindTargets();
        Check(cache->IsRescaling(), "the second frame of a target scales it up");
        UnbindTargets();
    }

    void CheckTable(const RuntimeTextureTable& table, std::span<const uint32_t> indices) {
        Check(table.images.size() == indices.size(), "the table holds every texture once");
        for (size_t i = 0; i < std::min(table.images.size(), indices.size()); ++i) {
            Check(table.images[i].index == indices[i], "the table keeps the descriptor order");
            // Fails on an id that is not in use
            const TestBackend::ImageView& view = cache->GetImageView(table.images[i].view);
            TICEntry tic{};
            std::memcpy(&tic,
                        memory.physical.bytes.data() + TABLE_ADDRESS +
                            table.images[i].index * sizeof(TICEntry),
                        sizeof(TICEntry));
            Check(view.gpu_addr == tic.Address() && view.size.height == tic.Height(),
                  "an entry is the view of its own descriptor");
            Check(view.IsCurrent(), "an entry does not read a storage its image left");
            Check(!(*view.images)[view.image_id].aliases_dirty,
                  "an entry has the contents of its newest alias");
        }
    }
};

void WriteAliasedTable(Fixture& f) {
    f.WriteTexture(0, MakeTexture(SHARED_ADDRESS, TEXTURE_HEIGHT));
    f.WriteTexture(1, MakeTexture(OTHER_ADDRESS, TEXTURE_HEIGHT));
    TICEntry swizzled = MakeTexture(SHARED_ADDRESS, TEXTURE_HEIGHT);
    swizzled.w_source.Assign(Tegra::Texture::SwizzleSource::OneFloat);
    f.WriteTexture(2, swizzled);
    f.WriteTexture(3, MakeTexture(OTHER_ADDRESS + 0x400000, TEXTURE_HEIGHT));
}

constexpr std::array<uint32_t, 4> ALIASED_TABLE{0, 1, 2, 3};

void GraphicsTable() {
    Fixture f;
    WriteAliasedTable(f);
    f.cache->SynchronizeGraphicsDescriptors();
    const RuntimeTextureTable& table = f.cache->PrepareGraphicsTextureTable(LAST_IMAGE + 1, 1);
    f.CheckTable(table, ALIASED_TABLE);
    const uint64_t native_version = table.version;
    f.DrawScaledTarget(SHARED_ADDRESS);

    f.cache->SynchronizeGraphicsDescriptors();
    f.CheckTable(f.cache->PrepareGraphicsTextureTable(LAST_IMAGE + 1, 1), ALIASED_TABLE);
    Check(f.cache->GetImageView(table.images[0].view).scaled_storage,
          "the texture was scaled like the target it aliases");
    Check(table.version != native_version, "replaced views change the version of the table");
    const uint64_t scaled_version = table.version;
    f.CheckTable(f.cache->PrepareGraphicsTextureTable(LAST_IMAGE + 1, 1), ALIASED_TABLE);
    Check(table.version == scaled_version, "an unchanged table keeps its version");
}

/// Only the entries that changed are listed, and only for the version just before
void ChangedEntries() {
    Fixture f;
    WriteAliasedTable(f);
    const auto prepare = [&]() -> const RuntimeTextureTable& {
        f.NotifyTableWrite();
        f.cache->SynchronizeGraphicsDescriptors();
        return f.cache->PrepareGraphicsTextureTable(LAST_IMAGE + 1, 1);
    };
    const RuntimeTextureTable& table = prepare();
    const auto only = [&](uint32_t index, uint64_t since) {
        return table.changed_since == since && !table.changed_entries.empty() &&
               std::ranges::all_of(table.changed_entries,
                                   [&](uint32_t changed) { return changed == index; });
    };
    uint64_t version = table.version;
    f.WriteTexture(1, MakeTexture(OTHER_ADDRESS + 0x600000, TEXTURE_HEIGHT));
    f.CheckTable(prepare(), ALIASED_TABLE);
    Check(table.version != version && only(1, version), "a moved texture is the only change");
    const uint64_t published = table.version;
    prepare();
    Check(table.version == published && only(1, version), "another layout sees the same delta");
    version = table.version;
    f.WriteTexture(2, TICEntry{});
    constexpr std::array<uint32_t, 3> without_second{0, 1, 3};
    f.CheckTable(prepare(), without_second);
    Check(table.version != version && only(2, version), "a removed texture is the only change");
    version = table.version;
    WriteAliasedTable(f);
    f.CheckTable(prepare(), ALIASED_TABLE);
    Check(table.version != version, "textures can come back");
}

/// A game can keep one descriptor per size its target may have, and read one of them: the table
/// copies a drawn target to its aliases once, when a draw uses the table
void TableAliases() {
    Fixture f;
    videoSettings.resolution_info = {};
    WriteAliasedTable(f);
    const auto prepare = [&] {
        f.cache->SynchronizeGraphicsDescriptors();
        f.CheckTable(f.cache->PrepareGraphicsTextureTable(LAST_IMAGE + 1, 1), ALIASED_TABLE);
    };
    const auto draw = [&](GPUVAddr address) {
        f.targets.colors[0] =
            Fixture::MakeSurface(address, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
        f.BindTargets();
        f.cache->MarkRenderTargetsWritten(1, false);
        f.UnbindTargets();
    };
    prepare();
    const uint32_t before = f.runtime.copies;
    draw(SHARED_ADDRESS);
    draw(OTHER_ADDRESS);
    draw(SHARED_ADDRESS);
    Check(f.runtime.copies == before, "leaving a target copies nothing for a table");
    prepare();
    Check(f.runtime.copies == before + 2, "the table copies each target once");
    prepare();
    Check(f.runtime.copies == before + 2, "the copies are not made again");
    draw(SHARED_ADDRESS);
    Check(f.runtime.copies == before + 2, "not even after the table made a copy of it");
    prepare();
    Check(f.runtime.copies == before + 3, "a target drawn again is copied again");
    f.cache->TickFrame();
    prepare();
    Check(f.runtime.copies == before + 3, "a new frame copies nothing by itself");
}

/// Descriptors that move, vanish and alias a target, against the guest table
void RandomTable(bool scaled) {
    Fixture f;
    if (!scaled) {
        videoSettings.resolution_info = {};
    }
    uint32_t state = 0x2545F491;
    const auto random = [&](uint32_t limit) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state % limit;
    };
    std::array<bool, LAST_IMAGE + 1> used{};
    for (uint32_t step = 0; step < 400; ++step) {
        for (uint32_t writes = random(3); writes != 0; --writes) {
            const uint32_t index = random(LAST_IMAGE + 1);
            used[index] = random(4) != 0;
            f.WriteTexture(index, used[index]
                                      ? MakeTexture(random(3) == 0 ? SHARED_ADDRESS
                                                                   : OTHER_ADDRESS + random(6) * 0x100000,
                                                    TEXTURE_HEIGHT)
                                      : TICEntry{});
        }
        if (random(scaled ? 8 : 3) == 0) {
            if (scaled) {
                f.DrawScaledTarget(SHARED_ADDRESS);
            } else {
                f.targets.colors[0] =
                    Fixture::MakeSurface(random(2) == 0 ? SHARED_ADDRESS
                                                        : OTHER_ADDRESS + random(6) * 0x100000,
                                         VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
                f.BindTargets();
                f.cache->MarkRenderTargetsWritten(1, false);
                f.UnbindTargets();
            }
        }
        if (random(4) == 0) {
            f.cache->WriteMemory(f.memory.gpu.GpuToCpuAddress(OTHER_ADDRESS).value(), 0x1000);
        }
        if (random(3) == 0) {
            f.cache->TickFrame();
        }
        std::vector<uint32_t> indices;
        for (uint32_t index = 0; index < used.size(); ++index) {
            if (used[index]) {
                indices.push_back(index);
            }
        }
        f.NotifyTableWrite();
        f.cache->SynchronizeGraphicsDescriptors();
        f.CheckTable(f.cache->PrepareGraphicsTextureTable(LAST_IMAGE + 1, 1), indices);
    }
}

void RandomScaledTable() {
    RandomTable(true);
}

void RandomNativeTable() {
    RandomTable(false);
}

void ComputeTable() {
    Fixture f;
    WriteAliasedTable(f);
    VideoCommon::IR::ComputeCommand compute{};
    compute.texture_table = TABLE_ADDRESS;
    compute.texture_table_size = LAST_IMAGE + 1;
    compute.sampler_table = TABLE_ADDRESS + 0x10000;
    compute.sampler_table_size = 1;
    f.cache->SynchronizeComputeDescriptors(compute);
    f.CheckTable(f.cache->PrepareComputeTextureTable(compute, LAST_IMAGE + 1, 1), ALIASED_TABLE);
    f.DrawScaledTarget(SHARED_ADDRESS);
    f.cache->SynchronizeComputeDescriptors(compute);
    f.CheckTable(f.cache->PrepareComputeTextureTable(compute, LAST_IMAGE + 1, 1), ALIASED_TABLE);
}

/// DrawTexture looks its texture up by index
void ImageViewByIndex() {
    Fixture f;
    WriteAliasedTable(f);
    f.cache->SynchronizeGraphicsDescriptors();
    Check(f.cache->GetImageView(uint32_t{0}).IsCurrent(), "the view is usable before the rescale");
    f.DrawScaledTarget(SHARED_ADDRESS);
    f.cache->SynchronizeGraphicsDescriptors();
    const TestBackend::ImageView& view = f.cache->GetImageView(uint32_t{0});
    Check(view.gpu_addr == SHARED_ADDRESS && view.IsCurrent() && view.scaled_storage,
          "the view is found again after preparing it deleted the first one");
}

/// Storage images are kept at native scale, which reads the view that was just visited
void BlacklistedImages() {
    Fixture f;
    WriteAliasedTable(f);
    std::array<ImageViewInOut, 2> views{{{.index = 1, .blacklist = true},
                                         {.index = 0, .blacklist = true}}};
    f.cache->SynchronizeGraphicsDescriptors();
    f.cache->FillGraphicsImageViews<true>(views);
    f.DrawScaledTarget(SHARED_ADDRESS);
    f.cache->SynchronizeGraphicsDescriptors();
    f.cache->FillGraphicsImageViews<true>(views);
    const TestBackend::ImageView& view = f.cache->GetImageView(views[1].id);
    Check(view.gpu_addr == SHARED_ADDRESS && view.IsCurrent() && !view.scaled_storage,
          "a storage image ends at native scale");
}

/// Creating the second texture, which cannot be rescaled, scales the first one down after the
/// table stored its view
void ViewDeletedByLaterEntry() {
    Fixture f;
    f.DrawScaledTarget(SHARED_ADDRESS);
    f.WriteTexture(0, MakeTexture(SHARED_ADDRESS, TARGET_HEIGHT));
    f.cache->SynchronizeGraphicsDescriptors();
    constexpr std::array<uint32_t, 1> first{0};
    const RuntimeTextureTable& table = f.cache->PrepareGraphicsTextureTable(LAST_IMAGE + 1, 1);
    f.CheckTable(table, first);
    Check(f.cache->GetImageView(table.images[0].view).scaled_storage, "the target is scaled");
    const uint64_t version = table.version;

    TICEntry cube = MakeTexture(SHARED_ADDRESS, TEXTURE_HEIGHT);
    cube.texture_type.Assign(Tegra::Texture::TextureType::TextureCubemap);
    f.WriteTexture(1, cube);
    f.cache->TickFrame();
    constexpr std::array<uint32_t, 2> both{0, 1};
    f.CheckTable(f.cache->PrepareGraphicsTextureTable(LAST_IMAGE + 1, 1), both);
    Check(!f.cache->GetImageView(table.images[0].view).scaled_storage, "the target is native");
    Check(table.version != version, "a replaced view changes the version of the table");
}

/// Preparing the depth target scales it with its alias, which deletes its view
void DepthTarget() {
    Fixture f;
    // Too small to be rescaled, so it keeps the depth target at native scale
    TargetsBlock::Surface small =
        Fixture::MakeSurface(OTHER_ADDRESS, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
    small.height = NATIVE_HEIGHT;
    const TargetsBlock::Surface depth =
        Fixture::MakeSurface(SHARED_ADDRESS, VideoCore::Surface::PixelFormat::S8_UINT_D24_UNORM);
    f.targets.colors[0] = small;
    f.targets.depth = depth;
    f.BindTargets();
    f.UnbindTargets();
    f.DrawScaledTarget(SHARED_ADDRESS);
    f.targets.colors[0] = small;
    f.targets.depth = depth;
    f.BindTargets();
    const ImageViewId depth_id = f.cache->CurrentRenderTargets().depth_buffer_id;
    Check(static_cast<bool>(depth_id) && f.cache->GetImageView(depth_id).IsCurrent(),
          "the draw that scaled the depth target still has it");
}

/// Finding the second target merges the first one into a larger image and deletes it
void MergedTargets() {
    Fixture f;
    f.targets.colors[0] =
        Fixture::MakeSurface(SHARED_ADDRESS, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
    f.targets.colors[0].height = NATIVE_HEIGHT;
    f.targets.colors[1] = f.targets.colors[0];
    f.targets.colors[1].layers = 2;
    f.targets.colors[1].layer_stride = NATIVE_LAYER_STRIDE;
    f.BindTargets();
    const VideoCommon::RenderTargets& bound = f.cache->CurrentRenderTargets();
    for (uint32_t index = 0; index < 2; ++index) {
        const ImageViewId id = bound.color_buffer_ids[index];
        Check(static_cast<bool>(id) && f.cache->GetImageView(id).IsCurrent(),
              "both targets are bound");
    }
    Check(f.cache->GetImageView(bound.color_buffer_ids[0]).image_id ==
              f.cache->GetImageView(bound.color_buffer_ids[1]).image_id,
          "the targets share one image");
}

/// Half scale, and a texture array with a whole mip chain
struct MipChain {
    static constexpr uint32_t SIZE = 1024;
    static constexpr uint32_t LAST_LEVEL = 10;
    TICEntry texture = MakeTexture(SHARED_ADDRESS, SIZE);
    // The heights differ, so it stays a separate image
    TICEntry shorter_texture = MakeTexture(SHARED_ADDRESS, SIZE - 8);
    TargetsBlock::Surface first_level =
        Fixture::MakeSurface(SHARED_ADDRESS, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
    TargetsBlock::Surface shorter{};
    TargetsBlock::Surface last_level{};
    TargetsBlock::Surface second_layer{};

    MipChain() {
        videoSettings.resolution_info = {.up_scale = 1, .down_shift = 1, .up_factor = 0.5f,
                                         .down_factor = 2.0f, .active = true, .downscale = true};
        texture.width_minus_one.Assign(SIZE - 1);
        texture.texture_type.Assign(Tegra::Texture::TextureType::Texture2DArray);
        texture.depth_minus_1.Assign(1);
        texture.max_mip_level.Assign(LAST_LEVEL);
        texture.res_max_mip_level.Assign(LAST_LEVEL);
        shorter_texture.width_minus_one.Assign(SIZE - 1);
        const VideoCommon::ImageInfo info{texture};
        const VideoCommon::ImageBase layout{info, SHARED_ADDRESS, SHARED_ADDRESS};
        first_level.width = SIZE;
        first_level.height = SIZE;
        shorter = first_level;
        shorter.height = SIZE - 8;
        last_level = first_level;
        last_level.address = SHARED_ADDRESS + layout.mip_level_offsets[LAST_LEVEL];
        last_level.width = 2;
        last_level.height = 1;
        last_level.block_rows_log2 = Tegra::Texture::GOB_SIZE_Y_SHIFT;
        second_layer = shorter;
        second_layer.address = SHARED_ADDRESS + info.layer_stride;
        // Images with slices of two blocks are never rescaled
        second_layer.block_slices_log2 = 1;
    }
};

TargetsBlock::Surface AsDepth(TargetsBlock::Surface surface) {
    surface.format = VideoCore::Surface::PixelFormat::S8_UINT_D24_UNORM;
    return surface;
}

/// At half scale, bringing a mip chain to native drops its last level, and copying the level
/// back from a scaled alias scales the chain again
void DisagreeingTargets() {
    Fixture f;
    const MipChain chain;
    f.WriteTexture(0, chain.texture);
    Check(f.LookUpTexture(0).IsCurrent(), "the texture is usable");

    // A depth target scales the color targets drawn with it
    f.targets.colors[0] = chain.last_level;
    f.targets.colors[1] = chain.shorter;
    f.targets.depth = AsDepth(chain.shorter);
    f.BindTargets();
    Check(f.cache->IsRescaling(), "the targets are scaled");

    TargetsBlock::Surface small =
        Fixture::MakeSurface(OTHER_ADDRESS, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
    small.height = NATIVE_HEIGHT;
    f.targets.colors[0] = chain.first_level;
    f.targets.colors[1] = small;
    f.targets.depth = {};
    f.BindTargets();
    // The chain can be left unbound for this draw; returning at all is the test
    const VideoCommon::RenderTargets& bound = f.cache->CurrentRenderTargets();
    for (uint32_t index = 0; index < 2; ++index) {
        const ImageViewId id = bound.color_buffer_ids[index];
        if (id) {
            Check(f.cache->GetImageView(id).IsCurrent(), "a bound target is usable");
        }
    }
    Check(static_cast<bool>(bound.color_buffer_ids[1]), "the small target stays bound");
}

/// A clean descriptor skips the table, and preparing its image still deletes its view
void CleanDescriptor() {
    Fixture f;
    const MipChain chain;
    f.WriteTexture(0, chain.texture);
    f.WriteTexture(1, chain.shorter_texture);
    static_cast<void>(f.LookUpTexture(0));
    f.targets.colors[1] = chain.last_level;
    f.targets.depth = AsDepth(chain.first_level);
    f.BindTargets();
    static_cast<void>(f.LookUpTexture(0));
    f.targets.colors[0] = chain.shorter;
    f.targets.colors[1] = {};
    f.BindTargets();
    f.targets.colors[0] = chain.last_level;
    f.targets.colors[1] = chain.last_level;
    f.targets.depth = AsDepth(chain.second_layer);
    f.BindTargets();
    static_cast<void>(f.LookUpTexture(1));
    f.targets.colors[0] = {};
    f.targets.colors[1] = chain.first_level;
    f.BindTargets();

    std::array<ImageViewInOut, 1> views{{{.index = 1, .blacklist = true}}};
    f.cache->SynchronizeGraphicsDescriptors();
    f.cache->FillGraphicsImageViews<true>(views);
    const TestBackend::ImageView& view = f.cache->GetImageView(views[0].id);
    Check(view.IsCurrent() && view.size.height == MipChain::SIZE - 8,
          "the storage image is the live view of its descriptor");
}

/// A page opens for the CPU once guest memory holds what the GPU wrote, and not before
void ReadBackTarget() {
    constexpr uint64_t page_size = 0x1000;
    Fixture f;
    videoSettings.resolution_info = {};
    f.targets.colors[0] =
        Fixture::MakeSurface(SHARED_ADDRESS, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
    f.BindTargets();
    std::optional<RasterizerDownloadArea> area = f.cache->GetFlushArea(SHARED_ADDRESS, page_size);
    Check(area && !area->preemtive, "the first read of a target downloads it");
    Check(!f.cache->ReleasePublishedImages(SHARED_ADDRESS, page_size),
          "a target that was never downloaded stays protected");
    f.cache->DownloadMemory(SHARED_ADDRESS, page_size);
    Check(!f.cache->GetFlushArea(SHARED_ADDRESS, page_size), "a downloaded target can be read");

    f.BindTargets();
    area = f.cache->GetFlushArea(SHARED_ADDRESS, page_size);
    Check(area && area->preemtive, "the next draws download the target without being asked");
    Check(!f.cache->ReleasePublishedImages(SHARED_ADDRESS, page_size),
          "the target stays protected until its download ends");
    f.cache->CommitAsyncFlushes();
    f.cache->PopAsyncFlushes();
    Check(f.cache->GetFlushArea(SHARED_ADDRESS, page_size).has_value(),
          "an asynchronous download alone does not open the target");
    // macOS only publishes the pages the CPU observed: the whole target cannot open there
    const bool opened = f.cache->ReleasePublishedImages(SHARED_ADDRESS, page_size);
    Check(opened != VideoCommon::OBSERVED_READBACK &&
              opened != f.cache->GetFlushArea(SHARED_ADDRESS, page_size).has_value(),
          "the target opens without a second download");

    f.BindTargets();
    Check(!f.cache->ReleasePublishedImages(SHARED_ADDRESS, page_size),
          "a new draw protects the target again");
}

/// A game that reuses the memory of a target with another layer stride leaves two images at one
/// address. A blit gives no stride, so both fit.
void BlitOfReusedMemory() {
    Fixture f;
    videoSettings.resolution_info = {};
    std::array<TargetsBlock::Surface, 2> targets{};
    for (uint32_t i = 0; i < targets.size(); ++i) {
        targets[i] = Fixture::MakeSurface(SHARED_ADDRESS,
                                          VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
        targets[i].height = NATIVE_HEIGHT;
        targets[i].layers = 2;
        targets[i].layer_stride = NATIVE_LAYER_STRIDE * (i + 1);
    }
    const auto draw = [&](uint32_t index) {
        f.targets.colors[0] = targets[index];
        f.BindTargets();
        const ImageViewId view = f.cache->CurrentRenderTargets().color_buffer_ids[0];
        return f.cache->GetImageView(view).image_id;
    };
    const VideoCommon::IR::BlitSurface source{
        .address = SHARED_ADDRESS,
        .format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM,
        .width = WIDTH,
        .height = NATIVE_HEIGHT,
        .depth = 1,
        .block_height = BLOCK_HEIGHT,
    };
    VideoCommon::IR::BlitSurface destination = source;
    destination.address = OTHER_ADDRESS;
    const auto blit_source = [&](VideoCommon::IR::BlitFilter filter) {
        const VideoCommon::IR::BlitConfig config{
            .operation = VideoCommon::IR::BlitOperation::SrcCopy,
            .filter = filter,
            .must_accelerate = true,
            .dst_x1 = WIDTH,
            .dst_y1 = NATIVE_HEIGHT,
            .src_x1 = WIDTH,
            .src_y1 = NATIVE_HEIGHT,
        };
        Check(f.cache->BlitImage(destination, source, config), "the blit runs on the GPU");
        return f.runtime.blit_source;
    };
    using VideoCommon::IR::BlitFilter;
    const VideoCommon::ImageId first = draw(0);
    const VideoCommon::ImageId second = draw(1);
    Check(first != second, "another layer stride makes another image");
    Check(blit_source(BlitFilter::Bilinear) == second, "a filtered blit reads the last target");
    Check(blit_source(BlitFilter::Point) == second, "so does a blit without a filter");
    Check(draw(0) == first, "the first image is still there");
    Check(blit_source(BlitFilter::Bilinear) == first, "the target drawn again is the last one");
}

/// GPU addresses that follow each other over two far apart parts of device memory
struct SplitMemory {
    static constexpr GPUVAddr ADDRESS = 0x4000000;
    static constexpr DAddr FIRST = CopyFixture::Source + 0x800000;
    static constexpr DAddr SECOND = CopyFixture::Source;

    SplitMemory(Fixture& f, uint64_t part_size) {
        videoSettings.resolution_info = {};
        f.memory.gpu.Map(ADDRESS, FIRST, part_size);
        f.memory.gpu.Map(ADDRESS + part_size, SECOND, part_size);
    }
};

/// Each lookup of the target replaces its image: returning at all is the test
void UnmappedTarget() {
    Fixture f;
    videoSettings.resolution_info = {};
    f.targets.colors[0] =
        Fixture::MakeSurface(0x8000000, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
    f.BindTargets();
    f.BindTargets();
    const ImageViewId id = f.cache->CurrentRenderTargets().color_buffer_ids[0];
    Check(static_cast<bool>(id) && f.cache->GetImageView(id).IsCurrent(),
          "a target without memory stays bound");
}

/// The second texture is an alias of the first one, which must not be deleted
void SplitLinearAlias() {
    constexpr uint32_t pitch = 1024;
    constexpr uint32_t height = 128;
    Fixture f;
    const SplitMemory split{f, pitch * height / 2};
    TICEntry texture = MakeTexture(SplitMemory::ADDRESS, height);
    texture.header_version.Assign(Tegra::Texture::TICHeaderVersion::Pitch);
    texture.block_height.Assign(0);
    texture.pitch_high.Assign(pitch >> 5);
    texture.texture_type.Assign(Tegra::Texture::TextureType::Texture2DNoMipmap);
    texture.width_minus_one.Assign(pitch / 4 - 1);
    f.WriteTexture(0, texture);
    texture.width_minus_one.Assign(pitch / 4 - 17);
    f.WriteTexture(1, texture);
    f.cache->SynchronizeGraphicsDescriptors();
    std::array<ImageViewInOut, 2> views{{{.index = 0}, {.index = 1}}};
    f.cache->FillGraphicsImageViews<false>(views);
    const TestBackend::ImageView& first = f.cache->GetImageView(views[0].id);
    const TestBackend::ImageView& second = f.cache->GetImageView(views[1].id);
    Check(first.size.width == pitch / 4 && first.IsCurrent(), "the first texture still exists");
    Check(second.size.width == pitch / 4 - 16 && second.IsCurrent(), "the second texture exists");
    Check(first.image_id != second.image_id, "the textures have an image each");
}

/// A CPU read of a part only covers that part, not the memory between the two
void SplitReadback() {
    constexpr uint64_t part_size = 0x80000;
    Fixture f;
    const SplitMemory split{f, part_size};
    f.targets.colors[0] =
        Fixture::MakeSurface(SplitMemory::ADDRESS, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
    f.targets.colors[0].height = 512;
    f.BindTargets();
    for (const DAddr part : {SplitMemory::FIRST, SplitMemory::SECOND}) {
        const std::optional<RasterizerDownloadArea> area =
            f.cache->GetFlushArea(part + 0x2000, 0x1000);
        Check(area && area->startAddress >= part && area->startAddress <= part + 0x2000 &&
                  area->endAddress >= part + 0x3000 && area->endAddress <= part + part_size,
              "a read of a split target stays in the part it reads");
    }
    Check(!f.cache->GetFlushArea(SplitMemory::SECOND + part_size, 0x1000),
          "the target does not cover the memory next to its parts");
}

/// A write to a few rows uploads only them, unless the host image has merged rows
void PartialUpload() {
    constexpr uint32_t pitch = 1024;
    constexpr uint32_t height = 128;
    constexpr uint32_t written_row = 100;
    for (const uint32_t max_dimension : {16384U, 50U}) {
        const bool merged = max_dimension < height;
        const uint32_t host_rows = merged ? 43 : height;
        Fixture f;
        videoSettings.resolution_info = {};
        VideoCommon::Coherence::Manager coherence;
        f.cache->SetCoherenceManager(&coherence);
        f.runtime.max_image_dimension = max_dimension;
        TICEntry texture = MakeTexture(SHARED_ADDRESS, height);
        texture.header_version.Assign(Tegra::Texture::TICHeaderVersion::Pitch);
        texture.block_height.Assign(0);
        texture.pitch_high.Assign(pitch >> 5);
        texture.texture_type.Assign(Tegra::Texture::TextureType::Texture2DNoMipmap);
        texture.width_minus_one.Assign(31);
        f.WriteTexture(0, texture);
        f.LookUpTexture(0);
        Check(TestBackend::Image::uploaded_rows == host_rows, "the first upload is whole");
        f.cache->WriteMemory(SHARED_ADDRESS + written_row * pitch, pitch, true);
        f.LookUpTexture(0);
        Check(TestBackend::Image::uploaded_rows == (merged ? host_rows : 1),
              "the second upload has the written rows");
        Check(TestBackend::Image::last_uploaded_row <= host_rows,
              "an upload stays inside the host image");
    }
}

/// A pitch linear texture of `width` texels
TICEntry MakeLinearTexture(uint32_t width, uint32_t height, uint32_t pitch) {
    TICEntry texture = MakeTexture(SHARED_ADDRESS, height);
    texture.header_version.Assign(Tegra::Texture::TICHeaderVersion::Pitch);
    texture.block_height.Assign(0);
    texture.pitch_high.Assign(pitch >> 5);
    texture.texture_type.Assign(Tegra::Texture::TextureType::Texture2DNoMipmap);
    texture.width_minus_one.Assign(width - 1);
    return texture;
}

/// Texels of 12 bytes do not fill a pitch of 128 bytes: the rows are uploaded without padding
void UnevenPitch() {
    constexpr uint32_t width = 10;
    constexpr uint32_t height = 6;
    for (const uint32_t pitch : {128U, 192U}) {
        Fixture f;
        videoSettings.resolution_info = {};
        TICEntry texture = MakeLinearTexture(width, height, pitch);
        texture.format.Assign(Tegra::Texture::TextureFormat::R32G32B32);
        texture.r_type.Assign(Tegra::Texture::ComponentType::FLOAT);
        texture.g_type.Assign(Tegra::Texture::ComponentType::FLOAT);
        texture.b_type.Assign(Tegra::Texture::ComponentType::FLOAT);
        texture.a_type.Assign(Tegra::Texture::ComponentType::FLOAT);
        f.WriteTexture(0, texture);
        uint8_t* const guest = f.memory.physical.bytes.data() + SHARED_ADDRESS;
        for (uint32_t byte = 0; byte < pitch * height; ++byte) {
            guest[byte] = static_cast<uint8_t>(byte * 7 + byte / pitch);
        }
        f.LookUpTexture(0);
        const uint32_t row_length = TestBackend::Image::uploaded_row_length;
        Check(row_length == (pitch == 128 ? width : pitch / 12), "the row length is in texels");
        bool same = f.runtime.staging.size() >= size_t{row_length} * 12 * height;
        for (uint32_t row = 0; same && row < height; ++row) {
            same = std::memcmp(f.runtime.staging.data() + size_t{row} * row_length * 12,
                               guest + row * pitch, width * 12) == 0;
        }
        Check(same, "every row is uploaded from its own guest bytes");
    }
}

/// An image with merged rows shares nothing with the others, whichever comes first
void MergedRows() {
    constexpr uint32_t pitch = 1024;
    constexpr uint32_t tall = 128;
    constexpr uint32_t low = 40;
    for (const bool tall_first : {true, false}) {
        Fixture f;
        videoSettings.resolution_info = {};
        f.runtime.max_image_dimension = 50;
        f.WriteTexture(tall_first ? 0 : 1, MakeLinearTexture(32, tall, pitch));
        f.WriteTexture(tall_first ? 1 : 0, MakeLinearTexture(32, low, pitch));
        f.cache->SynchronizeGraphicsDescriptors();
        std::array<ImageViewInOut, 2> views{{{.index = 0}, {.index = 1}}};
        f.cache->FillGraphicsImageViews<false>(views);
        for (const ImageViewInOut& in_out : views) {
            const TestBackend::ImageView& view = f.cache->GetImageView(in_out.id);
            const VideoCommon::ImageBase& image = (*view.images)[view.image_id];
            Check(image.aliased_images.empty(), "merged rows are not copied to or from an alias");
            Check(True(image.flags & VideoCommon::ImageFlagBits::MergedRows) ==
                      (view.size.height == tall),
                  "only the tall image has merged rows");
            VideoCommon::ImageBase written = image;
            written.flags |= VideoCommon::ImageFlagBits::GpuModified;
            written.flags &= ~VideoCommon::ImageFlagBits::CpuModified;
            Check(written.IsSafeDownload() == (view.size.height == low),
                  "merged rows are never written back to guest memory");
        }
    }
}

/// Stores to an image with merged rows are dropped, as nothing could write them back
void MergedStores() {
    constexpr uint32_t pitch = 1024;
    Fixture f;
    videoSettings.resolution_info = {};
    f.runtime.max_image_dimension = 50;
    f.WriteTexture(0, MakeLinearTexture(32, 128, pitch));
    f.WriteTexture(1, MakeLinearTexture(32, 40, pitch));
    f.cache->SynchronizeGraphicsDescriptors();
    VideoCommon::IR::ComputeCommand dispatch{};
    dispatch.texture_table = TABLE_ADDRESS;
    dispatch.texture_table_size = LAST_IMAGE + 1;
    dispatch.sampler_table = TABLE_ADDRESS + 0x10000;
    dispatch.sampler_table_size = 1;
    f.cache->SynchronizeComputeDescriptors(dispatch);
    for (const bool compute : {false, true}) {
        std::array<ImageViewInOut, 3> views{
            {{.index = 0, .blacklist = true}, {.index = 0}, {.index = 1, .blacklist = true}}};
        if (compute) {
            f.cache->FillComputeImageViews(views);
        } else {
            f.cache->FillGraphicsImageViews<true>(views);
        }
        Check(views[0].id == VideoCommon::NULL_IMAGE_VIEW_ID, "merged rows are not stored to");
        Check(views[1].id != VideoCommon::NULL_IMAGE_VIEW_ID, "merged rows are still sampled");
        Check(views[2].id != VideoCommon::NULL_IMAGE_VIEW_ID, "other images are stored to");
    }
}

/// The size of this texture in bytes wraps around to a small one
void WrappedSize() {
    Fixture f;
    videoSettings.resolution_info = {};
    f.WriteTexture(0, MakeLinearTexture(32, 0x10000, 0x10020));
    f.cache->SynchronizeGraphicsDescriptors();
    std::array<ImageViewInOut, 1> views{{{.index = 0}}};
    f.cache->FillGraphicsImageViews<false>(views);
    Check(views[0].id == VideoCommon::NULL_IMAGE_VIEW_ID, "a wrapped size is refused");
}

/// A target the host cannot hold is left unbound
void OversizedTarget() {
    Fixture f;
    videoSettings.resolution_info = {};
    f.runtime.max_image_dimension = 256;
    f.targets.colors[0] =
        Fixture::MakeSurface(SHARED_ADDRESS, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
    f.BindTargets();
    Check(!f.cache->CurrentRenderTargets().color_buffer_ids[0], "an oversized target is unbound");
    f.runtime.max_image_dimension = WIDTH;
    f.BindTargets();
    Check(static_cast<bool>(f.cache->CurrentRenderTargets().color_buffer_ids[0]),
          "a target of the largest size is bound");
}

/// The collector drops a target that smaller images drawn later overlap. What they do not cover is
/// only in the target.
void EvictOverlap(uint32_t piece_width, uint32_t pieces, bool covered) {
    Fixture f;
    videoSettings.resolution_info = {};
    const auto draw = [&f](GPUVAddr address, uint32_t width, uint32_t height) {
        f.targets.colors[0] =
            Fixture::MakeSurface(address, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
        f.targets.colors[0].width = width;
        f.targets.colors[0].height = height;
        f.BindTargets();
    };
    constexpr uint64_t block_row = uint64_t{WIDTH} * 4 * NATIVE_HEIGHT;
    draw(SHARED_ADDRESS, WIDTH, TARGET_HEIGHT);
    // The last block rows first: the target begins with the bytes nothing else covers
    for (uint32_t piece = 0; piece < pieces; ++piece) {
        draw(SHARED_ADDRESS + block_row * (2 - piece), piece_width, NATIVE_HEIGHT);
    }
    f.UnbindTargets();
    Check(f.cache->IsRegionGpuModified(SHARED_ADDRESS, 0x1000), "the target is only in the GPU");
    f.memory.physical.bytes[SHARED_ADDRESS] = 0;
    TestBackend::Image::downloads = 0;
    f.runtime.finishes = 0;
    for (uint32_t frame = 0; frame < 400; ++frame) {
        f.cache->TickFrame();
    }
    const bool written_back =
        f.memory.physical.bytes[SHARED_ADDRESS] == TestBackend::Image::HOST_CONTENTS;
    if (covered) {
        Check(TestBackend::Image::downloads == 0 && !written_back,
              "a target newer images cover is dropped without a readback");
    } else {
        Check(written_back, "the only copy of a target survives the collector");
        Check(!f.cache->IsRegionGpuModified(SHARED_ADDRESS, 0x1000), "the target is dropped after that");
        Check(TestBackend::Image::downloads == 1, "it is read back once");
    }
    Check(f.runtime.finishes == 0, "the collector does not wait for the GPU");
}

void EvictedOverlap() {
    EvictOverlap(WIDTH / 2, 2, false);
}

void EvictedCoveredOverlap() {
    EvictOverlap(WIDTH, 3, true);
}

/// Dynamic resolution leaves several large targets behind at once. The staging pool can hand out
/// buffers larger than what they need, which must not lift the limit of the readback queue.
void EvictLargeOverlaps(size_t staging_scale, size_t expected_queue_mib, uint32_t max_in_a_frame) {
    Fixture f;
    videoSettings.resolution_info = {};
    constexpr uint32_t wide = 2048;
    constexpr uint32_t targets = 4;
    constexpr uint64_t stride = 0x400000;
    constexpr uint64_t block_row = uint64_t{wide} * 4 * NATIVE_HEIGHT;
    constexpr size_t mib = size_t{1} << 20;
    f.runtime.deferred_scale = staging_scale;
    const auto draw = [&f](GPUVAddr address, uint32_t width, uint32_t height) {
        f.targets.colors[0] =
            Fixture::MakeSurface(address, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
        f.targets.colors[0].width = width;
        f.targets.colors[0].height = height;
        f.BindTargets();
    };
    for (uint32_t i = 0; i < targets; ++i) {
        const GPUVAddr address = SHARED_ADDRESS + i * stride;
        draw(address, wide, TARGET_HEIGHT);
        draw(address + block_row * 2, wide / 2, NATIVE_HEIGHT);
        draw(address + block_row, wide / 2, NATIVE_HEIGHT);
        f.memory.physical.bytes[address] = 0;
    }
    f.UnbindTargets();
    size_t most_queued = 0;
    uint32_t written = 0;
    uint32_t most_in_a_frame = 0;
    for (uint32_t frame = 0; frame < 400; ++frame) {
        f.cache->TickFrame();
        most_queued = std::max(most_queued, f.runtime.deferred_bytes);
        uint32_t now = 0;
        for (uint32_t i = 0; i < targets; ++i) {
            now += f.memory.physical.bytes[SHARED_ADDRESS + i * stride] ==
                   TestBackend::Image::HOST_CONTENTS;
        }
        most_in_a_frame = std::max(most_in_a_frame, now - written);
        written = now;
    }
    Check(most_queued == expected_queue_mib * mib, "a full queue takes no other readback");
    Check(f.runtime.deferred_bytes == 0, "every staging buffer is given back");
    Check(written == targets, "every target is written back");
    Check(most_in_a_frame <= max_in_a_frame, "large targets are written back in different frames");
    Check(f.runtime.finishes == 0, "the collector does not wait for the GPU");
}

void EvictedOverlapsStayUnderTheLimit() {
    // 40 MiB for each target: the second one takes the queue from under 64 MiB to above it
    EvictLargeOverlaps(10, 80, 2);
}

void EvictedOverlapsAreSpread() {
    // All four targets are read back at once, and three of them hold less than 8 MiB
    EvictLargeOverlaps(1, 16, 3);
}

/// Evicting a texture updates the shared memory account right away and counts a later re-upload.
void EvictedReuploadAndAccount() {
    Fixture f;
    videoSettings.resolution_info = {};
    VideoCommon::MemoryUsageAccount account;
    account.Configure(4ULL << 30, false);
    account.SetBufferBytes(100ULL << 20);
    f.cache->SetMemoryUsageAccount(&account);

    TICEntry texture = MakeLinearTexture(64, 64, 256);
    f.WriteTexture(0, texture);
    f.LookUpTexture(0);
    f.cache->TickFrame();
    const uint64_t usage_before = account.CurrentUsage();
    Check(usage_before > (100ULL << 20), "texture and buffer bytes are both counted once");

    // Advance past the 300-frame normal eviction window so the collector evicts the idle texture.
    for (uint32_t frame = 0; frame < 350; ++frame) {
        f.cache->TickFrame();
    }
    const VideoCommon::EvictionReuploadCounter::Stats after_evict = f.cache->EvictionStats();
    Check(after_evict.evictions >= 1 && after_evict.reuploads == 0,
          "the collector records the texture eviction");
    Check(account.CurrentUsage() < usage_before && account.CurrentUsage() == (100ULL << 20),
          "the shared account reflects the texture eviction for the buffer cache");

    // Sampling the same guest texture again forces a re-upload and increments the counter.
    f.LookUpTexture(0);
    const VideoCommon::EvictionReuploadCounter::Stats after_reupload = f.cache->EvictionStats();
    Check(after_reupload.reuploads == 1 && after_reupload.reuploaded_bytes > 0,
          "re-uploading an evicted texture increments the re-upload counter");
}

/// A system short of RAM makes the collector let go of idle textures much sooner.
void EvictedSoonerWhenRamIsShort() {
    const auto frames_kept = [](uint64_t shortage) {
        Fixture f;
        videoSettings.resolution_info = {};
        VideoCommon::MemoryUsageAccount account;
        account.Configure(4ULL << 30, false);
        f.cache->SetMemoryUsageAccount(&account);
        f.runtime.system_memory_shortage = shortage;
        f.WriteTexture(0, MakeLinearTexture(64, 64, 256));
        f.LookUpTexture(0);
        uint32_t frame = 0;
        while (f.cache->EvictionStats().evictions == 0 && frame < 400) {
            f.cache->TickFrame();
            ++frame;
        }
        Check(account.CurrentUsage() == shortage, "the buffer cache sees the same shortage");
        return frame;
    };
    Check(frames_kept(0) > 290, "an idle texture stays for 300 frames");
    Check(frames_kept(3ULL << 30) < 40, "it goes first when RAM is short");
}

constexpr uint32_t TRIM_TARGETS = 100;
constexpr uint64_t TRIM_STRIDE = WIDTH / 2 * 4 * NATIVE_HEIGHT;
constexpr GPUVAddr TRIM_RECENT = SHARED_ADDRESS + TRIM_TARGETS * TRIM_STRIDE;

/// Targets left behind for 20 frames, then the picture on screen when the system asks for memory
struct TrimScene : Fixture {
    TrimScene() {
        videoSettings.resolution_info = {};
        for (uint32_t i = 0; i < TRIM_TARGETS; ++i) {
            Draw(Address(i));
            memory.physical.bytes[Address(i)] = 0;
        }
        UnbindTargets();
        for (uint32_t frame = 0; frame < 20; ++frame) {
            cache->TickFrame();
        }
        Draw(TRIM_RECENT);
        UnbindTargets();
        Check(Left() == TRIM_TARGETS, "no pressure: the targets stay");
        runtime.finishes = 0;
    }

    static GPUVAddr Address(uint32_t i) {
        return SHARED_ADDRESS + i * TRIM_STRIDE;
    }

    /// Nothing can read such a target back, so the guest memory does not have what it holds
    void DrawMultisampled(GPUVAddr address) {
        targets.colors[0] = MakeSurface(address, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
        targets.colors[0].width = WIDTH / 2;
        targets.colors[0].height = NATIVE_HEIGHT;
        targets.color_samples = 4;
        targets.depth_samples = 4;
        MarkTargetsDirty();
        cache->UpdateRenderTargets(false);
        UnbindTargets();
    }

    void Draw(GPUVAddr address) {
        targets.colors[0] = MakeSurface(address, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
        targets.colors[0].width = WIDTH / 2;
        targets.colors[0].height = NATIVE_HEIGHT;
        BindTargets();
    }

    uint32_t Left() {
        uint32_t left = 0;
        for (uint32_t i = 0; i < TRIM_TARGETS; ++i) {
            const bool is_dropped = !cache->IsRegionGpuModified(Address(i), 0x1000);
            Check(!is_dropped ||
                      memory.physical.bytes[Address(i)] == TestBackend::Image::HOST_CONTENTS,
                  "a dropped target is written back first");
            left += is_dropped ? 0 : 1;
        }
        return left;
    }
};

/// The system asks for memory back while the game is paused: no frame comes after it.
void TrimmedWhilePaused() {
    TrimScene f;
    f.cache->TrimMemory(true);
    Check(f.Left() == 0, "every idle target is dropped");
    Check(f.cache->IsRegionGpuModified(TRIM_RECENT, 0x1000), "a target of the last frames stays");
    Check(f.runtime.deferred_bytes == 0, "every staging buffer is given back");
    f.cache->TrimMemory(true);
    f.cache->TickFrame();
}

/// The last collection stopped in the middle of the list, and nothing after this place can go.
void TrimmedFromTheMiddle() {
    constexpr uint32_t visits = 128; // Of a collection without pressure
    constexpr GPUVAddr multisampled = CopyFixture::Destination + 0x400000;
    // A collection that stopped there ends the list at the next frame
    for (const uint32_t frames : {320U, 321U}) {
        TrimScene f;
        for (uint32_t i = TRIM_TARGETS + 1; i < visits; ++i) {
            f.Draw(TrimScene::Address(i));
            f.UnbindTargets();
        }
        f.DrawMultisampled(multisampled);
        for (uint32_t frame = 0; frame < frames; ++frame) {
            f.cache->TickFrame();
        }
        Check(f.Left() == TRIM_TARGETS, "without pressure, the collector leaves the targets");
        f.cache->TrimMemory(true);
        Check(f.Left() == 0, "the targets before this place are dropped too");
        Check(f.cache->IsRegionGpuModified(multisampled, 0x1000),
              "a target that can not be written back stays");
    }
}

/// The same while the game runs: no frame may be long.
void TrimmedOverTheNextFrames() {
    TrimScene f;
    f.cache->TrimMemory(false);
    Check(f.Left() == TRIM_TARGETS, "nothing goes in the middle of a frame");
    uint32_t left = TRIM_TARGETS;
    uint32_t frames = 0;
    for (; left > 1 && frames < 60; ++frames) {
        f.Draw(TrimScene::Address(0)); // In use again
        f.UnbindTargets();
        f.cache->TickFrame();
        const uint32_t now = f.Left();
        Check(left - now <= 40, "a frame only frees a few");
        left = now;
    }
    Check(left == 1 && f.cache->IsRegionGpuModified(TrimScene::Address(0), 0x1000),
          "only the target in use again stays");
    Check(frames > 2, "it takes several frames");
    Check(f.runtime.finishes == 0, "no frame waits for the GPU");
    for (uint32_t frame = 0; frame < 60; ++frame) {
        f.cache->TickFrame();
    }
    Check(f.cache->IsRegionGpuModified(TRIM_RECENT, 0x1000),
          "what goes unused later is not part of the request");
}

/// The game adds, removes and moves pages of a large sparse texture between draws, the first one
/// too: the image stays, holds what its memory has, and knows which images share this memory.
/// The texture is made of 128 pages.
void ChangeSparsePages(const TICEntry& sparse, VideoCommon::Extent3D num_blocks,
                       uint32_t bytes_per_block,
                       const std::optional<VideoCommon::TileLayout>& tile_layout) {
    const GPUVAddr address = sparse.Address();
    constexpr uint64_t page_size = 0x10000;
    constexpr uint32_t pages = 128;
    constexpr uint32_t slots = pages + 16;
    constexpr uint32_t shared_slot = 3;
    constexpr uint32_t unmapped = ~0U;
    Fixture f;
    videoSettings.resolution_info = {};
    VideoCommon::Coherence::Manager coherence;
    f.cache->SetCoherenceManager(&coherence);
    TestBackend::Image::keeps_texels = true;
    TestBackend::Image::tile_layout = tile_layout;
    for (uint32_t i = 0; i < slots * page_size; i += 4) {
        const uint32_t value = i * 2654435761U + 1;
        std::memcpy(f.memory.physical.bytes.data() + SHARED_ADDRESS + i, &value, sizeof(value));
    }
    // One page of its own: it shares no layout with the sparse texture
    TICEntry small = MakeTexture(SHARED_ADDRESS + shared_slot * page_size, 64);
    small.block_height.Assign(3);
    small.width_minus_one.Assign(255);
    f.WriteTexture(1, small);
    f.WriteTexture(0, sparse);

    std::array<uint32_t, pages> slot_of;
    slot_of.fill(unmapped);
    uint32_t seed = 7;
    const auto random = [&seed](uint32_t limit) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % limit;
    };
    const auto place = [&](uint32_t page, uint32_t slot) {
        const GPUVAddr page_address = address + page * page_size;
        f.cache->UnmapGPUMemory(f.gpu_memory->GetID(), page_address, page_size);
        if (slot == unmapped) {
            f.memory.gpu.Unmap(page_address, page_size);
        } else {
            f.memory.gpu.Map(page_address, SHARED_ADDRESS + slot * page_size, page_size);
        }
        slot_of[page] = slot;
    };
    const auto is_free = [&slot_of](uint32_t slot) {
        return std::ranges::find(slot_of, slot) == slot_of.end();
    };
    for (uint32_t page = 5; page < pages; page += 9) {
        place(page, page);
    }
    f.cache->UpdateSparseImages();
    std::vector<uint8_t> guest(pages * page_size);
    std::vector<uint8_t> expected(guest.size());
    VideoCommon::ImageId first_image{};
    uint32_t linked_rounds = 0;
    uint32_t moved_starts = 0;
    DAddr last_start = 0;
    // What the GPU read, and what it should have
    std::deque<std::pair<std::vector<uint8_t>, std::vector<uint8_t>>> reads;
    const auto submit = [&f, &reads] {
        f.runtime.Flush();
        for (const auto& [read, memory] : reads) {
            Check(read == memory, "the image holds its memory, and zeros elsewhere");
        }
        reads.clear();
    };
    for (uint32_t round = 0; round < 60; ++round) {
        const std::array<uint32_t, pages> old_slots = slot_of;
        for (uint32_t change = round == 0 ? 0 : 1 + random(12); change > 0; --change) {
            const uint32_t page = random(3) == 0 ? random(8) : random(pages);
            const uint32_t slot = random(4) == 0 ? shared_slot : random(slots);
            place(page, slot_of[page] != unmapped && random(2) == 0 ? unmapped
                        : is_free(slot)                             ? slot
                                                                    : slot_of[page]);
        }
        if (const std::array<uint32_t, pages>::iterator shared =
                std::ranges::find(slot_of, shared_slot);
             shared != slot_of.end()) {
            if (random(3) == 0) {
                place(static_cast<uint32_t>(shared - slot_of.begin()), unmapped);
            }
        } else if (random(3) == 0) {
            place(random(pages), shared_slot);
        }
        if (random(2) == 0) {
            // A CPU write to a page of the texture
            const uint32_t slot = random(slots);
            const DAddr written = SHARED_ADDRESS + slot * page_size + random(60) * 1024;
            f.cache->WriteMemory(written, 512, true);
            std::memset(f.memory.physical.bytes.data() + written, static_cast<int>(round), 512);
        }
        f.memory.physical.unprotected.clear();
        // Then any request for a staging buffer submits what is recorded so far
        f.runtime.out_of_staging = round % 4 == 3;
        f.cache->UpdateSparseImages();
        const auto holds = [&](const std::array<uint32_t, pages>& all, uint64_t written) {
            const uint32_t slot = static_cast<uint32_t>((written - SHARED_ADDRESS) / page_size);
            return std::ranges::find(all, slot) != all.end();
        };
        Check(std::ranges::none_of(f.memory.physical.unprotected,
                                   [&](uint64_t page) {
                                       return holds(old_slots, page) && holds(slot_of, page);
                                   }),
              "the CPU cannot write unseen to a page that the texture keeps");
        const VideoCommon::ImageId small_id = f.LookUpTexture(1).image_id;
        const TestBackend::ImageView& view = f.LookUpTexture(0);
        const TestBackend::Image& image = (*view.images)[view.image_id];
        const TestBackend::Image& small_image = (*view.images)[small_id];
        if (round == 0) {
            first_image = view.image_id;
        }
        Check(view.image_id == first_image, "the texture keeps its image");
        Check(image.tiles.has_value() == tile_layout.has_value(), "the host tiles are used");

        for (uint32_t slot = 0; slot < slots; ++slot) {
            for (uint64_t offset = 0; offset < page_size; offset += 4096) {
                const uint64_t page = SHARED_ADDRESS + slot * page_size + offset;
                Check(f.memory.physical.write_protected[page / 4096] ==
                          (slot == shared_slot || !is_free(slot)),
                      "CPU writes are seen in the pages of the textures, and only there");
            }
        }

        f.memory.gpu.ReadBlock(address, guest.data(), guest.size());
        Tegra::Texture::UnswizzleTexture(expected, guest, bytes_per_block, num_blocks.width,
                                         num_blocks.height, num_blocks.depth, sparse.block_height,
                                         sparse.block_depth, 1U << sparse.tile_width_spacing);
        image.Read(reads.emplace_back(std::vector<uint8_t>{}, expected).first);
        if (random(3) == 0) {
            submit();
        }
        if (image.tiles) {
            const uint32_t used = image.tiles->BoundBytes() / image.tiles->Layout().tile_bytes;
            Check(used < image.tiles->Count(), "only the tiles in use have memory");
        }

        const std::array<uint32_t, pages>::iterator start =
            std::ranges::find_if(slot_of, [](uint32_t s) { return s != unmapped; });
        const DAddr start_address = SHARED_ADDRESS + *start * page_size;
        Check(image.cpu_addr == start_address &&
                  image.cpu_addr_end == start_address + image.guest_size_bytes,
              "the image starts at its first page");
        moved_starts += start_address != last_start;
        last_start = start_address;

        const bool shares = !is_free(shared_slot);
        linked_rounds += shares;
        Check(image.overlapping_images.size() == (shares ? 1U : 0U) &&
                  small_image.overlapping_images.size() == image.overlapping_images.size(),
              "only images that share memory are linked, both ways");
        Check(!shares || (image.overlapping_images[0] == small_id &&
                          small_image.overlapping_images[0] == view.image_id),
              "they are linked to each other");
    }
    Check(linked_rounds > 10 && linked_rounds < 50, "the small texture was shared and not shared");
    Check(moved_starts > 10, "the first page moved");
    submit();
    // The collector removes the image, then the GPU ends the submissions that use it
    for (uint32_t frame = 0; frame < 800; ++frame) {
        f.cache->TickFrame();
        f.runtime.Flush();
    }
    Check(f.runtime.tile_gpu.pages_in_use == 0, "all the memory of the tiles is given back");
    TestBackend::Image::keeps_texels = false;
    TestBackend::Image::tile_layout.reset();
}

constexpr GPUVAddr SPARSE_ADDRESS = 0x4000000;

void SparsePages() {
    TICEntry texture = MakeTexture(SPARSE_ADDRESS, 1024);
    texture.width_minus_one.Assign(2047);
    ChangeSparsePages(texture, {2048, 1024, 1}, 4, std::nullopt);
}

TICEntry MakeCompressedTexture() {
    TICEntry texture = MakeTexture(SPARSE_ADDRESS, 2048);
    texture.format.Assign(Tegra::Texture::TextureFormat::BC7U);
    texture.width_minus_one.Assign(4095);
    return texture;
}

/// A host without tiles for the format
void SparsePagesCompressed() {
    ChangeSparsePages(MakeCompressedTexture(), {1024, 512, 1}, 16, std::nullopt);
}

void SparseTiles() {
    ChangeSparsePages(MakeCompressedTexture(), {1024, 512, 1}, 16,
                      VideoCommon::TileLayout{{256, 256, 1}, 0x10000, 1});
}

/// `spacing` 2 gives the pages the shape of the tiles
void ChangeVolume(uint32_t spacing) {
    TICEntry texture = MakeTexture(SPARSE_ADDRESS, 256);
    texture.format.Assign(Tegra::Texture::TextureFormat::DXT1);
    texture.texture_type.Assign(Tegra::Texture::TextureType::Texture3D);
    texture.width_minus_one.Assign(1023);
    texture.depth_minus_1.Assign(63);
    texture.block_height.Assign(1);
    texture.block_depth.Assign(4);
    texture.tile_width_spacing.Assign(spacing);
    ChangeSparsePages(texture, {256, 64, 64}, 8,
                      VideoCommon::TileLayout{{128, 64, 16}, 0x10000, 1});
}

void SparseVolume() {
    ChangeVolume(0);
}

void SparseVolumeAlignedPages() {
    ChangeVolume(2);
}

/// Tiles of the levels, up to those too small for them
void ImageTilesOfLevels() {
    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::BC7_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {1000, 600, 1};
    info.resources = {.levels = 10, .layers = 3};
    VideoCommon::ImageTiles tiles{info, {{256, 256, 1}, 0x10000, 2}};
    constexpr uint32_t per_layer = 4 * 3 + 2 * 2;
    Check(tiles.Count() == per_layer * 3, "tiles of two levels and three layers");
    const VideoCommon::ImageTile last = tiles.At(per_layer * 2 - 1);
    Check(last.level == 1 && last.layer == 1 && last.position == VideoCommon::Offset3D{1, 1, 0} &&
              last.offset == VideoCommon::Offset3D{256, 256, 0} &&
              last.extent == VideoCommon::Extent3D{244, 44, 1},
          "the last tile stops at the end of its level");
    std::vector<uint32_t> all(tiles.Count());
    std::iota(all.begin(), all.end(), 0U);
    const boost::container::small_vector<VideoCommon::BufferImageCopy, 16> copies =
        tiles.ClearCopies(all);
    const VideoCommon::ImageTiles::Change change = tiles.Update(copies);
    Check(change.added == all && change.removed.empty() && tiles.BoundBytes() == all.size() * 65536,
          "the copies over all the tiles need all of them");
    const std::array kept{copies[5], copies[per_layer + 13]};
    const VideoCommon::ImageTiles::Change fewer = tiles.Update(kept);
    Check(fewer.added.empty() && fewer.removed.size() == all.size() - 2 && tiles.IsBound(5) &&
              tiles.IsBound(per_layer + 13),
          "the others lose their memory");
    Check(!tiles.LacksMemory(), "all the tiles have their memory");
    tiles.Remove(5);
    tiles.Remove(5);
    Check(!tiles.IsBound(5) && tiles.BoundBytes() == 65536, "a tile without memory left");
    Check(tiles.LacksMemory(), "a tile lacks its memory");
    const VideoCommon::ImageTiles::Change again = tiles.Update(kept);
    Check(again.added == std::vector<uint32_t>{5} && again.removed.empty() && !tiles.LacksMemory(),
          "it is added again");
    const boost::container::small_vector<VideoCommon::BufferImageCopy, 16> tail =
        tiles.ClearTailCopies();
    Check(tail.size() == 8 * 3 && tail[0].image_extent == VideoCommon::Extent3D{250, 150, 1} &&
              tail[0].buffer_row_length == 252 && tail[7].image_extent.width == 1 &&
              tail[8].image_subresource.base_layer == 1,
          "the small levels are cleared whole");
}

void ChangesOfTileMemory() {
    using Changes = VideoCommon::TileChanges<int, uint32_t>;
    constexpr int image = 1;
    constexpr int other = 2;
    std::vector<uint32_t> freed;
    const auto free = [&freed](uint32_t memory) { freed.push_back(memory); };
    const auto all_done = [](uint64_t) { return true; };
    Changes changes;
    // A deleted image keeps its tiles: no submission can change it after its last one
    changes.Unmap(image, 3, {}, 30, 5);
    changes.Unmap(other, 4, {}, 40, 5);
    changes.TakeBackAll(image, [](uint32_t index, uint32_t memory) {
        Check(index == 3 && memory == 30, "the tile that still has its memory");
    });
    Check(changes.Take(5).empty(), "the commands of the submission can read the tiles");
    const std::vector<Changes::Change> taken = changes.Take(6);
    Check(taken.size() == 1 && taken[0].image == other && !taken[0].is_mapped,
          "only the other image changes");
    // The host could not unmap it: its memory stays
    changes.KeepMemory(taken);
    changes.Forget(image, std::array<uint32_t, 1>{30}, 7);
    changes.Reclaim(all_done, free);
    Check(freed == std::vector<uint32_t>{30}, "the memory of a tile that has it is not freed");
    changes.ReclaimAll(free);
    changes.ReclaimAll(free);
    Check(freed == std::vector<uint32_t>{30, 40}, "all the memory is freed once at the end");
}

/// The host has no memory for a tile: it gets some, and its contents, once the game writes to the
/// texture again
void SparseTileWithoutMemory() {
    constexpr uint64_t page_size = 0x10000;
    Fixture f;
    videoSettings.resolution_info = {};
    VideoCommon::Coherence::Manager coherence;
    f.cache->SetCoherenceManager(&coherence);
    TestBackend::Image::keeps_texels = true;
    TestBackend::Image::tile_layout = VideoCommon::TileLayout{{256, 256, 1}, 0x10000, 1};
    std::memset(f.memory.physical.bytes.data() + SHARED_ADDRESS, 0x11, page_size);
    f.memory.gpu.Map(SPARSE_ADDRESS, SHARED_ADDRESS, page_size);
    f.WriteTexture(0, MakeCompressedTexture());

    const auto count_written = [&f] {
        const TestBackend::ImageView& view = f.LookUpTexture(0);
        std::vector<uint8_t> contents;
        (*view.images)[view.image_id].Read(contents);
        f.runtime.Flush();
        const size_t written = std::ranges::count(contents, uint8_t{0x11});
        Check(written + std::ranges::count(contents, uint8_t{0}) == contents.size(),
              "zeros elsewhere");
        return written;
    };
    f.runtime.tile_gpu.missing_pages = 1;
    Check(count_written() < page_size, "a tile has no memory");
    f.cache->WriteMemory(SHARED_ADDRESS, 512, true);
    Check(count_written() == page_size, "the whole tile is uploaded");
    TestBackend::Image::keeps_texels = false;
    TestBackend::Image::tile_layout.reset();
}

void MemoryBlocksOfTiles() {
    using Run = VideoCommon::TileBlocks::Run;
    VideoCommon::TileBlocks blocks;
    Check(!blocks.Allocate(1), "no memory without a block");
    Check(blocks.AddBlock() == 0 && !blocks.Allocate(65) && !blocks.Allocate(0),
          "a run fits in a block");
    const Run whole = blocks.Allocate(64).value_or(Run{});
    Check(whole.first == 0 && whole.count == 64 && !blocks.Allocate(1),
          "a run can fill its block");
    Check(blocks.Free(whole) && blocks.NumEmpty() == 1, "the block is empty again");

    std::vector<Run> runs;
    for (uint32_t i = 0; i < 64; ++i) {
        runs.push_back(blocks.Allocate(1).value_or(Run{}));
        Check(runs.back() && runs.back().first == i, "each tile has its own place");
    }
    Check(!blocks.Free(runs[10]) && !blocks.Free(runs[12]) && !blocks.Free(runs[13]),
          "the block still has tiles");
    Check(blocks.AddBlock() == 1, "a second block");
    const Run two = blocks.Allocate(2).value_or(Run{});
    const Run three = blocks.Allocate(3).value_or(Run{});
    Check(two.block == 0 && two.first == 12 && two.count == 2 && three.block == 1 &&
              three.count == 3,
          "a run takes the first hole that is long enough");
    Check(blocks.Free(three), "the second block is empty");
    blocks.RemoveBlock(1);
    Check(blocks.NumEmpty() == 0 && !blocks.Allocate(3), "a removed block has no memory");
    Check(blocks.AddBlock() == 1, "its number is used again");
}

/// A barrier of the game ends the pass at the first draw that reads what the pass wrote, and only
/// there. The setting that skips the loops a game does not ask for changes nothing to it.
void PassKeptAtBarrier() {
    for (const bool every_loop : {true, false}) {
        videoSettings.barrier_feedback_loops = every_loop;
        Fixture f;
        f.WriteTexture(0, MakeTexture(SHARED_ADDRESS, TARGET_HEIGHT));
        f.WriteTexture(1, MakeTexture(OTHER_ADDRESS, TARGET_HEIGHT));
        f.WriteTexture(2, MakeTexture(SHARED_ADDRESS, TEXTURE_HEIGHT));
        f.targets.colors[0] =
            Fixture::MakeSurface(SHARED_ADDRESS, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
        f.BindTargets();
        // Whether a draw that samples the texture ends the pass
        const auto ends_pass = [&](uint32_t index, bool dimensions_only = false) {
            std::array<ImageViewInOut, 1> views{
                {{.index = index, .dimensions_only = dimensions_only}}};
            f.cache->SynchronizeGraphicsDescriptors();
            f.cache->FillGraphicsImageViews<true>(views);
            const uint64_t before = f.runtime.passes;
            f.cache->CheckFeedbackLoop(views);
            return f.runtime.passes != before;
        };
        Check(!f.cache->DeferReadBarrier(), "a pass with writes the cache does not know has to end");
        Check(!ends_pass(0), "nothing was written yet");

        f.cache->MarkRenderTargetsWritten(1, false);
        Check(f.cache->DeferReadBarrier() && f.runtime.passes == 0, "the barrier keeps the pass");
        Check(!ends_pass(1), "a draw reading another texture keeps it");
        Check(!ends_pass(0, true), "so does a draw reading only the size of the target");
        f.cache->MarkRenderTargetsWritten(1, false);
        Check(ends_pass(0), "a draw reading the target ends it");
        Check(!ends_pass(0), "the next one reads what is in memory");

        f.cache->MarkRenderTargetsWritten(1, false);
        Check(f.cache->DeferReadBarrier() && ends_pass(2), "so does one reading an alias of it");
        f.cache->MarkRenderTargetsWritten(1, false);
        Check(ends_pass(0) == every_loop, "without a barrier the setting decides");
    }
    videoSettings.barrier_feedback_loops = true;
}

/// Work moved ahead of the submission being recorded must not read a texture this submission fills,
/// whatever fills it: a draw, an upload, a copy or a change of scale.
void WrittenInSubmission() {
    Fixture f;
    f.WriteTexture(0, MakeTexture(SHARED_ADDRESS, TEXTURE_HEIGHT));
    f.WriteTexture(1, MakeTexture(OTHER_ADDRESS, TARGET_HEIGHT));
    // Binds the texture as a draw does, then asks about it
    const auto written = [&](uint32_t index) {
        std::array<ImageViewInOut, 1> views{{{.index = index}}};
        f.cache->SynchronizeGraphicsDescriptors();
        f.cache->FillGraphicsImageViews<false>(views);
        return f.cache->AreViewsWrittenInSubmission(views);
    };
    Check(written(0) && written(1), "a new texture is filled by this submission");
    f.runtime.Flush();
    Check(!written(0) && !written(1), "the next one finds it filled");

    f.cache->WriteMemory(f.memory.gpu.GpuToCpuAddress(SHARED_ADDRESS).value(), 0x1000);
    Check(written(0), "the game changed it: it is uploaded again");
    Check(!written(1), "not the others");
    f.runtime.Flush();
    Check(!written(0), "the upload is over");

    f.targets.colors[0] =
        Fixture::MakeSurface(OTHER_ADDRESS, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
    f.BindTargets();
    f.runtime.Flush();
    Check(!written(1), "a target that nothing was drawn to keeps its contents");
    f.cache->MarkRenderTargetsWritten(1, false);
    f.BindTargets();
    Check(written(1), "a draw writes its target");
    Check(!written(0), "and only it");
    f.UnbindTargets();
    f.runtime.Flush();

    f.DrawScaledTarget(SHARED_ADDRESS);
    Check(written(0), "an alias of a target is copied from it, or rescaled like it");
    f.runtime.Flush();
    Check(!written(0), "once");

    std::array<ImageViewInOut, 1> none{{{.id = VideoCommon::NULL_IMAGE_VIEW_ID}}};
    Check(!f.cache->AreViewsWrittenInSubmission(none), "the null texture is never written");
}

/// Taking memory for an upload or a copy can submit the work recorded before it. What fills the
/// texture is then in the submission that follows.
void WrittenAfterSubmit() {
    const auto written = [](Fixture& f, uint32_t index) {
        std::array<ImageViewInOut, 1> views{{{.index = index}}};
        f.cache->SynchronizeGraphicsDescriptors();
        f.cache->FillGraphicsImageViews<false>(views);
        return f.cache->AreViewsWrittenInSubmission(views);
    };
    {
        Fixture f;
        f.runtime.out_of_staging = true;
        f.WriteTexture(0, MakeTexture(SHARED_ADDRESS, TEXTURE_HEIGHT));
        Check(written(f, 0) && f.runtime.finishes != 0, "a new texture, after its staging buffer");
        f.runtime.Flush();
        f.cache->WriteMemory(f.memory.gpu.GpuToCpuAddress(SHARED_ADDRESS).value(), 0x1000);
        Check(written(f, 0), "a changed texture, after its staging buffer");
        f.runtime.Flush();
        Check(!written(f, 0), "the next submission finds it filled");
    }
    {
        // A target of one layer is copied to the array that replaces it
        Fixture f;
        f.targets.colors[0] =
            Fixture::MakeSurface(SHARED_ADDRESS, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
        f.targets.colors[0].height = NATIVE_HEIGHT;
        f.BindTargets();
        f.cache->MarkRenderTargetsWritten(1, false);
        f.UnbindTargets();
        f.runtime.Flush();
        TICEntry layers = MakeTexture(SHARED_ADDRESS, NATIVE_HEIGHT);
        layers.texture_type.Assign(Tegra::Texture::TextureType::Texture2DArray);
        layers.depth_minus_1.Assign(1);
        f.WriteTexture(0, layers);
        f.runtime.out_of_staging = true;
        const uint32_t copies = f.runtime.copies;
        Check(written(f, 0) && f.runtime.copies != copies, "an image that replaces others");
    }
    {
        // An alias of a target is copied from it
        Fixture f;
        videoSettings.resolution_info = {};
        f.WriteTexture(0, MakeTexture(SHARED_ADDRESS, TEXTURE_HEIGHT));
        Check(written(f, 0), "a new texture");
        f.targets.colors[0] =
            Fixture::MakeSurface(SHARED_ADDRESS, VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM);
        f.BindTargets();
        f.cache->MarkRenderTargetsWritten(1, false);
        f.UnbindTargets();
        f.runtime.Flush();
        f.runtime.out_of_staging = true;
        const uint32_t copies = f.runtime.copies;
        Check(written(f, 0) && f.runtime.copies != copies, "an alias, after its staging buffer");
    }
}

/// One depth buffer mapped at two GPU addresses, as 1x and as MSAA: the MSAA texture is filled from
/// the 1x target
void WrittenDepthAlias() {
    constexpr GPUVAddr msaa_address = 0x80000000;
    Fixture f;
    videoSettings.resolution_info = {};
    f.memory.gpu.Map(msaa_address, f.memory.gpu.GpuToCpuAddress(SHARED_ADDRESS).value(), 0x200000);
    TICEntry depth = MakeTexture(msaa_address, TARGET_HEIGHT / 2);
    depth.format.Assign(Tegra::Texture::TextureFormat::Z32);
    depth.r_type.Assign(Tegra::Texture::ComponentType::FLOAT);
    depth.g_type.Assign(Tegra::Texture::ComponentType::FLOAT);
    depth.b_type.Assign(Tegra::Texture::ComponentType::FLOAT);
    depth.a_type.Assign(Tegra::Texture::ComponentType::FLOAT);
    depth.width_minus_one.Assign(WIDTH / 2 - 1);
    depth.msaa_mode.Assign(Tegra::Texture::MsaaMode::Msaa2x2);
    f.WriteTexture(0, depth);
    const auto written = [&] {
        std::array<ImageViewInOut, 1> views{{{.index = 0}}};
        f.cache->SynchronizeGraphicsDescriptors();
        f.cache->FillGraphicsImageViews<false>(views);
        return f.cache->AreViewsWrittenInSubmission(views);
    };
    Check(written(), "a new texture");
    f.targets.depth = Fixture::MakeSurface(SHARED_ADDRESS, VideoCore::Surface::PixelFormat::D32_FLOAT);
    f.BindTargets();
    f.cache->MarkRenderTargetsWritten(0, true);
    f.UnbindTargets();
    f.runtime.Flush();
    const uint32_t copies = f.runtime.depth_alias_copies;
    Check(written(), "the MSAA texture is filled from the target");
    Check(f.runtime.depth_alias_copies == copies + 1, "by one copy");
    f.runtime.Flush();
    Check(!written() && f.runtime.depth_alias_copies == copies + 1, "once");
}

/// Once all the memory of a sparse image is written again, nothing the GPU wrote stays: pages
/// without memory read as zero
void SparseHolesWrittenByTheGpu() {
    constexpr GPUVAddr address = 0x4000000;
    constexpr size_t page_size = 0x10000;
    Fixture f;
    videoSettings.resolution_info = {};
    VideoCommon::Coherence::Manager coherence;
    f.cache->SetCoherenceManager(&coherence);
    TestBackend::Image::keeps_texels = true;
    std::memset(f.memory.physical.bytes.data() + SHARED_ADDRESS, 0x11, page_size);
    f.memory.gpu.Map(address, SHARED_ADDRESS, page_size);
    TICEntry sparse = MakeTexture(address, 1024);
    sparse.width_minus_one.Assign(2047);
    f.WriteTexture(0, sparse);

    const TestBackend::ImageView& view = f.LookUpTexture(0);
    const VideoCommon::ImageId image_id = view.image_id;
    TestBackend::Image& image = const_cast<TestBackend::Image&>((*view.images)[image_id]);
    const size_t size = image.texels.size() * sizeof(image.texels[0]);
    const auto count = [&image, size](uint8_t value) {
        const uint8_t* const bytes = reinterpret_cast<const uint8_t*>(image.texels.data());
        return static_cast<size_t>(std::count(bytes, bytes + size, value));
    };
    Check(count(0x11) == page_size && count(0) == size - page_size, "one page has memory");

    std::memset(image.texels.data(), 0xAA, size);
    f.cache->MarkModification(image_id);
    f.cache->WriteMemory(SHARED_ADDRESS, page_size, false);
    Check(f.LookUpTexture(0).image_id == image_id, "the texture keeps its image");
    Check(count(0x11) == page_size && count(0) == size - page_size,
          "the parts without memory are cleared again");
    TestBackend::Image::keeps_texels = false;
}

using VideoCore::Surface::PixelFormat;

/// A backend whose images are made for their own format, and the storages they gave up since
struct LimitedFormats : Fixture {
    LimitedFormats() {
        videoSettings.resolution_info = {};
        runtime.limits_view_formats = true;
        targets.color_samples = 1;
        targets.depth_samples = 1;
        targets.render_width = WIDTH;
        targets.render_height = TARGET_HEIGHT;
    }

    void SetTarget(PixelFormat format) {
        targets.colors[0] = MakeSurface(SHARED_ADDRESS, format);
    }

    /// The order of a draw: descriptors are written from the views, then the targets are bound
    template <size_t N>
    void Draw(std::array<ImageViewInOut, N>& views) {
        cache->SynchronizeGraphicsDescriptors();
        cache->FillGraphicsImageViews<true>(views);
        std::array<uint32_t, N> written{};
        for (size_t i = 0; i < N; ++i) {
            const TestBackend::ImageView& view = cache->GetImageView(views[i].id);
            Check(view.IsCurrent(), "descriptors are written with the current storage");
            written[i] = view.storage;
        }
        cache->UpdateRenderTargets(false);
        for (size_t i = 0; i < N; ++i) {
            const TestBackend::ImageView& view = cache->GetImageView(views[i].id);
            Check(view.IsCurrent() && view.storage == written[i],
                  "binding the targets leaves the storage in the descriptors");
        }
        CheckTargetBound();
    }

    void CheckTargetBound() {
        const ImageViewId target = cache->CurrentRenderTargets().color_buffer_ids[0];
        Check(static_cast<bool>(target), "the target is bound");
        if (target) {
            const TestBackend::ImageView& view = cache->GetImageView(target);
            Check(view.IsCurrent() && view.format == targets.colors[0].format,
                  "the target is a view of the current storage in its own format");
        }
    }

    uint32_t Replaced() const {
        return TestBackend::Image::replaced_storages - replaced_before;
    }

    uint32_t replaced_before{TestBackend::Image::replaced_storages};
};

TICEntry MakeUintTexture(GPUVAddr address, uint32_t height) {
    TICEntry tic = MakeTexture(address, height);
    tic.format.Assign(Tegra::Texture::TextureFormat::R32);
    tic.r_type.Assign(Tegra::Texture::ComponentType::UINT);
    tic.g_type.Assign(Tegra::Texture::ComponentType::UINT);
    tic.b_type.Assign(Tegra::Texture::ComponentType::UINT);
    tic.a_type.Assign(Tegra::Texture::ComponentType::UINT);
    return tic;
}

void OwnFormatKeepsStorage() {
    LimitedFormats f;
    f.WriteTexture(0, MakeTexture(SHARED_ADDRESS, TARGET_HEIGHT));
    std::array<ImageViewInOut, 1> views{
        {{.index = 0, .storage_format = Shader::ImageFormat::Typeless}}};
    f.SetTarget(PixelFormat::A8B8G8R8_UNORM);
    f.MarkTargetsDirty();
    f.Draw(views);
    Check(f.Replaced() == 0, "views in the format of the image keep its storage");
}

void UnlimitedBackendKeepsStorage() {
    LimitedFormats f;
    f.runtime.limits_view_formats = false;
    f.WriteTexture(0, MakeTexture(SHARED_ADDRESS, TARGET_HEIGHT));
    std::array<ImageViewInOut, 1> views{
        {{.index = 0, .storage_format = Shader::ImageFormat::R32_UINT}}};
    f.SetTarget(PixelFormat::R32_UINT);
    f.MarkTargetsDirty();
    f.Draw(views);
    Check(f.Replaced() == 0, "a backend without limits never replaces storage");
}

void TargetInAnotherFormat() {
    LimitedFormats f;
    f.WriteTexture(0, MakeTexture(SHARED_ADDRESS, TARGET_HEIGHT));
    std::array<ImageViewInOut, 1> views{{{.index = 0}}};
    f.SetTarget(PixelFormat::A8B8G8R8_UNORM);
    f.MarkTargetsDirty();
    f.Draw(views);
    f.SetTarget(PixelFormat::R32_UINT);
    f.MarkTargetsDirty();
    f.Draw(views);
    Check(f.Replaced() == 1, "a target in another format replaces the storage");
    for (const PixelFormat format : {PixelFormat::A8B8G8R8_UNORM, PixelFormat::R32_UINT}) {
        f.SetTarget(format);
        f.MarkTargetsDirty();
        f.Draw(views);
    }
    Check(f.Replaced() == 1, "once");
}

void RuntimeViewReplacement() {
    LimitedFormats f;
    f.WriteTexture(0, MakeTexture(SHARED_ADDRESS, TARGET_HEIGHT));
    f.cache->SynchronizeGraphicsDescriptors();
    const RuntimeTextureTable& table = f.cache->PrepareGraphicsTextureTable(1, 1);
    const uint64_t version = table.version;
    const uint32_t storage = f.cache->GetImageView(table.views[0]).storage;
    f.SetTarget(PixelFormat::R32_UINT);
    f.BindTargets();
    f.cache->SynchronizeGraphicsDescriptors();
    f.cache->PrepareGraphicsTextureTable(1, 1);
    Check(f.cache->GetImageView(table.views[0]).storage != storage && table.version != version,
          "replacing storage republishes even a reused view ID");
}

void ComputeBetweenDraws() {
    Fixture f;
    videoSettings.resolution_info = {};
    WriteAliasedTable(f);
    const auto prepare = [&]() -> const RuntimeTextureTable& {
        f.cache->SynchronizeGraphicsDescriptors();
        const RuntimeTextureTable& table = f.cache->PrepareGraphicsTextureTable(LAST_IMAGE + 1, 1);
        f.CheckTable(table, ALIASED_TABLE);
        return table;
    };
    const RuntimeTextureTable& table = prepare();
    f.targets.colors[0] = Fixture::MakeSurface(OTHER_ADDRESS, PixelFormat::A8B8G8R8_UNORM);
    f.BindTargets();
    // Start the frame with a synchronized alias, then write again without changing targets.
    f.cache->TickFrame();
    prepare();
    const ImageViewId target = f.cache->CurrentRenderTargets().color_buffer_ids[0];
    f.cache->MarkModification(f.cache->GetImageView(target).image_id);
    f.cache->MarkRenderTargetsWritten(1, false);
    const auto dirty = [&] {
        return f.cache->GetImage(f.cache->GetImageView(table.views[1]).image_id).aliases_dirty;
    };
    Check(dirty(), "a second write to the bound target leaves the alias dirty");
    VideoCommon::IR::ComputeCommand compute{};
    compute.texture_table = TABLE_ADDRESS;
    compute.texture_table_size = 1;
    compute.sampler_table = TABLE_ADDRESS + 0x10000;
    compute.sampler_table_size = 1;
    f.cache->SynchronizeComputeDescriptors(compute);
    f.cache->PrepareComputeTextureTable(compute, 1, 1);
    Check(dirty(), "the compute table does not include this alias");
    const uint32_t before = f.runtime.copies;
    f.UnbindTargets();
    prepare();
    Check(f.runtime.copies == before + 1, "compute did not consume the graphics alias update");
}

void NewTargetInAnotherFormat() {
    LimitedFormats f;
    f.WriteTexture(0, MakeTexture(SHARED_ADDRESS, TARGET_HEIGHT));
    std::array<ImageViewInOut, 1> views{{{.index = 0}}};
    f.SetTarget(PixelFormat::R32_UINT);
    f.MarkTargetsDirty();
    f.Draw(views);
    Check(f.Replaced() == 1, "the first draw of an image settles both formats");
}

/// Pipelines with large descriptor arrays and DrawTexture bind the targets before the lookups
void TextureOfBoundTarget() {
    LimitedFormats f;
    f.WriteTexture(0, MakeUintTexture(SHARED_ADDRESS, TARGET_HEIGHT));
    f.SetTarget(PixelFormat::A8B8G8R8_UNORM);
    f.BindTargets();
    const ImageViewId target = f.cache->CurrentRenderTargets().color_buffer_ids[0];
    f.cache->SynchronizeGraphicsDescriptors();
    Check(f.cache->GetImageView(uint32_t{0}).IsCurrent(), "the texture reads the new storage");
    Check(f.Replaced() == 1, "a texture in another format replaces the storage");
    Check(f.cache->CurrentRenderTargets().color_buffer_ids[0] == target,
          "the target stays bound with the same view");
    f.CheckTargetBound();
}

void StorageImageInAnotherFormat() {
    LimitedFormats f;
    f.WriteTexture(0, MakeTexture(OTHER_ADDRESS, TARGET_HEIGHT));
    std::array<ImageViewInOut, 2> views{
        {{.index = 0},
         {.index = 0, .blacklist = true, .storage_format = Shader::ImageFormat::R32_UINT}}};
    f.SetTarget(PixelFormat::A8B8G8R8_UNORM);
    f.MarkTargetsDirty();
    f.Draw(views);
    Check(f.Replaced() == 1, "the format a shader declares counts");
    f.Draw(views);
    Check(f.Replaced() == 1, "once");
}

void StorageImageWithoutImage() {
    TICEntry buffer = MakeTexture(OTHER_ADDRESS, 1);
    buffer.header_version.Assign(Tegra::Texture::TICHeaderVersion::OneDBuffer);
    buffer.texture_type.Assign(Tegra::Texture::TextureType::Texture1DBuffer);
    for (const bool limits_view_formats : {false, true}) {
        LimitedFormats f;
        f.runtime.limits_view_formats = limits_view_formats;
        f.WriteTexture(1, buffer);
        std::array<ImageViewInOut, 2> views{
            {{.index = 0, .storage_format = Shader::ImageFormat::R32_UINT},
             {.index = 1, .storage_format = Shader::ImageFormat::R32_UINT}}};
        f.cache->SynchronizeGraphicsDescriptors();
        f.cache->FillGraphicsImageViews<true>(views);
        Check(views[0].id == VideoCommon::NULL_IMAGE_VIEW_ID, "an empty descriptor is a null view");
        Check(f.cache->GetImageView(views[1].id).IsBuffer(), "a buffer descriptor is a buffer view");
        Check(f.Replaced() == 0, "views without an image replace nothing");
    }
}

/// Converting depth to color draws to an RGBA8 view of the texture being looked up
void TextureConvertedFromDepth() {
    LimitedFormats f;
    f.runtime.converts_depth_by_drawing = true;
    f.WriteTexture(0, MakeUintTexture(SHARED_ADDRESS, TEXTURE_HEIGHT));
    std::array<ImageViewInOut, 1> views{{{.index = 0}}};
    f.cache->SynchronizeGraphicsDescriptors();
    f.cache->FillGraphicsImageViews<false>(views);
    f.targets.depth = Fixture::MakeSurface(SHARED_ADDRESS, PixelFormat::S8_UINT_D24_UNORM);
    f.BindTargets();
    f.cache->MarkRenderTargetsWritten(0, true);
    f.UnbindTargets();
    f.cache->SynchronizeGraphicsDescriptors();
    f.cache->FillGraphicsImageViews<false>(views);
    Check(f.Replaced() == 1, "the conversion replaces the storage");
    Check(views[0].id != VideoCommon::NULL_IMAGE_VIEW_ID &&
              f.cache->GetImageView(views[0].id).IsCurrent(),
          "the lookup finds the texture on its new storage");
}

void MergedImageKeepsFormats() {
    LimitedFormats f;
    f.targets.colors[0] = Fixture::MakeSurface(SHARED_ADDRESS, PixelFormat::A8B8G8R8_UNORM);
    f.targets.colors[0].height = NATIVE_HEIGHT;
    f.BindTargets();
    TICEntry array = MakeUintTexture(SHARED_ADDRESS, NATIVE_HEIGHT);
    array.texture_type.Assign(Tegra::Texture::TextureType::Texture2DArray);
    array.depth_minus_1.Assign(1);
    f.WriteTexture(0, array);
    std::array<ImageViewInOut, 1> views{{{.index = 0}}};
    f.Draw(views);
    Check(f.cache->GetImageView(views[0].id).image_id ==
              f.cache->GetImageView(f.cache->CurrentRenderTargets().color_buffer_ids[0]).image_id,
          "the texture lookup merged the target into its array");
    Check(f.Replaced() == 0, "the merged image is made for the formats of both");
}

/// The first view must survive the lookup of the second
void BlitWithinImage() {
    LimitedFormats f;
    f.SetTarget(PixelFormat::A8B8G8R8_UNORM);
    f.BindTargets();
    const VideoCommon::IR::BlitSurface source{
        .address = SHARED_ADDRESS,
        .format = PixelFormat::A8B8G8R8_UNORM,
        .width = WIDTH,
        .height = TARGET_HEIGHT,
        .depth = 1,
        .block_height = BLOCK_HEIGHT,
    };
    VideoCommon::IR::BlitSurface destination = source;
    destination.format = PixelFormat::B8G8R8A8_UNORM;
    const VideoCommon::IR::BlitConfig config{
        .operation = VideoCommon::IR::BlitOperation::SrcCopy,
        .filter = VideoCommon::IR::BlitFilter::Bilinear,
        .must_accelerate = true,
        .dst_x1 = WIDTH / 2,
        .dst_y1 = TARGET_HEIGHT / 2,
        .src_x1 = WIDTH,
        .src_y1 = TARGET_HEIGHT,
    };
    f.runtime.blit_views_current = false;
    Check(f.cache->BlitImage(destination, source, config), "the blit runs on the GPU");
    Check(f.Replaced() == 1, "the second format replaces the storage");
    Check(f.runtime.blit_views_current, "both views of the blit use the new storage");
}

struct Scenario {
    const char* name;
    void (*run)();
};

constexpr std::array<Scenario, 59> SCENARIOS{{
    {"runtime_view_replacement", RuntimeViewReplacement},
    {"compute_between_draws", ComputeBetweenDraws},
    {"graphics_table", GraphicsTable},
    {"changed_entries", ChangedEntries},
    {"table_aliases", TableAliases},
    {"random_scaled_table", RandomScaledTable},
    {"random_native_table", RandomNativeTable},
    {"compute_table", ComputeTable},
    {"image_view_by_index", ImageViewByIndex},
    {"blacklisted_images", BlacklistedImages},
    {"view_deleted_by_later_entry", ViewDeletedByLaterEntry},
    {"depth_target", DepthTarget},
    {"merged_targets", MergedTargets},
    {"disagreeing_targets", DisagreeingTargets},
    {"clean_descriptor", CleanDescriptor},
    {"unmapped_target", UnmappedTarget},
    {"split_linear_alias", SplitLinearAlias},
    {"split_readback", SplitReadback},
    {"partial_upload", PartialUpload},
    {"uneven_pitch", UnevenPitch},
    {"merged_rows", MergedRows},
    {"merged_stores", MergedStores},
    {"wrapped_size", WrappedSize},
    {"oversized_target", OversizedTarget},
    {"read_back_target", ReadBackTarget},
    {"blit_of_reused_memory", BlitOfReusedMemory},
    {"evicted_overlap", EvictedOverlap},
    {"evicted_covered_overlap", EvictedCoveredOverlap},
    {"evicted_overlaps_stay_under_the_limit", EvictedOverlapsStayUnderTheLimit},
    {"evicted_overlaps_are_spread", EvictedOverlapsAreSpread},
    {"evicted_reupload_and_account", EvictedReuploadAndAccount},
    {"evicted_sooner_when_ram_is_short", EvictedSoonerWhenRamIsShort},
    {"trimmed_while_paused", TrimmedWhilePaused},
    {"trimmed_from_the_middle", TrimmedFromTheMiddle},
    {"trimmed_over_the_next_frames", TrimmedOverTheNextFrames},
    {"sparse_pages", SparsePages},
    {"sparse_pages_compressed", SparsePagesCompressed},
    {"sparse_tiles", SparseTiles},
    {"sparse_volume", SparseVolume},
    {"sparse_volume_aligned_pages", SparseVolumeAlignedPages},
    {"image_tiles_of_levels", ImageTilesOfLevels},
    {"changes_of_tile_memory", ChangesOfTileMemory},
    {"sparse_tile_without_memory", SparseTileWithoutMemory},
    {"memory_blocks_of_tiles", MemoryBlocksOfTiles},
    {"sparse_holes_written_by_the_gpu", SparseHolesWrittenByTheGpu},
    {"pass_kept_at_barrier", PassKeptAtBarrier},
    {"written_in_submission", WrittenInSubmission},
    {"written_after_submit", WrittenAfterSubmit},
    {"written_depth_alias", WrittenDepthAlias},
    {"own_format_keeps_storage", OwnFormatKeepsStorage},
    {"unlimited_backend_keeps_storage", UnlimitedBackendKeepsStorage},
    {"target_in_another_format", TargetInAnotherFormat},
    {"new_target_in_another_format", NewTargetInAnotherFormat},
    {"texture_of_bound_target", TextureOfBoundTarget},
    {"storage_image_in_another_format", StorageImageInAnotherFormat},
    {"storage_image_without_image", StorageImageWithoutImage},
    {"texture_converted_from_depth", TextureConvertedFromDepth},
    {"merged_image_keeps_formats", MergedImageKeepsFormats},
    {"blit_within_image", BlitWithinImage},
}};

} // namespace

int main(int argc, char** argv) {
    // The caches only count evictions for the memory profile
#ifdef _WIN32
    _putenv_s("NXEMU_MEMORY_PROFILE", "1");
#else
    setenv("NXEMU_MEMORY_PROFILE", "1", 1);
#endif
    for (const Scenario& scenario : SCENARIOS) {
        if (argc > 1 && std::string_view{argv[1]} != scenario.name) {
            continue;
        }
        std::fprintf(stderr, "%s\n", scenario.name);
        scenario.run();
    }
    return failures == 0 ? 0 : 1;
}
