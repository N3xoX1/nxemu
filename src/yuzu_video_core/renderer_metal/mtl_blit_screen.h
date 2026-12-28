// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>
#include <unordered_map>

#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "common/math_util.h"
#include "yuzu_video_core/framebuffer_config.h"
#include "yuzu_video_core/metal_common/metal_wrapper.h"
#include "yuzu_video_core/present_push_constants.h"
#include "yuzu_video_core/renderer_metal/mtl_render_pass_state.h"

namespace Metal {

class Device;
class Scheduler;

/// Draws the guest's composited framebuffer into the swapchain drawable. It's a
/// full-screen draw instead of a blit encoder copy because the source and
/// destination differ in size, format and orientation. The shaders are the Vulkan
/// renderer's, and like it this one filters and writes display-referred values: @p target
/// must not be an sRGB format. SMAA alone has its own shaders.
class BlitScreen : Common::NonCopyable, Common::NonMoveable {
public:
    explicit BlitScreen(const Device& device, Scheduler& scheduler);
    ~BlitScreen();

    /// Whether the pipeline compiled. If false the caller should clear the
    /// drawable instead of presenting undefined contents.
    [[nodiscard]] bool IsValid() const noexcept {
        // This means the shaders compiled, not that a pipeline exists. Those are built
        // lazily on the first Draw once we know the destination format.
        return is_valid;
    }

    /// Records the full-screen draw. `source` is the guest framebuffer, `target`
    /// the drawable we draw into. crop_left..crop_bottom are a normalised source
    /// rect, so a guest framebuffer larger than the visible area gets cropped
    /// and not squashed. The base layer is the bottom of the composition stack,
    /// it owns the drawable and is the only one the scaling/AA chain runs for,
    /// overlays load and blend over it with `blending`. `screen` is where in the
    /// drawable the frame goes, outside it we clear to the background colour so
    /// a window with a different aspect ratio letterboxes instead of stretching.
    void Draw(MTL::Texture* source, MTL::Texture* target, uint32_t target_width, uint32_t target_height,
              float crop_left, float crop_top, float crop_right, float crop_bottom,
              Tegra::BlendMode blending = Tegra::BlendMode::Opaque,
              bool is_base_layer = true, const Common::Rectangle<uint32_t>& screen = {},
              bool apply_post_processing = true,
              Service::android::BufferTransformFlags transform_flags = {});

    /// Which program a pass runs. Nearest and bilinear aren't in here, those are
    /// just sampler state over the plain program.
    enum class Filter : uint32_t {
        Standard = 0,
        Bicubic,
        Gaussian,
        CatmullRom,
        Area,
        ScaleForce,
        ScaleForceFast,
        /// FSR is two passes, EASU reconstructs at output resolution and RCAS
        /// sharpens what EASU made.
        FsrEasu,
        FsrRcas,
        /// SMAA is three passes, edge detection, blending weights (needs the two
        /// precomputed lookup textures), then neighbourhood blending.
        SmaaEdges,
        SmaaHighEdges,
        SmaaWeights,
        SmaaHighWeights,
        SmaaBlend,
        Fxaa,
        /// FidelityFX CAS sharpening over sampled or Catmull-Rom reconstruction.
        Cas,
        CasCatmullRom,
        /// Fullscreen resolve for Intel CMAA2's deferred blend linked lists.
        Cmaa2Apply,
    };

private:
    /// Runs SMAA's three passes and returns the antialiased image, or @p source
    /// untouched if the LUTs or targets can't be allocated. Runs at source
    /// resolution before any scaling filter, SMAA rebuilds edges from the
    /// geometry that made them.
    [[nodiscard]] MTL::Texture* SmaaAntiAlias(MTL::Texture* source, bool ultra);

#ifdef NXEMU_ENABLE_INTEL_CMAA2
    /// Runs Intel CMAA2's compute passes and fullscreen resolve pass, returning
    /// the antialiased texture or @p source untouched if unavailable.
    [[nodiscard]] MTL::Texture* Cmaa2AntiAlias(MTL::Texture* source);
    /// Returns the args pipeline for that many candidates, null when CMAA2 is unavailable.
    [[nodiscard]] MTL::ComputePipelineState* EnsureCmaa2Pipelines(uint32_t candidate_capacity);
#endif

    /// Uploads the SMAA area and search lookup textures. Both are compile-time
    /// constant data so this only runs once.
    void EnsureSmaaLuts();

    /// Upscales @p source to the target size with MetalFX, or returns @p source
    /// untouched when MetalFX can't or shouldn't be used. The scaler only takes
    /// an input content size, there's no input origin, so we can only express
    /// the crop's extent. A crop that doesn't start at the top-left falls back
    /// to the normal filter path instead of scaling the wrong region.
    [[nodiscard]] MTL::Texture* MetalFxUpscale(MTL::Texture* source, uint32_t target_width,
                                               uint32_t target_height, float crop_left, float crop_top,
                                               float crop_right, float crop_bottom);

    /// (Re)allocates a texture of the filter chain, null when that fails.
    MTL::Texture* PrepareTarget(Owned<MTL::Texture>& target, uint32_t width, uint32_t height,
                                MTL::PixelFormat format, const char* label);

    /// Draws @p source with one of the shared present shaders.
    void RecordFilter(const RenderPassState& pass, MTL::RenderPipelineState* pipeline,
                      MTL::Texture* source, MTL::SamplerState* sampler,
                      const VideoCore::PresentPushConstants& constants);

    /// Draws @p source through @p filter into an output-sized @p target and returns it, null
    /// when it can't be allocated. RCAS and CAS then sharpen output pixels, not guest texels.
    [[nodiscard]] MTL::Texture* Resample(Owned<MTL::Texture>& target, const char* label,
                                         Filter filter, MTL::Texture* source, uint32_t width,
                                         uint32_t height, const Common::Rectangle<float>& crop,
                                         VideoCore::PresentPushConstants constants);

    /// Runs the FXAA pass unconditionally and returns the antialiased texture,
    /// or @p source untouched if its target can't be allocated. Used both when
    /// FXAA is selected and as fallback when CMAA2 is unavailable.
    [[nodiscard]] MTL::Texture* FxaaAntiAlias(MTL::Texture* source);

    /// Builds (or returns) the pipeline for a target format, filter and blend
    /// mode. Null if it couldn't be created, and the caller falls back rather
    /// than skipping the frame.
    [[nodiscard]] MTL::RenderPipelineState* GetPipeline(
        MTL::PixelFormat target_format, Filter filter,
        Tegra::BlendMode blending = Tegra::BlendMode::Opaque);

    /// The library of a host shader, compiled once. Null if that failed.
    [[nodiscard]] MTL::Library* HostLibrary(std::span<const uint32_t> spirv, const char* name);

    const Device& device;
    Scheduler& scheduler;

    bool is_valid{};
    /// Keyed by the SPIR-V they come from.
    std::unordered_map<const uint32_t*, Owned<MTL::Library>> host_libraries;
    /// Keyed by target format, blend mode and filter. The user can change the
    /// filter at any time and changing it back shouldn't recompile.
    std::unordered_map<uint64_t, Owned<MTL::RenderPipelineState>> pipelines;
    Owned<MTL::SamplerState> sampler_linear;
    Owned<MTL::SamplerState> sampler_nearest;

    /// FXAA target, rebuilt when the guest framebuffer changes size or format.
    Owned<MTL::Texture> fxaa_texture;

    /// EASU's output, held at display resolution between the two FSR passes.
    Owned<MTL::Texture> fsr_texture;

    /// Output-sized intermediate for a downscale followed by CAS or RCAS.
    Owned<MTL::Texture> downscale_texture;

    /// MetalFX spatial upscale, built through the Metal 4 compiler.
    Owned<MTL4FX::SpatialScaler> metalfx_scaler_mtl4;
    Owned<MTL::Texture> metalfx_output;
    uint32_t metalfx_input_width{};
    uint32_t metalfx_input_height{};
    uint32_t metalfx_output_width{};
    uint32_t metalfx_output_height{};
    MTL::PixelFormat metalfx_input_format{MTL::PixelFormatInvalid};
    /// Input content region the scaler was built for. Changing it needs a
    /// rebuild, the scaler ignores a later one.
    uint32_t metalfx_content_width{};
    uint32_t metalfx_content_height{};

    /// SMAA's two intermediates and its two constant lookup textures.
    Owned<MTL::Texture> smaa_edges;
    Owned<MTL::Texture> smaa_weights;
    Owned<MTL::Texture> smaa_output;
    Owned<MTL::Texture> smaa_area_lut;
    Owned<MTL::Texture> smaa_search_lut;
    uint32_t smaa_width{};
    uint32_t smaa_height{};

#ifdef NXEMU_ENABLE_INTEL_CMAA2
    Owned<MTL::ComputePipelineState> cmaa2_edges_pipeline;
    /// Keyed by candidate capacity, a constant of the shader that follows the frame size.
    std::unordered_map<uint32_t, Owned<MTL::ComputePipelineState>> cmaa2_args_pipelines;
    Owned<MTL::ComputePipelineState> cmaa2_candidates_pipeline;
    bool cmaa2_pipelines_attempted{};
    Owned<MTL::Texture> cmaa2_edges;
    Owned<MTL::Texture> cmaa2_heads;
    Owned<MTL::Texture> cmaa2_output;
    Owned<MTL::Buffer> cmaa2_candidates;
    Owned<MTL::Buffer> cmaa2_locations;
    Owned<MTL::Buffer> cmaa2_items;
    Owned<MTL::Buffer> cmaa2_control;
    Owned<MTL::Buffer> cmaa2_indirect;
    uint32_t cmaa2_width{};
    uint32_t cmaa2_height{};
    uint32_t cmaa2_candidate_bytes{};
    uint32_t cmaa2_item_bytes{};
    MTL::PixelFormat cmaa2_format{MTL::PixelFormatInvalid};
#endif
};

} // namespace Metal
