// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/renderer_metal/maxwell_to_mtl.h"

namespace Metal {

using VideoCore::Surface::PixelFormat;

namespace {

constexpr FormatInfo Native(MTL::PixelFormat format, bool attachable = false,
                            bool storage = false) {
    return FormatInfo{format, FormatSupport::Native, SwizzleFix::None, attachable, storage};
}

constexpr FormatInfo Swizzled(MTL::PixelFormat format, SwizzleFix fix,
                              bool attachable = false) {
    return FormatInfo{format, FormatSupport::Swizzled, fix, attachable, false};
}

constexpr FormatInfo Promoted(MTL::PixelFormat format, bool attachable = false,
                              bool storage = false) {
    return FormatInfo{format, FormatSupport::Promoted, SwizzleFix::None, attachable, storage};
}

constexpr FormatInfo Unsupported() {
    return FormatInfo{MTL::PixelFormatInvalid, FormatSupport::Unsupported, SwizzleFix::None,
                      false, false};
}

FormatInfo BaseSurfaceFormat(PixelFormat pixel_format) {
    switch (pixel_format) {
    // 8-bit per channel, 4 channels. A8B8G8R8_* is packed with alpha in the
    // high bits, which on a little-endian host is R,G,B,A in memory order.
    case PixelFormat::A8B8G8R8_UNORM:
        return Native(MTL::PixelFormatRGBA8Unorm, true, true);
    case PixelFormat::A8B8G8R8_SNORM:
        return Native(MTL::PixelFormatRGBA8Snorm, true, true);
    case PixelFormat::A8B8G8R8_SINT:
        return Native(MTL::PixelFormatRGBA8Sint, true, true);
    case PixelFormat::A8B8G8R8_UINT:
        return Native(MTL::PixelFormatRGBA8Uint, true, true);
    case PixelFormat::A8B8G8R8_SRGB:
        return Native(MTL::PixelFormatRGBA8Unorm_sRGB, true);
    case PixelFormat::B8G8R8A8_UNORM:
        return Native(MTL::PixelFormatBGRA8Unorm, true, true);
    case PixelFormat::B8G8R8A8_SRGB:
        return Native(MTL::PixelFormatBGRA8Unorm_sRGB, true);

    // Packed 16-bit colour. By the LSB-up rule above, MTLPixelFormatB5G6R5Unorm
    // is the equivalent of VK_FORMAT_R5G6B5_UNORM_PACK16, not of the identically
    // spelled VK_FORMAT_B5G6R5_UNORM_PACK16.
    //
    // A swizzle repairs reads, not writes, so a Swizzled format is never a valid
    // attachment: a SwapRedBlue render target would store the shader's red into
    // blue. Only the Native entry may be attachable.
    case PixelFormat::R5G6B5_UNORM:
        return Native(MTL::PixelFormatB5G6R5Unorm, true);
    case PixelFormat::B5G6R5_UNORM:
        return Swizzled(MTL::PixelFormatB5G6R5Unorm, SwizzleFix::SwapRedBlue);
    // Same convention flip: MTLPixelFormatBGR5A1Unorm has alpha in the HIGH bits
    // (VK_FORMAT_A1R5G5B5_UNORM_PACK16), MTLPixelFormatA1BGR5Unorm in the LOW
    // bit (VK_FORMAT_R5G5B5A1_UNORM_PACK16). Getting these two the wrong way
    // round moves the 1-bit alpha to the other end of the texel, which no
    // component swizzle can repair.
    case PixelFormat::A1R5G5B5_UNORM:
        return Native(MTL::PixelFormatBGR5A1Unorm, true);
    case PixelFormat::A1B5G5R5_UNORM:
        return Swizzled(MTL::PixelFormatBGR5A1Unorm, SwizzleFix::SwapRedBlue);
    // A5B5G5R1 against A1BGR5 needs A<->R and G<->B, which the view applies as
    // SwizzleFix::SwapSpecial.
    case PixelFormat::A5B5G5R1_UNORM:
        return Swizzled(MTL::PixelFormatA1BGR5Unorm, SwizzleFix::SwapSpecial);
    // MTLPixelFormatABGR4Unorm holds alpha in the LOW nibble
    // (VK_FORMAT_R4G4B4A4_UNORM_PACK16), the exact reverse of the guest layout,
    // so the view reverses all four channels.
    case PixelFormat::A4B4G4R4_UNORM:
        return Swizzled(MTL::PixelFormatABGR4Unorm, SwizzleFix::Reverse);

    // Packed 32-bit colour.
    case PixelFormat::A2B10G10R10_UNORM:
        return Native(MTL::PixelFormatRGB10A2Unorm, true, true);
    case PixelFormat::A2B10G10R10_UINT:
        return Native(MTL::PixelFormatRGB10A2Uint, true, true);
    case PixelFormat::A2R10G10B10_UNORM:
        return Native(MTL::PixelFormatBGR10A2Unorm, true);
    case PixelFormat::B10G11R11_FLOAT:
        return Native(MTL::PixelFormatRG11B10Float, true, true);
    case PixelFormat::E5B9G9R9_FLOAT:
        return Native(MTL::PixelFormatRGB9E5Float);

    // Single channel.
    case PixelFormat::R8_UNORM:
        return Native(MTL::PixelFormatR8Unorm, true, true);
    case PixelFormat::R8_SNORM:
        return Native(MTL::PixelFormatR8Snorm, true, true);
    case PixelFormat::R8_SINT:
        return Native(MTL::PixelFormatR8Sint, true, true);
    case PixelFormat::R8_UINT:
        return Native(MTL::PixelFormatR8Uint, true, true);
    case PixelFormat::R16_FLOAT:
        return Native(MTL::PixelFormatR16Float, true, true);
    case PixelFormat::R16_UNORM:
        return Native(MTL::PixelFormatR16Unorm, true, true);
    case PixelFormat::R16_SNORM:
        return Native(MTL::PixelFormatR16Snorm, true, true);
    case PixelFormat::R16_UINT:
        return Native(MTL::PixelFormatR16Uint, true, true);
    case PixelFormat::R16_SINT:
        return Native(MTL::PixelFormatR16Sint, true, true);
    case PixelFormat::R32_FLOAT:
        return Native(MTL::PixelFormatR32Float, true, true);
    case PixelFormat::R32_UINT:
        return Native(MTL::PixelFormatR32Uint, true, true);
    case PixelFormat::R32_SINT:
        return Native(MTL::PixelFormatR32Sint, true, true);

    // Two channels.
    case PixelFormat::R8G8_UNORM:
        return Native(MTL::PixelFormatRG8Unorm, true, true);
    case PixelFormat::R8G8_SNORM:
        return Native(MTL::PixelFormatRG8Snorm, true, true);
    case PixelFormat::R8G8_SINT:
        return Native(MTL::PixelFormatRG8Sint, true, true);
    case PixelFormat::R8G8_UINT:
        return Native(MTL::PixelFormatRG8Uint, true, true);
    case PixelFormat::R16G16_UNORM:
        return Native(MTL::PixelFormatRG16Unorm, true, true);
    case PixelFormat::R16G16_SNORM:
        return Native(MTL::PixelFormatRG16Snorm, true, true);
    case PixelFormat::R16G16_FLOAT:
        return Native(MTL::PixelFormatRG16Float, true, true);
    case PixelFormat::R16G16_UINT:
        return Native(MTL::PixelFormatRG16Uint, true, true);
    case PixelFormat::R16G16_SINT:
        return Native(MTL::PixelFormatRG16Sint, true, true);
    case PixelFormat::R32G32_FLOAT:
        return Native(MTL::PixelFormatRG32Float, true, true);
    case PixelFormat::R32G32_UINT:
        return Native(MTL::PixelFormatRG32Uint, true, true);
    case PixelFormat::R32G32_SINT:
        return Native(MTL::PixelFormatRG32Sint, true, true);

    // Four channels, wide.
    case PixelFormat::R16G16B16A16_FLOAT:
        return Native(MTL::PixelFormatRGBA16Float, true, true);
    case PixelFormat::R16G16B16A16_UNORM:
        return Native(MTL::PixelFormatRGBA16Unorm, true, true);
    case PixelFormat::R16G16B16A16_SNORM:
        return Native(MTL::PixelFormatRGBA16Snorm, true, true);
    case PixelFormat::R16G16B16A16_UINT:
        return Native(MTL::PixelFormatRGBA16Uint, true, true);
    case PixelFormat::R16G16B16A16_SINT:
        return Native(MTL::PixelFormatRGBA16Sint, true, true);
    case PixelFormat::R16G16B16X16_FLOAT:
        // No X variant in Metal; alpha is present but ignored by the guest.
        // Storage-capable for the same reason R16G16B16A16_FLOAT above is: it
        // IS that Metal format. Leaving it off dropped the shader-write usage
        // and with it any compute path that writes this surface.
        return Promoted(MTL::PixelFormatRGBA16Float, true, true);
    case PixelFormat::R32G32B32A32_FLOAT:
        return Native(MTL::PixelFormatRGBA32Float, true, true);
    case PixelFormat::R32G32B32A32_UINT:
        return Native(MTL::PixelFormatRGBA32Uint, true, true);
    case PixelFormat::R32G32B32A32_SINT:
        return Native(MTL::PixelFormatRGBA32Sint, true, true);

    case PixelFormat::R32G32B32_FLOAT:
        return Promoted(MTL::PixelFormatRGBA32Float);
    case PixelFormat::G4R4_UNORM:
        return Promoted(MTL::PixelFormatRG8Unorm);

    // BC / DXT.
    case PixelFormat::BC1_RGBA_UNORM:
        return Native(MTL::PixelFormatBC1_RGBA);
    case PixelFormat::BC1_RGBA_SRGB:
        return Native(MTL::PixelFormatBC1_RGBA_sRGB);
    case PixelFormat::BC2_UNORM:
        return Native(MTL::PixelFormatBC2_RGBA);
    case PixelFormat::BC2_SRGB:
        return Native(MTL::PixelFormatBC2_RGBA_sRGB);
    case PixelFormat::BC3_UNORM:
        return Native(MTL::PixelFormatBC3_RGBA);
    case PixelFormat::BC3_SRGB:
        return Native(MTL::PixelFormatBC3_RGBA_sRGB);
    case PixelFormat::BC4_UNORM:
        return Native(MTL::PixelFormatBC4_RUnorm);
    case PixelFormat::BC4_SNORM:
        return Native(MTL::PixelFormatBC4_RSnorm);
    case PixelFormat::BC5_UNORM:
        return Native(MTL::PixelFormatBC5_RGUnorm);
    case PixelFormat::BC5_SNORM:
        return Native(MTL::PixelFormatBC5_RGSnorm);
    case PixelFormat::BC6H_UFLOAT:
        return Native(MTL::PixelFormatBC6H_RGBUfloat);
    case PixelFormat::BC6H_SFLOAT:
        return Native(MTL::PixelFormatBC6H_RGBFloat);
    case PixelFormat::BC7_UNORM:
        return Native(MTL::PixelFormatBC7_RGBAUnorm);
    case PixelFormat::BC7_SRGB:
        return Native(MTL::PixelFormatBC7_RGBAUnorm_sRGB);

    // ASTC.
    case PixelFormat::ASTC_2D_4X4_UNORM:
        return Native(MTL::PixelFormatASTC_4x4_LDR);
    case PixelFormat::ASTC_2D_4X4_SRGB:
        return Native(MTL::PixelFormatASTC_4x4_sRGB);
    case PixelFormat::ASTC_2D_5X4_UNORM:
        return Native(MTL::PixelFormatASTC_5x4_LDR);
    case PixelFormat::ASTC_2D_5X4_SRGB:
        return Native(MTL::PixelFormatASTC_5x4_sRGB);
    case PixelFormat::ASTC_2D_5X5_UNORM:
        return Native(MTL::PixelFormatASTC_5x5_LDR);
    case PixelFormat::ASTC_2D_5X5_SRGB:
        return Native(MTL::PixelFormatASTC_5x5_sRGB);
    case PixelFormat::ASTC_2D_6X5_UNORM:
        return Native(MTL::PixelFormatASTC_6x5_LDR);
    case PixelFormat::ASTC_2D_6X5_SRGB:
        return Native(MTL::PixelFormatASTC_6x5_sRGB);
    case PixelFormat::ASTC_2D_6X6_UNORM:
        return Native(MTL::PixelFormatASTC_6x6_LDR);
    case PixelFormat::ASTC_2D_6X6_SRGB:
        return Native(MTL::PixelFormatASTC_6x6_sRGB);
    case PixelFormat::ASTC_2D_8X5_UNORM:
        return Native(MTL::PixelFormatASTC_8x5_LDR);
    case PixelFormat::ASTC_2D_8X5_SRGB:
        return Native(MTL::PixelFormatASTC_8x5_sRGB);
    case PixelFormat::ASTC_2D_8X6_UNORM:
        return Native(MTL::PixelFormatASTC_8x6_LDR);
    case PixelFormat::ASTC_2D_8X6_SRGB:
        return Native(MTL::PixelFormatASTC_8x6_sRGB);
    case PixelFormat::ASTC_2D_8X8_UNORM:
        return Native(MTL::PixelFormatASTC_8x8_LDR);
    case PixelFormat::ASTC_2D_8X8_SRGB:
        return Native(MTL::PixelFormatASTC_8x8_sRGB);
    case PixelFormat::ASTC_2D_10X5_UNORM:
        return Native(MTL::PixelFormatASTC_10x5_LDR);
    case PixelFormat::ASTC_2D_10X5_SRGB:
        return Native(MTL::PixelFormatASTC_10x5_sRGB);
    case PixelFormat::ASTC_2D_10X6_UNORM:
        return Native(MTL::PixelFormatASTC_10x6_LDR);
    case PixelFormat::ASTC_2D_10X6_SRGB:
        return Native(MTL::PixelFormatASTC_10x6_sRGB);
    case PixelFormat::ASTC_2D_10X8_UNORM:
        return Native(MTL::PixelFormatASTC_10x8_LDR);
    case PixelFormat::ASTC_2D_10X8_SRGB:
        return Native(MTL::PixelFormatASTC_10x8_sRGB);
    case PixelFormat::ASTC_2D_10X10_UNORM:
        return Native(MTL::PixelFormatASTC_10x10_LDR);
    case PixelFormat::ASTC_2D_10X10_SRGB:
        return Native(MTL::PixelFormatASTC_10x10_sRGB);
    case PixelFormat::ASTC_2D_12X10_UNORM:
        return Native(MTL::PixelFormatASTC_12x10_LDR);
    case PixelFormat::ASTC_2D_12X10_SRGB:
        return Native(MTL::PixelFormatASTC_12x10_sRGB);
    case PixelFormat::ASTC_2D_12X12_UNORM:
        return Native(MTL::PixelFormatASTC_12x12_LDR);
    case PixelFormat::ASTC_2D_12X12_SRGB:
        return Native(MTL::PixelFormatASTC_12x12_sRGB);


    // Depth and stencil.
    case PixelFormat::D32_FLOAT:
        return Native(MTL::PixelFormatDepth32Float, true);
    case PixelFormat::D16_UNORM:
        return Native(MTL::PixelFormatDepth16Unorm, true);
    case PixelFormat::S8_UINT:
        return Native(MTL::PixelFormatStencil8, true);
    case PixelFormat::X8_D24_UNORM:
        // No 24-bit-only depth in Metal. Widening to 32-bit float depth is
        // safe: it strictly increases precision over 24-bit unorm across the
        // 0..1 range the guest uses.
        return Promoted(MTL::PixelFormatDepth32Float, true);
    case PixelFormat::D24_UNORM_S8_UINT:
    case PixelFormat::S8_UINT_D24_UNORM:
        // Resolved against the device below, Apple GPUs have no D24S8.
        return Native(MTL::PixelFormatDepth24Unorm_Stencil8, true);
    case PixelFormat::D32_FLOAT_S8_UINT:
        return Native(MTL::PixelFormatDepth32Float_Stencil8, true);

    default:
        return Unsupported();
    }
}

/// Compressed families are wholly absent on some of the hardware we support,
/// not just slow, so they have to be gated instead of assumed.
bool IsCompressedFamilySupported(const Device& device, PixelFormat pixel_format) {
    using namespace VideoCore::Surface;

    if (IsPixelFormatBCn(pixel_format)) {
        return device.SupportsBCTextureCompression();
    }
    if (IsPixelFormatASTC(pixel_format)) {
        // ASTC and ETC2 are Apple-GPU features. An Intel Mac has neither, and
        // the texture cache must decompress on the CPU instead.
        return device.IsTileBased();
    }
    return true;
}

} // Anonymous namespace

bool IsCompressedFamilyNative(const Device& device,
                              VideoCore::Surface::PixelFormat pixel_format) {
    return IsCompressedFamilySupported(device, pixel_format);
}

FormatInfo SurfaceFormat(const Device& device, PixelFormat pixel_format) {
    FormatInfo info = BaseSurfaceFormat(pixel_format);

    if (info.support == FormatSupport::Unsupported) {
        return info;
    }

    // A compressed family the device lacks is DECOMPRESSED, not dropped. The
    // shared cache decodes on the CPU into the uncompressed format named here,
    // with Image::Image setting ImageFlagBits::Converted to route it. Returning
    // Unsupported would leave the texture null instead.
    if (!IsCompressedFamilySupported(device, pixel_format)) {
        info.format = VideoCore::Surface::IsPixelFormatSRGB(pixel_format)
                          ? MTL::PixelFormatRGBA8Unorm_sRGB
                          : MTL::PixelFormatRGBA8Unorm;
        info.support = FormatSupport::Promoted;
        info.swizzle_fix = SwizzleFix::None;
        info.attachable = false;
        info.storage = false;
        return info;
    }

    // D24S8 does not exist on Apple GPUs. Promote to D32S8 rather than failing:
    // it costs 4 bytes per pixel more but is otherwise a superset, and depth
    // precision only improves.
    if (info.format == MTL::PixelFormatDepth24Unorm_Stencil8 &&
        !device.SupportsDepth24Stencil8()) {
        info.format = MTL::PixelFormatDepth32Float_Stencil8;
        info.support = FormatSupport::Promoted;
    }

    return info;
}

MTL::CompareFunction DepthCompareFunction(Tegra::Texture::DepthCompareFunc func) {
    using Func = Tegra::Texture::DepthCompareFunc;
    switch (func) {
    case Func::Never:
        return MTL::CompareFunctionNever;
    case Func::Less:
        return MTL::CompareFunctionLess;
    case Func::Equal:
        return MTL::CompareFunctionEqual;
    case Func::LessEqual:
        return MTL::CompareFunctionLessEqual;
    case Func::Greater:
        return MTL::CompareFunctionGreater;
    case Func::NotEqual:
        return MTL::CompareFunctionNotEqual;
    case Func::GreaterEqual:
        return MTL::CompareFunctionGreaterEqual;
    case Func::Always:
        return MTL::CompareFunctionAlways;
    }
    return MTL::CompareFunctionAlways;
}

MTL::SamplerMinMagFilter SamplerFilter(Tegra::Texture::TextureFilter filter) {
    switch (filter) {
    case Tegra::Texture::TextureFilter::Nearest:
        return MTL::SamplerMinMagFilterNearest;
    case Tegra::Texture::TextureFilter::Linear:
        return MTL::SamplerMinMagFilterLinear;
    }
    return MTL::SamplerMinMagFilterLinear;
}

MTL::SamplerMipFilter SamplerMipFilter(Tegra::Texture::TextureMipmapFilter filter) {
    switch (filter) {
    case Tegra::Texture::TextureMipmapFilter::None:
        return MTL::SamplerMipFilterNotMipmapped;
    case Tegra::Texture::TextureMipmapFilter::Nearest:
        return MTL::SamplerMipFilterNearest;
    case Tegra::Texture::TextureMipmapFilter::Linear:
        return MTL::SamplerMipFilterLinear;
    }
    return MTL::SamplerMipFilterLinear;
}

MTL::SamplerReductionMode SamplerReductionMode(Tegra::Texture::SamplerReduction reduction) {
    // One-to-one: Metal offers the same three modes on the plain sampler
    // descriptor, where Vulkan needs VK_EXT_sampler_filter_minmax.
    switch (reduction) {
    case Tegra::Texture::SamplerReduction::WeightedAverage:
        return MTL::SamplerReductionModeWeightedAverage;
    case Tegra::Texture::SamplerReduction::Min:
        return MTL::SamplerReductionModeMinimum;
    case Tegra::Texture::SamplerReduction::Max:
        return MTL::SamplerReductionModeMaximum;
    }
    return MTL::SamplerReductionModeWeightedAverage;
}

MTL::SamplerAddressMode WrapMode(const Device& device, Tegra::Texture::WrapMode wrap_mode,
                                 Tegra::Texture::TextureFilter filter) {
    switch (wrap_mode) {
    case Tegra::Texture::WrapMode::Wrap:
        return MTL::SamplerAddressModeRepeat;
    case Tegra::Texture::WrapMode::Mirror:
        return MTL::SamplerAddressModeMirrorRepeat;
    case Tegra::Texture::WrapMode::ClampToEdge:
        return MTL::SamplerAddressModeClampToEdge;
    case Tegra::Texture::WrapMode::Border:
        return MTL::SamplerAddressModeClampToBorderColor;
    case Tegra::Texture::WrapMode::Clamp:
        // Maxwell's Clamp is GL_CLAMP, which resolves differently per filter:
        // nearest takes the edge texel, linear blends towards the border.
        return filter == Tegra::Texture::TextureFilter::Nearest
                   ? MTL::SamplerAddressModeClampToEdge
                   : MTL::SamplerAddressModeClampToBorderColor;
    case Tegra::Texture::WrapMode::MirrorOnceClampToEdge:
        return MTL::SamplerAddressModeMirrorClampToEdge;
    case Tegra::Texture::WrapMode::MirrorOnceBorder:
        // Metal has no mirror-once-to-border. Edge is the closest behaviour
        // and matches what the Vulkan backend falls back to on drivers lacking
        // VK_KHR_sampler_mirror_clamp_to_edge.
        return MTL::SamplerAddressModeMirrorClampToEdge;
    case Tegra::Texture::WrapMode::MirrorOnceClampOGL:
        return MTL::SamplerAddressModeMirrorClampToEdge;
    }
    return MTL::SamplerAddressModeClampToEdge;
}

} // namespace Metal
