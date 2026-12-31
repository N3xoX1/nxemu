// SPDX-License-Identifier: GPL-2.0-or-later
// Headless Metal 4 GPU verification for the Mortal Kombat 1 Metal backend fixes:
// 1. CopyDepthToMSAAAlias (depth-only 2x/4x MSAA and depth+stencil 4x MSAA with [[stencil]]).
// 2. BGRA8 typeless StorageView over RGBA8Unorm backing textures (actual GPU read-modify-write).
// 3. Multi-word bindless texture handles (extra_terms) through SPIR-V -> MSL -> Metal 4 PSO
//    and ComposeTextureHandle.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../fast_copy/texture_readback.h"

#include "module_common/log.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/profile.h"
#include "yuzu_shader_recompiler/runtime_info.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/metal_common/metal_memory_allocator.h"
#include "yuzu_video_core/renderer_metal/mtl_blit_image.h"
#include "yuzu_video_core/renderer_metal/mtl_buffer_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_compute_pipeline.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/renderer_metal/mtl_shader_util.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_metal/mtl_texture_cache.h"
#include "yuzu_video_core/textures/texture.h"

IModuleSettings* g_settings{};
IModuleNotification* g_notify{};

namespace {

void Require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(EXIT_FAILURE);
    }
}

VideoCommon::ImageInfo MakeImageInfo(VideoCore::Surface::PixelFormat format, uint32_t width, uint32_t height,
                                     uint32_t samples = 1) {
    VideoCommon::ImageInfo info{};
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.resources.levels = 1;
    info.resources.layers = 1;
    info.size = {width, height, 1};
    info.num_samples = samples;
    return info;
}

VideoCommon::BufferImageCopy Whole2DCopy(uint32_t width, uint32_t height) {
    VideoCommon::BufferImageCopy copy{};
    copy.buffer_offset = 0;
    copy.buffer_row_length = width;
    copy.buffer_image_height = height;
    copy.image_subresource.base_level = 0;
    copy.image_subresource.base_layer = 0;
    copy.image_subresource.num_layers = 1;
    copy.image_offset = {0, 0, 0};
    copy.image_extent = {width, height, 1};
    return copy;
}

void TestCopyDepthOnlyToMSAA(Metal::TextureCacheRuntime& runtime, uint32_t samples, uint32_t width,
                             uint32_t height) {
    using VideoCore::Surface::PixelFormat;

    Metal::Image src(runtime, MakeImageInfo(PixelFormat::D32_FLOAT, width, height, 1), 0x100000,
                     0x100000);
    Metal::Image dst(runtime, MakeImageInfo(PixelFormat::D32_FLOAT, width, height, samples),
                     0x200000, 0x100000);
    Metal::Image unpacked(runtime, MakeImageInfo(PixelFormat::D32_FLOAT, width, height, 1),
                          0x300000, 0x300000);
    Require(src.IsValid() && dst.IsValid() && unpacked.IsValid(), "depth-only images created");

    const size_t texels = size_t{width} * height;
    const size_t bytes = texels * sizeof(float);
    std::vector<float> input(texels);
    for (size_t i = 0; i < texels; ++i) {
        input[i] = static_cast<float>(i + 1) / static_cast<float>(texels + 2);
    }

    const auto upload = runtime.UploadStagingBuffer(bytes);
    Require(upload.buffer != nullptr && upload.mapped_span.size() >= bytes, "upload staging buffer");
    std::memcpy(upload.mapped_span.data(), input.data(), bytes);
    const auto copy = Whole2DCopy(width, height);
    src.UploadMemory(upload, std::span(&copy, 1));

    Require(runtime.CopyDepthToMSAAAlias(dst, src), "CopyDepthToMSAAAlias depth-only succeeded");

    // Unpack back to 1x using Maxwell's spatial sample grid and verify every sample bit-for-bit.
    runtime.blit_image_helper.UnpackFromMultisample(unpacked.Handle(), dst.Handle());
    const auto download = runtime.DownloadStagingBuffer(bytes);
    Require(download.buffer != nullptr && download.mapped_span.size() >= bytes,
            "download staging buffer");
    unpacked.DownloadMemory(download, std::span(&copy, 1));
    runtime.Finish();

    std::vector<float> output(texels);
    std::memcpy(output.data(), download.mapped_span.data(), bytes);
    for (size_t i = 0; i < texels; ++i) {
        if (output[i] != input[i]) {
            std::fprintf(stderr, "FAIL: %ux depth-only mismatch at %zu: got %.6f expected %.6f\n",
                         samples, i, output[i], input[i]);
            std::exit(EXIT_FAILURE);
        }
    }
}

void TestCopyDepthStencilToMSAA(Metal::TextureCacheRuntime& runtime, uint32_t width, uint32_t height) {
    using VideoCore::Surface::PixelFormat;

    Metal::Image src(runtime, MakeImageInfo(PixelFormat::D32_FLOAT_S8_UINT, width, height, 1),
                     0x400000, 0x400000);
    Metal::Image dst(runtime, MakeImageInfo(PixelFormat::D32_FLOAT_S8_UINT, width, height, 4),
                     0x500000, 0x400000);
    Require(src.IsValid() && dst.IsValid(), "depth-stencil images created");
    Require(runtime.device.SupportsShaderStencilExport(),
            "Metal 4 Apple Silicon device supports shader stencil export");

    const size_t texels = size_t{width} * height;
    // Guest D32_FLOAT_S8_UINT layout: 8 bytes/texel ([float depth, uint8_t stencil + 3 pad bytes]).
    const size_t guest_bytes = texels * 8;
    std::vector<float> expected_depth(texels);
    std::vector<uint8_t> expected_stencil(texels);
    std::vector<uint8_t> packed_upload(guest_bytes, 0);
    for (size_t i = 0; i < texels; ++i) {
        expected_depth[i] = static_cast<float>((i * 5 + 3) % (texels + 7)) /
                            static_cast<float>(texels + 10);
        expected_stencil[i] = static_cast<uint8_t>((i * 13 + 7) & 0xFFu);
        std::memcpy(packed_upload.data() + i * 8, &expected_depth[i], sizeof(float));
        packed_upload[i * 8 + 4] = expected_stencil[i];
    }

    const auto upload = runtime.UploadStagingBuffer(guest_bytes);
    Require(upload.buffer != nullptr && upload.mapped_span.size() >= guest_bytes,
            "depth-stencil upload buffer");
    std::memcpy(upload.mapped_span.data(), packed_upload.data(), guest_bytes);
    const auto copy = Whole2DCopy(width, height);
    src.UploadMemory(upload, std::span(&copy, 1));

    // Invoke twice and verify StencilReadView() is cached without reallocation.
    Require(runtime.CopyDepthToMSAAAlias(dst, src), "CopyDepthToMSAAAlias depth+stencil #1");
    MTL::Texture* const cached_stencil_view = src.StencilReadView();
    Require(cached_stencil_view != nullptr, "cached StencilReadView non-null");
    Require(runtime.CopyDepthToMSAAAlias(dst, src), "CopyDepthToMSAAAlias depth+stencil #2");
    Require(src.StencilReadView() == cached_stencil_view, "StencilReadView reused without churn");

    // Read back both depth and stencil per MSAA sample through a small Metal 4 compute kernel.
    const char* const unpack_msl = R"MSL(
#include <metal_stdlib>
using namespace metal;
kernel void unpack_ds_msaa(depth2d_ms<float> d_ms [[texture(0)]],
                           texture2d_ms<uint> s_ms [[texture(1)]],
                           device float* d_out [[buffer(0)]],
                           device uint* s_out [[buffer(1)]],
                           constant uint2& dims [[buffer(2)]],
                           uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= dims.x || gid.y >= dims.y) return;
    const uint2 p = gid / 2u;
    const uint2 sub = gid % 2u;
    const uint sid = sub.y * 2u + sub.x;
    const uint idx = gid.y * dims.x + gid.x;
    d_out[idx] = d_ms.read(p, sid);
    s_out[idx] = s_ms.read(p, sid).r;
}
)MSL";
    Metal::MslShader shader{.source = Metal::MslSource{unpack_msl}, .entry_point = "unpack_ds_msaa"};
    auto library = Metal::BuildLibrary(runtime.device, shader);
    Require(static_cast<bool>(library), "unpack_ds_msaa library compiled");
    auto pipeline =
        Metal::BuildComputePipeline(runtime.device, library.get(), shader.entry_point, "unpack_ds");
    Require(static_cast<bool>(pipeline), "unpack_ds_msaa PSO built");

    const MTL::PixelFormat dst_stencil_fmt =
        dst.Format() == MTL::PixelFormatDepth32Float_Stencil8 ? MTL::PixelFormatX32_Stencil8
                                                              : MTL::PixelFormatX24_Stencil8;
    auto dst_stencil_view = Metal::Adopt(dst.Handle()->newTextureView(
        dst_stencil_fmt, MTL::TextureType2DMultisample, NS::Range::Make(0, 1),
        NS::Range::Make(0, 1)));
    Require(static_cast<bool>(dst_stencil_view), "dst MSAA stencil view created");
    runtime.device.AddResidentAllocation(dst_stencil_view.get());

    const auto depth_out =
        runtime.DownloadStagingBuffer(texels * sizeof(float));
    const auto stencil_out =
        runtime.DownloadStagingBuffer(texels * sizeof(uint32_t));
    Require(depth_out.buffer != nullptr && stencil_out.buffer != nullptr,
            "depth+stencil readback buffers");

    const std::array<uint32_t, 2> dims{width, height};
    MTL::Texture* const dst_tex = dst.Handle();
    MTL::Texture* const dst_stex = dst_stencil_view.get();
    MTL::ComputePipelineState* const pso = pipeline.get();
    runtime.scheduler.RequestOutsideRenderPassOperationContext();
    runtime.scheduler.Record([pso, dst_tex, dst_stex, depth_out, stencil_out, dims, width,
                              height](Metal::CommandContext& context) {
        Metal::ComputeEncoder enc = context.RequestCompute();
        Require(enc != nullptr, "compute encoder opened");
        enc->setComputePipelineState(pso);
        enc->setTexture(dst_tex, 0);
        enc->setTexture(dst_stex, 1);
        enc->setBuffer(depth_out.buffer, depth_out.offset, 0);
        enc->setBuffer(stencil_out.buffer, stencil_out.offset, 1);
        enc->setBytes(dims.data(), sizeof(dims), 2);
        enc->dispatchThreads(MTL::Size::Make(width, height, 1), MTL::Size::Make(4, 4, 1));
    });
    runtime.Finish();
    runtime.scheduler.KeepAlive(dst_stencil_view.get(), dst_stencil_view.get());

    std::vector<float> got_depth(texels);
    std::vector<uint32_t> got_stencil(texels);
    std::memcpy(got_depth.data(), depth_out.mapped_span.data(), texels * sizeof(float));
    std::memcpy(got_stencil.data(), stencil_out.mapped_span.data(), texels * sizeof(uint32_t));

    for (size_t i = 0; i < texels; ++i) {
        if (got_depth[i] != expected_depth[i] || got_stencil[i] != expected_stencil[i]) {
            std::fprintf(stderr,
                         "FAIL: depth+stencil mismatch at %zu: d=%.6f (exp %.6f) s=%u (exp %u)\n",
                         i, got_depth[i], expected_depth[i], got_stencil[i],
                         static_cast<uint32_t>(expected_stencil[i]));
            std::exit(EXIT_FAILURE);
        }
    }

    // Negative guards must reject invalid alias pairs cleanly without issuing GPU work.
    Metal::Image color_1x(runtime, MakeImageInfo(PixelFormat::A8B8G8R8_UNORM, width, height, 1),
                          0x600000, 0x600000);
    Metal::Image color_4x(runtime, MakeImageInfo(PixelFormat::A8B8G8R8_UNORM, width, height, 4),
                          0x700000, 0x600000);
    Metal::Image stencil_1x(runtime, MakeImageInfo(PixelFormat::S8_UINT, width, height, 1),
                            0x800000, 0x800000);
    Metal::Image stencil_4x(runtime, MakeImageInfo(PixelFormat::S8_UINT, width, height, 4),
                            0x900000, 0x800000);
    Require(!runtime.CopyDepthToMSAAAlias(color_4x, color_1x), "color alias rejected");
    Require(!runtime.CopyDepthToMSAAAlias(src, dst), "MSAA->1x direction rejected");
    Require(!runtime.CopyDepthToMSAAAlias(src, src), "1x->1x rejected");
    Require(!runtime.CopyDepthToMSAAAlias(stencil_4x, stencil_1x), "stencil-only rejected");
}

void TestBgra8TypelessStorageView(Metal::TextureCacheRuntime& runtime) {
    using Tegra::Texture::SwizzleSource;
    using VideoCore::Surface::PixelFormat;

    constexpr uint32_t W = 4;
    constexpr uint32_t H = 4;
    Metal::Image backing(runtime, MakeImageInfo(PixelFormat::A8B8G8R8_UNORM, W, H, 1), 0xa00000,
                         0xa00000);
    Require(backing.IsValid() && backing.Format() == MTL::PixelFormatRGBA8Unorm,
            "RGBA8Unorm backing image created");

    const auto make_view_info = [](SwizzleSource r, SwizzleSource g, SwizzleSource b,
                                   SwizzleSource a) {
        VideoCommon::ImageViewInfo info{};
        info.type = VideoCommon::ImageViewType::e2D;
        info.format = PixelFormat::A8B8G8R8_UNORM;
        info.range.base = {0, 0};
        info.range.extent = {1, 1};
        info.x_source = static_cast<uint8_t>(r);
        info.y_source = static_cast<uint8_t>(g);
        info.z_source = static_cast<uint8_t>(b);
        info.w_source = static_cast<uint8_t>(a);
        return info;
    };

    // BGRA8 / BGRX8 TICs must select BGRA8Unorm for typeless storage views.
    for (const SwizzleSource alpha :
         {SwizzleSource::A, SwizzleSource::OneFloat, SwizzleSource::Zero}) {
        Metal::ImageView bgra_view(
            runtime, make_view_info(SwizzleSource::B, SwizzleSource::G, SwizzleSource::R, alpha),
            VideoCommon::ImageId{}, backing);
        MTL::Texture* const typeless =
            bgra_view.StorageView(Shader::TextureType::Color2D, Shader::ImageFormat::Typeless);
        Require(typeless != nullptr && typeless->pixelFormat() == MTL::PixelFormatBGRA8Unorm,
                "BGRA/BGRX TIC typeless StorageView uses BGRA8Unorm");
        MTL::Texture* const explicit_r32 =
            bgra_view.StorageView(Shader::TextureType::Color2D, Shader::ImageFormat::R32_UINT);
        Require(explicit_r32 != nullptr && explicit_r32->pixelFormat() == MTL::PixelFormatR32Uint,
                "explicit typed StorageView keeps R32Uint");
    }

    // Identity RGBA8 TIC and render target view must keep RGBA8Unorm.
    {
        Metal::ImageView rgba_view(
            runtime,
            make_view_info(SwizzleSource::R, SwizzleSource::G, SwizzleSource::B, SwizzleSource::A),
            VideoCommon::ImageId{}, backing);
        MTL::Texture* const typeless =
            rgba_view.StorageView(Shader::TextureType::Color2D, Shader::ImageFormat::Typeless);
        Require(typeless != nullptr && typeless->pixelFormat() == MTL::PixelFormatRGBA8Unorm,
                "identity RGBA8 TIC keeps RGBA8Unorm");

        VideoCommon::ImageViewInfo rt_info(VideoCommon::ImageViewType::e2D,
                                           PixelFormat::A8B8G8R8_UNORM);
        Require(rt_info.IsRenderTarget(), "RT ImageViewInfo reports IsRenderTarget");
        Metal::ImageView rt_view(runtime, rt_info, VideoCommon::ImageId{}, backing);
        MTL::Texture* const rt_typeless =
            rt_view.StorageView(Shader::TextureType::Color2D, Shader::ImageFormat::Typeless);
        Require(rt_typeless != nullptr && rt_typeless->pixelFormat() == MTL::PixelFormatRGBA8Unorm,
                "render target view keeps RGBA8Unorm");
    }

    // Execute an actual read-modify-write storage kernel through the BGRA8Unorm view over the
    // RGBA8Unorm backing image and verify the backing bytes reflect the R/B swap.
    const size_t bytes = size_t{W} * H * 4;
    std::vector<uint8_t> init(bytes);
    for (size_t i = 0; i < W * H; ++i) {
        init[i * 4 + 0] = 0x20; // backing R (BGRA .b)
        init[i * 4 + 1] = 0x40; // backing G (BGRA .g)
        init[i * 4 + 2] = 0x60; // backing B (BGRA .r)
        init[i * 4 + 3] = 0x80; // backing A (BGRA .a)
    }
    const auto upload = runtime.UploadStagingBuffer(bytes);
    std::memcpy(upload.mapped_span.data(), init.data(), bytes);
    const auto copy = Whole2DCopy(W, H);
    backing.UploadMemory(upload, std::span(&copy, 1));

    Metal::ImageView bgra_view(
        runtime,
        make_view_info(SwizzleSource::B, SwizzleSource::G, SwizzleSource::R, SwizzleSource::A),
        VideoCommon::ImageId{}, backing);
    MTL::Texture* const storage_tex =
        bgra_view.StorageView(Shader::TextureType::Color2D, Shader::ImageFormat::Typeless);
    Require(storage_tex != nullptr && storage_tex->pixelFormat() == MTL::PixelFormatBGRA8Unorm,
            "BGRA8Unorm storage texture ready");

    const char* const rmw_msl = R"MSL(
#include <metal_stdlib>
using namespace metal;
kernel void bgra_rmw(texture2d<float, access::read_write> img [[texture(0)]],
                     uint2 gid [[thread_position_in_grid]]) {
    float4 c = img.read(gid);
    // In shader BGRA coordinates: c.r was backing[2]=0x60, c.b was backing[0]=0x20.
    // Set c.r += 0.25 (~0xA0 -> backing[2]), c.b += 0.50 (~0x9F/0xA0 -> backing[0]), c.a = 1.0.
    c.r = saturate(c.r + 0.25f);
    c.b = saturate(c.b + 0.50f);
    c.a = 1.0f;
    img.write(c, gid);
}
)MSL";
    Metal::MslShader shader{.source = Metal::MslSource{rmw_msl}, .entry_point = "bgra_rmw"};
    auto library = Metal::BuildLibrary(runtime.device, shader);
    Require(static_cast<bool>(library), "bgra_rmw library compiled");
    auto pipeline =
        Metal::BuildComputePipeline(runtime.device, library.get(), shader.entry_point, "bgra_rmw");
    Require(static_cast<bool>(pipeline), "bgra_rmw PSO built");

    MTL::ComputePipelineState* const pso = pipeline.get();
    runtime.scheduler.RequestOutsideRenderPassOperationContext();
    runtime.scheduler.Record([pso, storage_tex](Metal::CommandContext& context) {
        Metal::ComputeEncoder enc = context.RequestCompute();
        Require(enc != nullptr, "compute encoder for bgra_rmw");
        enc->setComputePipelineState(pso);
        enc->setTexture(storage_tex, 0);
        enc->dispatchThreads(MTL::Size::Make(W, H, 1), MTL::Size::Make(W, H, 1));
    });

    const auto download = runtime.DownloadStagingBuffer(bytes);
    backing.DownloadMemory(download, std::span(&copy, 1));
    runtime.Finish();

    std::vector<uint8_t> out(bytes);
    std::memcpy(out.data(), download.mapped_span.data(), bytes);
    for (size_t i = 0; i < W * H; ++i) {
        // Expect backing[0] ~= 0x20 + 0x80 = 0x9F..0xA0, backing[1] = 0x40,
        // backing[2] ~= 0x60 + 0x40 = 0x9F..0xA0, backing[3] = 0xFF.
        const bool ok = (out[i * 4 + 0] >= 0x9E && out[i * 4 + 0] <= 0xA1) &&
                        (out[i * 4 + 1] == 0x40) &&
                        (out[i * 4 + 2] >= 0x9E && out[i * 4 + 2] <= 0xA1) &&
                        (out[i * 4 + 3] == 0xFF);
        if (!ok) {
            std::fprintf(stderr,
                         "FAIL: BGRA RMW pixel %zu got %02x %02x %02x %02x (expect ~a0 40 a0 ff)\n",
                         i, out[i * 4 + 0], out[i * 4 + 1], out[i * 4 + 2], out[i * 4 + 3]);
            std::exit(EXIT_FAILURE);
        }
    }
}

void TestMultiWordHandleMslPipeline(const Metal::Device& device, Metal::Scheduler& scheduler) {
    using namespace Shader;
    // Build the MK1 loop-carried 3-word OR compute handle pattern:
    //   x = c[2][1384]; loop { if (p) x |= c[2][416]; } fetch(x | c[2][400])
    ObjectPool<IR::Inst> pool;
    IR::Block entry{pool}, header{pool}, body{pool}, branch{pool}, latch{pool}, exit_block{pool};
    IR::IREmitter entry_ir{entry}, branch_ir{branch}, exit_ir{exit_block};
    const auto base = entry_ir.GetCbuf(entry_ir.Imm32(2), entry_ir.Imm32(1384));
    const auto cond = entry_ir.INotEqual(entry_ir.LocalInvocationIdX(), entry_ir.Imm32(0));
    body.PrependNewInst(body.end(), IR::Opcode::Void);
    auto phi_x =
        header.PrependNewInst(header.end(), IR::Opcode::Phi, {}, static_cast<uint32_t>(IR::Type::U32));
    const auto or_in_loop = branch_ir.BitwiseOr(
        IR::U32{IR::Value{&*phi_x}}, branch_ir.GetCbuf(branch_ir.Imm32(2), branch_ir.Imm32(416)));
    auto phi_next =
        latch.PrependNewInst(latch.end(), IR::Opcode::Phi, {}, static_cast<uint32_t>(IR::Type::U32));
    phi_next->AddPhiOperand(&body, IR::Value{&*phi_x});
    phi_next->AddPhiOperand(&branch, or_in_loop);
    phi_x->AddPhiOperand(&entry, base);
    phi_x->AddPhiOperand(&latch, IR::Value{&*phi_next});
    const auto handle = exit_ir.BitwiseOr(
        IR::U32{IR::Value{&*phi_x}}, exit_ir.GetCbuf(exit_ir.Imm32(2), exit_ir.Imm32(400)));
    IR::TextureInstInfo flags{};
    flags.type.Assign(TextureType::Color2D);
    (void)exit_ir.ImageFetch(handle, exit_ir.CompositeConstruct(exit_ir.Imm32(0), exit_ir.Imm32(0)),
                             {}, exit_ir.Imm32(0), {}, flags);

    IR::Program program{};
    program.stage = Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&entry, &header, &body, &branch, &latch, &exit_block};
    program.post_order_blocks = {&exit_block, &latch, &branch, &body, &header, &entry};
    using Node = IR::AbstractSyntaxNode;
    program.syntax_list = {
        {.data = {.block = &entry}, .type = Node::Type::Block},
        {.data = {.block = &header}, .type = Node::Type::Block},
        {.data = {.loop = {&body, &latch, &exit_block}}, .type = Node::Type::Loop},
        {.data = {.block = &body}, .type = Node::Type::Block},
        {.data = {.if_node = {cond, &branch, &latch}}, .type = Node::Type::If},
        {.data = {.block = &branch}, .type = Node::Type::Block},
        {.data = {.end_if = {&latch}}, .type = Node::Type::EndIf},
        {.data = {.block = &latch}, .type = Node::Type::Block},
        {.data = {.repeat = {cond, &header, &exit_block}}, .type = Node::Type::Repeat},
        {.data = {.block = &exit_block}, .type = Node::Type::Block},
        {.type = Node::Type::Return},
    };

    class Mk1Env final : public Shader::Environment {
    public:
        Mk1Env() {
            stage = Shader::Stage::Compute;
        }
        uint64_t ReadInstruction(uint32_t) override {
            return 0;
        }
        uint32_t ReadCbufValue(uint32_t bank, uint32_t offset) override {
            if (bank != 2) {
                return 0;
            }
            if (offset == 400) {
                return 0x00100000U;
            }
            if (offset == 416) {
                return 0x00200000U;
            }
            if (offset == 1384) {
                return 0x00000007U;
            }
            return 0;
        }
        Shader::TextureType ReadTextureType(uint32_t) override {
            return Shader::TextureType::Color2D;
        }
        Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t) override {
            return {};
        }
        bool IsTexturePixelFormatInteger(uint32_t) override {
            return false;
        }
        uint32_t ReadViewportTransformState() override {
            return 0;
        }
        uint32_t TextureBoundBuffer() const override {
            return 2;
        }
        uint32_t LocalMemorySize() const override {
            return 0;
        }
        uint32_t SharedMemorySize() const override {
            return 0;
        }
        std::array<uint32_t, 3> WorkgroupSize() const override {
            return {1, 1, 1};
        }
        bool HasHLEMacroState() const override {
            return false;
        }
        std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t, uint32_t) override {
            return std::nullopt;
        }
        void Dump(uint64_t, uint64_t) override {}
    } env;

    HostTranslateInfo host{};
    host.support_separate_sampler = true;
    host.max_bindless_descriptors_per_stage = 500000;
    Optimization::TexturePass(env, program, host);
    Optimization::CollectShaderInfoPass(env, program);
    Require(program.info.texture_descriptors.size() == 1, "single compact texture descriptor");
    const auto& desc = program.info.texture_descriptors.front();
    Require(desc.count == 2 && desc.sources.size() == 2, "two compact handle sources");

    // Verify ComposeTextureHandle with extra_terms reproduces both exact handles.
    for (const auto& src : desc.sources) {
        const uint32_t primary = env.ReadCbufValue(src.cbuf_index, src.cbuf_offset);
        const uint32_t secondary =
            src.has_secondary ? env.ReadCbufValue(src.secondary_cbuf_index, src.secondary_cbuf_offset)
                              : 0u;
        uint32_t extra_or = 0u;
        for (const auto& term : src.extra_terms) {
            extra_or |=
                (env.ReadCbufValue(term.cbuf_index, term.cbuf_offset) << term.shift_left) &
                term.mask;
        }
        const uint32_t composed = Tegra::Texture::ComposeTextureHandle(src, primary, secondary, extra_or);
        Require(composed == env.ResolveTextureHandle(src),
                "ComposeTextureHandle matches ResolveTextureHandle with extra_terms");
    }

    // Emit SPIR-V -> translate to MSL -> compile to Metal 4 ComputePipeline.
    Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.support_sampled_image_array_nonuniform_indexing = true;
    std::vector<uint32_t> spirv = Backend::SPIRV::EmitSPIRV(profile, program);
    Require(!spirv.empty(), "SPIR-V emitted for 3-word handle shader");

    Metal::ComputePipeline compute_pipeline(device, scheduler, nullptr, program.info,
                                            program.workgroup_size, std::move(spirv));
    Require(compute_pipeline.IsValid() && compute_pipeline.Handle() != nullptr,
            "Metal 4 ComputePipeline compiled for 3-word multi-source handle shader");
    // 1 cbuf + 2 textures + 2 samplers = 5 argument buffer slots.
    Require(compute_pipeline.ExpectedArgumentSlots() == 5,
            "argument buffer slots match 1 cbuf + 2-element sampled image array");
}

void TestMetalTransfers(Metal::Device& device, Metal::Scheduler& scheduler,
                        Metal::MemoryAllocator& allocator, Metal::StagingBufferPool& staging) {
    Metal::BufferCacheRuntime runtime(device, allocator, scheduler, staging);
    Metal::Buffer buffer{runtime, 0x200000, 512 * 1024};
    const auto view = [&](uint32_t i) {
        MTL::Texture* texture = buffer.View(i * 4096, 4096, VideoCore::Surface::PixelFormat::R32_UINT);
        Require(texture != nullptr && texture->width() == 1024, "Metal texel view");
        return texture;
    };
    std::array<MTL::Texture*, 64> views{};
    for (uint32_t i = 0; i < 64; ++i) views[i] = view(i);
    for (uint32_t i = 0; i < 64; ++i) Require(view(63 - i) == views[63 - i], "Metal view reuse");
    view(64);
    Require(view(0) == views[0] && view(63) != views[63], "least recently used view retired");

    std::vector<Metal::StagingBufferRef> downloads;
    for (int i = 0; i < 80; ++i) {
        downloads.push_back(staging.Request(1024, Metal::MemoryUsage::Download, true));
    }
    scheduler.Finish();
    for (size_t i = 0; i < 79; ++i) scheduler.MarkBufferWrite(downloads[i].buffer);
    Require(!scheduler.IsBufferWritten(downloads.back().buffer), "independent after 64 writes");
    Require(scheduler.IsBufferWritten(downloads[1].buffer), "prior producer still tracked");
    scheduler.Finish();
    Require(!scheduler.HasWrittenBuffers(), "new Metal submission");

    Metal::StagingBufferRef source = staging.Request(1024, Metal::MemoryUsage::Upload, true);
    for (size_t i = 0; i < 1024; ++i) source.mapped_span[i] = static_cast<uint8_t>(i ^ (i >> 7));
    const std::array<VideoCommon::BufferCopy, 1> upload{{{source.offset, 0, 1024}}};
    runtime.CopyBuffer(buffer, source.buffer, upload, true, true);
    std::array<VideoCommon::BufferCopy, 16> ranges{};
    for (size_t i = 0; i < ranges.size(); ++i) ranges[i] = {(15 - i) * 64, i * 64, 64};
    runtime.CopyBuffer(downloads[0].buffer, buffer, ranges, true);
    scheduler.Finish();
    for (size_t i = 0; i < 1024; ++i) {
        Require(downloads[0].mapped_span[i] == source.mapped_span[(15 - i / 64) * 64 + i % 64],
                "Metal upload to device and fragmented readback");
    }
    staging.FreeDeferred(source);
    for (size_t i = 0; i < 80; i += 2) staging.FreeDeferred(downloads[i]);
    scheduler.Finish();
    scheduler.Finish();
    for (int i = 0; i < 360; ++i) staging.TickFrame();
    for (size_t i = 80; i > 0; i -= 2) staging.FreeDeferred(downloads[i - 1]);
    scheduler.Finish();
    scheduler.Finish();
    Metal::StagingBufferRef reused = staging.Request(1024, Metal::MemoryUsage::Download, true);
    Require(reused.index == downloads[1].index, "Metal staging survives partial retirement");
    staging.FreeDeferred(reused);
    std::puts("Metal views, write tracking, staging retirement and transfers passed");
}

} // namespace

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
    Metal::BlitImageHelper blitter(device, scheduler);
    Metal::TextureCacheRuntime runtime(device, scheduler, allocator, staging, blitter);

    {
        CopyFixture memory;
        Tegra::Control::ChannelState channel{0};
        channel.memory_manager = std::shared_ptr<Tegra::MemoryManager>(&memory.gpu, [](auto*) {});
        channel.maxwell_3d = std::make_unique<Tegra::Engines::Maxwell3D>(memory.gpu);
        channel.kepler_compute = std::make_unique<Tegra::Engines::KeplerCompute>(memory.gpu);
        std::unique_ptr<Metal::TextureCache> cache = std::make_unique<Metal::TextureCache>(runtime, memory.device);
        cache->CreateChannel(channel);
        cache->BindToChannel(0);
        TextureReadbackTest::Verify(*cache, scheduler, memory, Require);
    }
    TestMetalTransfers(device, scheduler, allocator, staging);
    TestCopyDepthOnlyToMSAA(runtime, 2, 8, 8);
    TestCopyDepthOnlyToMSAA(runtime, 4, 8, 8);
    TestCopyDepthStencilToMSAA(runtime, 8, 8);
    TestBgra8TypelessStorageView(runtime);
    TestMultiWordHandleMslPipeline(device, scheduler);

    scheduler.Finish();
    std::printf("Metal MK1 fixes tests: all passed\n");
    return EXIT_SUCCESS;
}
