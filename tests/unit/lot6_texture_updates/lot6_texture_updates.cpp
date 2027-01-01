// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "../fast_copy/fixture.h"
#include "nxemu-video/video_settings.h"
#include "common/alignment.h"
#include "common/div_ceil.h"
#include "common/scratch_buffer.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/coherence/guest_readbacks.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/dirty_span_tracker.h"
#include "yuzu_video_core/texture_cache/image_info.h"
#include "yuzu_video_core/texture_cache/tracked_page_changes.h"
#include "yuzu_video_core/texture_cache/util.h"
#include "yuzu_video_core/textures/decoders.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <random>
#include <span>
#include <stdexcept>
#include <vector>

VideoSettings videoSettings{};

namespace {

unsigned g_checks = 0;

void Check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        throw std::runtime_error(what);
    }
}

using VideoCommon::BufferImageCopy;
using VideoCommon::DirtyByteSpan;
using VideoCommon::DirtySpanTracker;
using VideoCommon::ImageInfo;
using VideoCommon::ImageType;
using VideoCore::Surface::PixelFormat;

constexpr size_t Page = 4096;
constexpr DAddr DevBase = 0x100000;
constexpr GPUVAddr GpuBase = 0x200000;

struct GuestFixture {
    explicit GuestFixture(size_t pages) {
        const Core::Asid asid = device.RegisterProcess(&memory);
        device.BindInterface(&rasterizer);
        device.Map(DevBase, 0, pages * Page, asid, true);
        gpu.BindRasterizer(&rasterizer);
        gpu.Map(GpuBase, DevBase, pages * Page, Tegra::PTEKind::INVALID, true);
    }

    TestMemory memory;
    TestRasterizer rasterizer;
    Tegra::MaxwellDeviceMemoryManager device{memory};
    Tegra::MemoryManager gpu{device, 32, 1ULL << 32};
};

void TestDirtySpanTracker() {
    DirtySpanTracker tracker;
    Check(tracker.IsFull(), "new tracker must start full");
    tracker.Add(0, 16);
    Check(tracker.IsFull() && tracker.Spans().empty(), "a full tracker must stay full");
    tracker.Clear();
    Check(!tracker.IsFull() && tracker.Empty(), "Clear must leave the tracker empty");
    tracker.Add(8, 8);
    Check(tracker.Empty(), "an empty range must not be recorded");

    tracker.Add(0x4000, 0x5000);
    tracker.Add(0x1000, 0x2000);
    tracker.Add(0x2000, 0x3000); // touches [0x1000, 0x2000)
    Check(tracker.Spans().size() == 2, "touching ranges must merge");
    Check(tracker.Spans()[0].begin == 0x1000 && tracker.Spans()[0].end == 0x3000, "first range");
    Check(tracker.Spans()[1].begin == 0x4000 && tracker.Spans()[1].end == 0x5000, "second range");
    tracker.Add(0x2800, 0x4200);
    Check(tracker.Spans().size() == 1 && tracker.Spans()[0].begin == 0x1000 &&
              tracker.Spans()[0].end == 0x5000,
          "a range over two others must merge them");
    tracker.MarkFull();
    Check(tracker.IsFull() && tracker.Spans().empty(), "MarkFull");

    // Random writes: never less than what was written, sorted, disjoint and bounded
    constexpr uint32_t Units = 512;
    std::mt19937 random{6};
    for (uint32_t round = 0; round < 2000; ++round) {
        std::array<bool, Units> written{};
        tracker.Clear();
        const uint32_t writes = random() % 24;
        for (uint32_t i = 0; i < writes; ++i) {
            const uint32_t begin = random() % Units;
            const uint32_t end = std::min<uint32_t>(Units, begin + random() % 24);
            tracker.Add(begin, end);
            std::fill(written.begin() + begin, written.begin() + std::max(begin, end), true);
        }
        const std::span<const DirtyByteSpan> spans = tracker.Spans();
        Check(!tracker.IsFull() && spans.size() <= DirtySpanTracker::MaxSpans, "bounded");
        std::array<bool, Units> covered{};
        for (size_t i = 0; i < spans.size(); ++i) {
            Check(spans[i].begin < spans[i].end, "ranges must not be empty");
            Check(i == 0 || spans[i - 1].end < spans[i].begin, "ranges must be sorted and apart");
            std::fill(covered.begin() + spans[i].begin, covered.begin() + spans[i].end, true);
        }
        for (uint32_t i = 0; i < Units; ++i) {
            Check(!written[i] || covered[i], "a written byte was lost");
        }
        Check(writes > DirtySpanTracker::MaxSpans || covered == written,
              "ranges must be exact while they fit");
    }
}

/// Texels of an image as a host copy would write them, one tight plane for each level and layer
struct HostImage {
    explicit HostImage(const ImageInfo& info_) : info{info_} {
        tile_width = VideoCore::Surface::DefaultBlockWidth(info.format);
        tile_height = VideoCore::Surface::DefaultBlockHeight(info.format);
        bytes_per_block = VideoCore::Surface::BytesPerBlock(info.format);
        for (int32_t level = 0; level < info.resources.levels; ++level) {
            const VideoCommon::Extent3D size =
                VideoCommon::MipSize(info.size, static_cast<uint32_t>(level));
            const size_t bytes = size_t{Common::DivCeil(size.width, tile_width)} *
                                 Common::DivCeil(size.height, tile_height) * size.depth *
                                 bytes_per_block;
            for (int32_t layer = 0; layer < info.resources.layers; ++layer) {
                planes.emplace_back(bytes, uint8_t{0});
                writes.emplace_back(bytes, uint8_t{0});
            }
        }
    }

    void Copy(std::span<const uint8_t> buffer, std::span<const BufferImageCopy> copies) {
        for (const BufferImageCopy& copy : copies) {
            const VideoCommon::Extent3D size = VideoCommon::MipSize(
                info.size, static_cast<uint32_t>(copy.image_subresource.base_level));
            const uint32_t plane_tiles = Common::DivCeil(size.width, tile_width);
            const uint32_t x = static_cast<uint32_t>(copy.image_offset.x);
            const uint32_t y = static_cast<uint32_t>(copy.image_offset.y);
            const uint32_t z = static_cast<uint32_t>(copy.image_offset.z);
            const uint32_t plane_rows = Common::DivCeil(size.height, tile_height);
            Check(copy.buffer_offset % bytes_per_block == 0, "buffer offset alignment");
            Check(x % tile_width == 0 && y % tile_height == 0, "image offset alignment");
            Check(x + copy.image_extent.width <= size.width &&
                      y + copy.image_extent.height <= size.height &&
                      z + copy.image_extent.depth <= size.depth,
                  "copy out of the image");
            const uint32_t tiles = Common::DivCeil(copy.image_extent.width, tile_width);
            const uint32_t rows = Common::DivCeil(copy.image_extent.height, tile_height);
            const size_t row_bytes = size_t{tiles} * bytes_per_block;
            const size_t buffer_pitch =
                size_t{copy.buffer_row_length / tile_width} * bytes_per_block;
            const size_t layer_bytes =
                buffer_pitch * (copy.buffer_image_height / tile_height);
            // A copy has several layers or several slices, laid out the same in the buffer
            const int32_t slices = static_cast<int32_t>(copy.image_extent.depth);
            Check(slices == 1 || copy.image_subresource.num_layers == 1, "layers of slices");
            for (int32_t i = 0; i < copy.image_subresource.num_layers * slices; ++i) {
                const size_t plane = static_cast<size_t>(
                    copy.image_subresource.base_level * info.resources.layers +
                    copy.image_subresource.base_layer + (slices > 1 ? 0 : i));
                const size_t slice = z + (slices > 1 ? static_cast<size_t>(i) : 0);
                for (uint32_t row = 0; row < rows; ++row) {
                    const size_t src =
                        copy.buffer_offset + static_cast<size_t>(i) * layer_bytes + row * buffer_pitch;
                    const size_t dst = ((slice * plane_rows + y / tile_height + row) * plane_tiles +
                                        x / tile_width) * bytes_per_block;
                    Check(src + row_bytes <= buffer.size(), "copy out of the buffer");
                    std::memcpy(planes[plane].data() + dst, buffer.data() + src, row_bytes);
                    for (size_t byte = dst; byte < dst + row_bytes; ++byte) {
                        Check(++writes[plane][byte] == 1, "a texel was copied twice");
                    }
                }
            }
        }
    }

    void ForgetWrites() {
        for (std::vector<uint8_t>& plane : writes) {
            std::ranges::fill(plane, uint8_t{0});
        }
    }

    ImageInfo info;
    uint32_t tile_width{};
    uint32_t tile_height{};
    uint32_t bytes_per_block{};
    std::vector<std::vector<uint8_t>> planes;
    std::vector<std::vector<uint8_t>> writes;
};

void UploadWhole(Tegra::MemoryManager& gpu, const ImageInfo& info, HostImage& host) {
    std::vector<uint8_t> guest(VideoCommon::CalculateGuestSizeInBytes(info));
    gpu.ReadBlockUnsafe(GpuBase, guest.data(), guest.size());
    std::vector<uint8_t> staging(VideoCommon::CalculateUnswizzledSizeBytes(info));
    const boost::container::small_vector<BufferImageCopy, 16> copies =
        VideoCommon::UnswizzleImage(gpu, GpuBase, info, guest, staging);
    host.ForgetWrites();
    host.Copy(staging, copies);
}

/// Changes random ranges of guest memory and uploads only what the tracker recorded: the image must
/// match a whole upload.
void CheckPartialUploads(GuestFixture& fixture, const ImageInfo& info, std::mt19937& random,
                         uint32_t rounds) {
    const uint32_t guest_bytes = VideoCommon::CalculateGuestSizeInBytes(info);
    std::vector<uint8_t> bytes(guest_bytes);
    std::ranges::generate(bytes, [&] { return static_cast<uint8_t>(random()); });
    fixture.gpu.WriteBlockUnsafe(GpuBase, bytes.data(), bytes.size());
    HostImage partial{info};
    UploadWhole(fixture.gpu, info, partial);

    Common::ScratchBuffer<uint8_t> scratch;
    for (uint32_t round = 0; round < rounds; ++round) {
        DirtySpanTracker tracker;
        tracker.Clear();
        const uint32_t writes = 1 + random() % 12;
        for (uint32_t i = 0; i < writes; ++i) {
            const uint32_t begin = random() % guest_bytes;
            const uint32_t max_size = random() % 4 == 0 ? guest_bytes : 2048;
            const uint32_t size = std::min(guest_bytes - begin, 1 + static_cast<uint32_t>(random() % max_size));
            std::generate_n(bytes.begin(), size, [&] { return static_cast<uint8_t>(random()); });
            fixture.gpu.WriteBlockUnsafe(GpuBase + begin, bytes.data(), size);
            tracker.Add(begin, begin + size);
        }
        partial.ForgetWrites();
        if (info.type == ImageType::Linear) {
            const boost::container::small_vector<BufferImageCopy, 16> copies =
                VideoCommon::PitchLinearRowCopies(info, tracker.Spans());
            Check(!copies.empty(), "rows must be found");
            std::vector<uint8_t> staging(copies.back().buffer_offset + copies.back().buffer_size);
            for (const BufferImageCopy& copy : copies) {
                fixture.gpu.ReadBlockUnsafe(
                    GpuBase + static_cast<uint64_t>(copy.image_offset.y) * info.pitch,
                    staging.data() + copy.buffer_offset, copy.buffer_size);
            }
            partial.Copy(staging, copies);
        } else {
            const VideoCommon::UnswizzlePlan plan =
                VideoCommon::PlanUnswizzleImageSpans(GpuBase, info, tracker.Spans());
            Check(plan.layout_valid, "layout must be handled");
            Check(std::ranges::all_of(plan.copies, [](const BufferImageCopy& copy) {
                      return copy.buffer_offset % 4 == 0;
                  }), "depth and stencil copies need offsets that are multiples of 4");
            std::vector<uint8_t> staging(plan.total_host_bytes);
            VideoCommon::ExecuteUnswizzlePlan(fixture.gpu, plan, staging, scratch);
            partial.Copy(staging, plan.copies);
        }
        HostImage whole{info};
        UploadWhole(fixture.gpu, info, whole);
        Check(partial.planes == whole.planes, "a partial upload must match a whole upload");
    }
}

void TestPartialUploadsMatchWholeUploads() {
    GuestFixture fixture{2048};
    std::mt19937 random{606};
    struct Layout {
        PixelFormat format;
        uint32_t width;
        uint32_t height;
        uint32_t block_height;
        int32_t levels;
        int32_t layers;
        uint32_t tile_width_spacing;
    };
    const std::array layouts{
        Layout{PixelFormat::A8B8G8R8_UNORM, 128, 128, 4, 2, 1, 0},
        Layout{PixelFormat::A8B8G8R8_UNORM, 301, 203, 3, 1, 1, 0},
        Layout{PixelFormat::A8B8G8R8_UNORM, 256, 256, 4, 9, 6, 0},
        Layout{PixelFormat::R8_UNORM, 517, 131, 2, 5, 3, 0},
        Layout{PixelFormat::S8_UINT, 99, 77, 1, 1, 1, 0},
        Layout{PixelFormat::R16G16B16A16_FLOAT, 200, 120, 4, 1, 2, 0},
        Layout{PixelFormat::R32G32B32A32_FLOAT, 77, 90, 0, 3, 1, 0},
        Layout{PixelFormat::BC1_RGBA_UNORM, 250, 130, 3, 7, 1, 0},
        Layout{PixelFormat::BC7_UNORM, 512, 256, 4, 10, 2, 0},
        Layout{PixelFormat::A8B8G8R8_UNORM, 300, 200, 4, 4, 1, 3},
        Layout{PixelFormat::A8B8G8R8_UNORM, 640, 720, 4, 1, 1, 0},
    };
    for (const Layout& layout : layouts) {
        ImageInfo info{};
        info.type = ImageType::e2D;
        info.format = layout.format;
        info.size = {layout.width, layout.height, 1};
        info.block = {0, layout.block_height, 0};
        info.resources = {.levels = layout.levels, .layers = layout.layers};
        info.num_samples = 1;
        info.tile_width_spacing = layout.tile_width_spacing;
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        CheckPartialUploads(fixture, info, random, 24);
    }
    for (const uint32_t pitch : {1280U, 1344U}) {
        ImageInfo info{};
        info.type = ImageType::Linear;
        info.format = PixelFormat::A8B8G8R8_UNORM;
        info.size = {320, 180, 1};
        info.pitch = pitch;
        info.resources = {.levels = 1, .layers = 1};
        info.num_samples = 1;
        CheckPartialUploads(fixture, info, random, 48);
    }
}

void TestPartialUploadsOfVolumes() {
    GuestFixture fixture{4096};
    std::mt19937 random{840};
    struct Layout {
        PixelFormat format;
        VideoCommon::Extent3D size;
        uint32_t block_height;
        uint32_t block_depth;
        int32_t levels;
    };
    const std::array layouts{
        Layout{PixelFormat::R16G16B16A16_FLOAT, {176, 64, 40}, 2, 2, 1},
        Layout{PixelFormat::A8B8G8R8_UNORM, {64, 64, 64}, 3, 3, 7},
        Layout{PixelFormat::R8_UNORM, {130, 77, 33}, 1, 4, 1},
        Layout{PixelFormat::BC1_RGBA_UNORM, {256, 100, 19}, 2, 1, 4},
        Layout{PixelFormat::R16_FLOAT, {61, 200, 9}, 4, 0, 3},
        Layout{PixelFormat::R32G32B32A32_FLOAT, {128, 128, 48}, 4, 5, 1},
    };
    for (const Layout& layout : layouts) {
        ImageInfo info{};
        info.type = ImageType::e3D;
        info.format = layout.format;
        info.size = layout.size;
        info.block = {0, layout.block_height, layout.block_depth};
        info.resources = {.levels = layout.levels, .layers = 1};
        info.num_samples = 1;
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        CheckPartialUploads(fixture, info, random, 24);
    }
}

/// Like a sparse image: only some pages have memory. Clearing them all, then uploading the pages
/// with memory must give the same image as a whole upload, and so must a change of some pages.
void TestSparseUploads() {
    std::mt19937 random{841};
    uint32_t volumes = 0;
    for (uint32_t round = 0; round < 36; ++round) {
        const bool is_volume = round % 3 != 0;
        ImageInfo info{};
        info.type = is_volume ? ImageType::e3D : ImageType::e2D;
        info.format = round % 2 != 0 ? PixelFormat::A8B8G8R8_UNORM : PixelFormat::BC7_UNORM;
        info.size = is_volume ? VideoCommon::Extent3D{250, 190, 60}
                              : VideoCommon::Extent3D{1900, 1300, 1};
        info.block = {0, 1 + static_cast<uint32_t>(random()) % 4,
                      is_volume ? static_cast<uint32_t>(random()) % 5 : 0};
        info.resources = {.levels = static_cast<int32_t>(1 + random() % 4), .layers = 1};
        info.num_samples = 1;
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        const uint32_t guest_bytes = VideoCommon::CalculateGuestSizeInBytes(info);

        if (!VideoCommon::PlanUnswizzleImageRows(GpuBase, info, 0, 1).layout_valid ||
            !VideoCommon::PlanUnswizzleImageRows(GpuBase, info, guest_bytes - 1, guest_bytes)
                 .layout_valid) {
            Check(is_volume, "layout must be handled");
            continue; // uploaded whole
        }
        volumes += is_volume;

        constexpr uint32_t BigPage = 16 * Page;
        const uint32_t pages = Common::DivCeil(guest_bytes, BigPage);
        GuestFixture fixture{pages * size_t{16}};
        fixture.gpu.Unmap(GpuBase, uint64_t{pages} * BigPage);
        fixture.gpu.MapSparse(GpuBase, uint64_t{pages} * BigPage);
        std::generate_n(fixture.memory.bytes.data(), uint64_t{pages} * BigPage,
                        [&] { return static_cast<uint8_t>(random()); });
        std::optional<std::vector<DirtyByteSpan>> uploaded;
        uint64_t cleared_bytes = 0;
        const auto upload = [&](HostImage& host, const DirtySpanTracker& changed) {
            std::vector<DirtyByteSpan> mapped;
            for (const auto& [addr, size] : fixture.gpu.GetSubmappedRange(GpuBase, guest_bytes)) {
                const uint32_t begin = static_cast<uint32_t>(addr - GpuBase);
                mapped.push_back({begin, begin + static_cast<uint32_t>(size)});
            }
            const VideoCommon::SparseUploadPlan sparse =
                VideoCommon::PlanSparseUpload(info, guest_bytes, changed, mapped, uploaded);
            uploaded = mapped;
            cleared_bytes = 0;
            for (const DirtyByteSpan& span : sparse.cleared) {
                cleared_bytes += span.end - span.begin;
            }
            const VideoCommon::UnswizzlePlan zeros =
                VideoCommon::PlanClearImageSpans(info, sparse.cleared);
            Check(zeros.layout_valid && zeros.total_host_bytes <= (4U << 20), "clear plan");
            host.ForgetWrites();
            host.Copy(std::vector<uint8_t>(zeros.total_host_bytes), zeros.copies);
            const VideoCommon::UnswizzlePlan plan =
                VideoCommon::PlanUnswizzleImageSpans(GpuBase, info, sparse.uploaded);
            Check(plan.layout_valid, "layout must stay handled");
            std::vector<uint8_t> staging(plan.total_host_bytes);
            Common::ScratchBuffer<uint8_t> scratch;
            VideoCommon::ExecuteUnswizzlePlan(fixture.gpu, plan, staging, scratch);
            host.ForgetWrites();
            host.Copy(staging, plan.copies);
        };
        const auto check = [&](const HostImage& host) {
            HostImage whole{info};
            UploadWhole(fixture.gpu, info, whole);
            Check(host.planes == whole.planes, "a sparse upload must match a whole upload");
        };
        HostImage host{info};
        for (std::vector<uint8_t>& plane : host.planes) {
            std::ranges::fill(plane, uint8_t{0xcd}); // a new image has undefined contents
        }
        for (uint32_t i = 0; i < 1 + pages / 8; ++i) {
            const uint32_t page = random() % pages;
            fixture.gpu.Map(GpuBase + page * BigPage, DevBase + random() % pages * BigPage, BigPage);
        }
        DirtySpanTracker everything;
        upload(host, everything);
        check(host);
        // Pages come and go
        for (uint32_t change = 0; change < 6; ++change) {
            const uint32_t page = random() % pages;
            const uint32_t count = std::min<uint32_t>(1 + random() % 4, pages - page);
            const bool map = random() % 2 != 0;
            if (map) {
                fixture.gpu.Map(GpuBase + page * BigPage,
                                DevBase + random() % (pages - count + 1) * BigPage,
                                count * BigPage);
            } else {
                fixture.gpu.MapSparse(GpuBase + page * BigPage, count * BigPage);
            }
            DirtySpanTracker changed;
            changed.Clear();
            changed.Add(page * BigPage, std::min(guest_bytes, (page + count) * BigPage));
            // What changed since an old upload is not always known
            upload(host, change % 3 == 2 ? everything : changed);
            Check(cleared_bytes <= (map ? 0 : count * uint64_t{BigPage}), "only new holes are cleared");
            check(host);
        }
    }
    Check(volumes >= 8, "too few volumes were checked");
}

void TestWholeRowsJoin() {
    // Rows of blocks without padding at their end need one copy, not one each
    ImageInfo info{};
    info.type = ImageType::e2D;
    info.format = PixelFormat::A8B8G8R8_UNORM;
    info.size = {1920, 1080, 1};
    info.block = {0, 4, 0};
    info.resources = {.levels = 1, .layers = 1};
    info.num_samples = 1;
    const uint32_t guest_bytes = VideoCommon::CalculateGuestSizeInBytes(info);
    const VideoCommon::UnswizzlePlan whole =
        VideoCommon::PlanUnswizzleImageRows(GpuBase, info, 0, guest_bytes);
    Check(whole.layout_valid && whole.copies.size() == 1, "whole image in one copy");
    Check(whole.total_host_bytes == VideoCommon::CalculateUnswizzledSizeBytes(info),
          "whole image size");
    // Two small far writes must not upload what lies between them
    const std::array spans{DirtyByteSpan{0, 16}, DirtyByteSpan{guest_bytes - 65536 * 4, guest_bytes - 65536 * 4 + 16}};
    const VideoCommon::UnswizzlePlan small =
        VideoCommon::PlanUnswizzleImageSpans(GpuBase, info, spans);
    Check(small.layout_valid && small.copies.size() == 2 && small.total_host_bytes <= 2 * 16384,
          "far writes must be uploaded apart");
}

void TestSwizzlePitchLinearFastPathsAndFallback() {
    constexpr GPUVAddr ContigGpu = 0x200000;
    constexpr GPUVAddr DiscontigGpu = 0x400000;

    TestMemory memory;
    TestRasterizer rasterizer;
    Tegra::MaxwellDeviceMemoryManager device{memory};
    const Core::Asid asid = device.RegisterProcess(&memory);
    device.BindInterface(&rasterizer);
    device.Map(DevBase, 0, 64 * Page, asid, true);

    Tegra::MemoryManager gpu{device, 32, 1ULL << 32};
    gpu.BindRasterizer(&rasterizer);
    gpu.Map(ContigGpu, DevBase, 16 * Page, Tegra::PTEKind::INVALID, true);
    // Discontiguous mapping: page 0 -> DevBase + 20*Page, page 1 -> DevBase + 25*Page.
    gpu.Map(DiscontigGpu, DevBase + 20 * Page, Page, Tegra::PTEKind::INVALID, false);
    gpu.Map(DiscontigGpu + Page, DevBase + 25 * Page, Page, Tegra::PTEKind::INVALID, false);

    VideoCommon::ImageInfo info{};
    info.type = VideoCommon::ImageType::Linear;
    info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    info.size = {64, 32, 1};
    info.pitch = 256; // 64 * 4 bytes
    info.resources.levels = 1;
    info.resources.layers = 1;

    std::vector<uint8_t> src(info.pitch * info.size.height);
    for (size_t i = 0; i < src.size(); ++i) {
        src[i] = static_cast<uint8_t>((i * 19 + 7) & 0xFF);
    }
    Common::ScratchBuffer<uint8_t> tmp;

    // 1. Contiguous full-width readback.
    {
        const std::array<VideoCommon::BufferImageCopy, 1> copies{{
            VideoCommon::BufferImageCopy{
                .buffer_offset = 0,
                .buffer_size = src.size(),
                .buffer_row_length = info.size.width,
                .buffer_image_height = info.size.height,
                .image_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
                .image_offset = {0, 0, 0},
                .image_extent = {info.size.width, info.size.height, 1},
            },
        }};
        VideoCommon::SwizzleImage(gpu, ContigGpu, info, copies, src, tmp);
        std::vector<uint8_t> readback(src.size(), 0);
        gpu.ReadBlockUnsafe(ContigGpu, readback.data(), readback.size());
        Check(readback == src, "contiguous full-width pitch-linear readback mismatch");
    }

    // 2. Contiguous partial-width readback must preserve untouched padding bytes.
    {
        std::vector<uint8_t> sentinel(src.size(), 0xAA);
        gpu.WriteBlockUnsafe(ContigGpu, sentinel.data(), sentinel.size());
        const uint32_t partial_w = 16; // 64 bytes out of 256-byte pitch
        const uint32_t partial_h = 8;
        const std::array<VideoCommon::BufferImageCopy, 1> copies{{
            VideoCommon::BufferImageCopy{
                .buffer_offset = 0,
                .buffer_size = size_t{partial_h} * info.pitch,
                .buffer_row_length = info.size.width,
                .buffer_image_height = partial_h,
                .image_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
                .image_offset = {4, 2, 0},
                .image_extent = {partial_w, partial_h, 1},
            },
        }};
        VideoCommon::SwizzleImage(gpu, ContigGpu, info, copies, src, tmp);
        std::vector<uint8_t> readback(src.size(), 0);
        gpu.ReadBlockUnsafe(ContigGpu, readback.data(), readback.size());
        for (uint32_t y = 0; y < info.size.height; ++y) {
            for (uint32_t x = 0; x < info.pitch; ++x) {
                const bool inside = y >= 2 && y < 2 + partial_h && x >= 16 && x < 16 + partial_w * 4;
                const uint8_t expected = inside ? src[(y - 2) * info.pitch + (x - 16)] : uint8_t{0xAA};
                Check(readback[y * info.pitch + x] == expected,
                      "partial-width pitch-linear readback corrupted padding or pixels");
            }
        }
    }

    // 3. Discontiguous pages fallback across 4 KiB page boundary.
    {
        const std::array<VideoCommon::BufferImageCopy, 1> copies{{
            VideoCommon::BufferImageCopy{
                .buffer_offset = 0,
                .buffer_size = src.size(),
                .buffer_row_length = info.size.width,
                .buffer_image_height = info.size.height,
                .image_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
                .image_offset = {0, 0, 0},
                .image_extent = {info.size.width, info.size.height, 1},
            },
        }};
        VideoCommon::SwizzleImage(gpu, DiscontigGpu, info, copies, src, tmp);
        std::vector<uint8_t> readback(src.size(), 0);
        gpu.ReadBlockUnsafe(DiscontigGpu, readback.data(), readback.size());
        Check(readback == src, "discontiguous pitch-linear readback mismatch");
    }
}

// Checked against a list that forgets nothing: a part may be reported twice, never missed.
void TestGuestReadbacks() {
    using VideoCommon::Coherence::GuestReadbacks;
    struct Write {
        DAddr begin;
        DAddr end;
        uint64_t owner;
        uint64_t serial;
    };
    constexpr DAddr Bytes = 4096;
    std::mt19937 rng{995};
    const auto random = [&rng](uint32_t limit) { return static_cast<uint32_t>(rng() % limit); };
    unsigned forgotten = 0;
    for (int round = 0; round < 200; ++round) {
        GuestReadbacks readbacks;
        std::vector<Write> writes;
        const uint32_t count = random(2 * GuestReadbacks::Capacity) + 1;
        std::vector<uint64_t> serials{readbacks.Serial()};
        for (uint32_t i = 0; i < count; ++i) {
            const DAddr begin = DevBase + random(Bytes - 64);
            const uint64_t size = random(64);
            const uint64_t owner = random(3);
            readbacks.Record(begin, size, owner);
            if (size != 0) {
                writes.push_back({begin, begin + size, owner, readbacks.Serial()});
            }
            serials.push_back(readbacks.Serial());
        }
        for (int query = 0; query < 32; ++query) {
            const uint64_t since = serials[random(static_cast<uint32_t>(serials.size()))];
            const DAddr begin = DevBase + random(Bytes / 2);
            const DAddr end = begin + random(Bytes / 2) + 1;
            const uint64_t owner = random(3) + 1;
            std::array<bool, Bytes> seen{};
            const bool complete = readbacks.ForEachSince(since, begin, end, owner, [&](DAddr lo, DAddr hi) {
                Check(lo >= begin && hi <= end && lo < hi, "readback outside the asked range");
                std::fill(seen.begin() + (lo - DevBase), seen.begin() + (hi - DevBase), true);
            });
            if (!complete) {
                ++forgotten;
                Check(writes.size() > GuestReadbacks::Capacity, "readback forgotten too early");
                continue;
            }
            for (const Write& write : writes) {
                if (write.serial <= since || write.owner == owner) {
                    continue;
                }
                for (DAddr at = std::max(begin, write.begin); at < std::min(end, write.end); ++at) {
                    Check(seen[at - DevBase], "readback missed");
                }
            }
        }
    }
    Check(forgotten != 0, "no readback was forgotten");

    GuestReadbacks readbacks;
    const auto parts = [&readbacks](uint64_t since, uint64_t owner) {
        std::vector<std::pair<DAddr, DAddr>> result;
        Check(readbacks.ForEachSince(since, 0, 0x10000, owner,
                                     [&](DAddr lo, DAddr hi) { result.emplace_back(lo, hi); }),
              "readbacks forgotten");
        return result;
    };
    readbacks.Record(0x1000, 0x100, 7);
    const uint64_t before = readbacks.Serial();
    Check(parts(before, 0).empty(), "nothing was read back since");
    Check(parts(0, 7).empty(), "an image is not stale from its own contents");
    // A run of buffer pages takes one entry.
    for (uint32_t page = 0; page < 4 * GuestReadbacks::Capacity; ++page) {
        readbacks.Record(0x4000 + page, 1);
    }
    Check(parts(before, 0).empty() && parts(before, 7).size() == 1 && parts(0, 1).size() == 2,
          "a run of writes was not joined");
}

/// Applying the changes gives the count of the new ranges, and a page in both is never at zero
void TestTrackedPageChanges() {
    constexpr uint64_t pages = 64;
    std::mt19937 random{11};
    for (int round = 0; round < 2000; ++round) {
        std::array<std::vector<std::pair<DAddr, uint64_t>>, 2> ranges;
        std::array<std::array<int32_t, pages>, 2> counts{};
        const auto random_range = [&random] {
            const uint64_t begin = random() % (pages * Page - 1);
            const uint64_t size = 1 + random() % std::min<uint64_t>(pages * Page - begin, 12 * Page);
            return std::pair<DAddr, uint64_t>{begin, size};
        };
        for (std::vector<std::pair<DAddr, uint64_t>>& side : ranges) {
            for (uint32_t i = random() % 8; i > 0; --i) {
                side.push_back(random_range());
            }
        }
        if (round % 2 == 0) {
            // As in a game: a few ranges are others, or gone
            ranges[1] = ranges[0];
            for (uint32_t i = random() % 3; i > 0 && !ranges[1].empty(); --i) {
                const size_t place = random() % ranges[1].size();
                if (random() % 3 == 0) {
                    ranges[1].erase(ranges[1].begin() + static_cast<ptrdiff_t>(place));
                } else {
                    ranges[1][place] = random_range();
                }
            }
        }
        for (size_t side = 0; side < 2; ++side) {
            for (const auto& [begin, size] : ranges[side]) {
                for (uint64_t page = begin / Page; page * Page < begin + size; ++page) {
                    ++counts[side][page];
                }
            }
        }
        std::array<int32_t, pages> count = counts[0];
        for (const VideoCommon::TrackedPageChange& change :
             VideoCommon::TrackedPageChanges(ranges[0], ranges[1], Page)) {
            Check(change.size != 0 && change.address % Page == 0 && change.size % Page == 0 &&
                      (change.delta == 1 || change.delta == -1),
                  "a change is not made of whole pages");
            for (uint64_t page = change.address / Page;
                 page < (change.address + change.size) / Page; ++page) {
                count[page] += change.delta;
                Check(count[page] != 0 || counts[0][page] == 0 || counts[1][page] == 0,
                      "a kept page lost its protection");
                Check(counts[0][page] != counts[1][page], "a page that did not change was touched");
            }
        }
        Check(count == counts[1], "the changes do not lead to the new ranges");
    }
}

} // namespace

int main() {
    try {
        TestTrackedPageChanges();
        TestDirtySpanTracker();
        TestGuestReadbacks();
        TestPartialUploadsMatchWholeUploads();
        TestPartialUploadsOfVolumes();
        TestSparseUploads();
        TestWholeRowsJoin();
        TestSwizzlePitchLinearFastPathsAndFallback();
        std::printf("lot6_texture_updates: %u checks passed\n", g_checks);
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "FAIL: %s\n", ex.what());
        return 1;
    }
}
