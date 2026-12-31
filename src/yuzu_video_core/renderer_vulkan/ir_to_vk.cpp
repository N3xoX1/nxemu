// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/renderer_vulkan/ir_to_vk.h"

#include "module_common/assert_format.h"
#include "module_common/log.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"

namespace Vulkan::IrToVK {

VkPrimitiveTopology PrimitiveTopology(IR::Topology topology) {
    switch (topology) {
    case IR::Topology::Points:
        return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case IR::Topology::Lines:
        return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case IR::Topology::LineLoop:
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case IR::Topology::LineStrip:
        return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case IR::Topology::Triangles:
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case IR::Topology::TriangleStrip:
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case IR::Topology::TriangleFan:
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    case IR::Topology::LinesAdjacency:
        return VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
    case IR::Topology::LineStripAdjacency:
        return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY;
    case IR::Topology::TrianglesAdjacency:
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
    case IR::Topology::TriangleStripAdjacency:
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
    case IR::Topology::Quads:
    case IR::Topology::QuadStrip:
        // Quads are expanded to triangles.
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case IR::Topology::Patches:
        return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
    case IR::Topology::Polygon:
        LOG_WARNING(Render_Vulkan, "Draw mode is Polygon with a polygon mode of lines should be a "
                                   "single body and not a bunch of triangles.");
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    }
    UNIMPLEMENTED_MSG("Unimplemented topology={}", topology);
    return {};
}

uint32_t VertexFormatSize(VkFormat format) noexcept {
    switch (format) {
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8_SINT:
    case VK_FORMAT_R8_USCALED:
    case VK_FORMAT_R8_SSCALED:
        return 1;
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R8G8_USCALED:
    case VK_FORMAT_R8G8_SSCALED:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16_USCALED:
    case VK_FORMAT_R16_SSCALED:
    case VK_FORMAT_R16_SFLOAT:
        return 2;
    case VK_FORMAT_R8G8B8_UNORM:
    case VK_FORMAT_R8G8B8_SNORM:
    case VK_FORMAT_R8G8B8_UINT:
    case VK_FORMAT_R8G8B8_SINT:
    case VK_FORMAT_R8G8B8_USCALED:
    case VK_FORMAT_R8G8B8_SSCALED:
        return 3;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R8G8B8A8_USCALED:
    case VK_FORMAT_R8G8B8A8_SSCALED:
    case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16_USCALED:
    case VK_FORMAT_R16G16_SSCALED:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_SNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_A2B10G10R10_SINT_PACK32:
    case VK_FORMAT_A2B10G10R10_USCALED_PACK32:
    case VK_FORMAT_A2B10G10R10_SSCALED_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        return 4;
    case VK_FORMAT_R16G16B16_UNORM:
    case VK_FORMAT_R16G16B16_SNORM:
    case VK_FORMAT_R16G16B16_UINT:
    case VK_FORMAT_R16G16B16_SINT:
    case VK_FORMAT_R16G16B16_USCALED:
    case VK_FORMAT_R16G16B16_SSCALED:
    case VK_FORMAT_R16G16B16_SFLOAT:
        return 6;
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16B16A16_USCALED:
    case VK_FORMAT_R16G16B16A16_SSCALED:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32_SFLOAT:
        return 8;
    case VK_FORMAT_R32G32B32_UINT:
    case VK_FORMAT_R32G32B32_SINT:
    case VK_FORMAT_R32G32B32_SFLOAT:
        return 12;
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R32G32B32A32_SFLOAT:
        return 16;
    default:
        return 0;
    }
}

namespace {

constexpr IR::VertexLayout DropLastVertexComponent(IR::VertexLayout size) noexcept {
    switch (size) {
    case IR::VertexLayout::R32G32B32A32:
        return IR::VertexLayout::R32G32B32;
    case IR::VertexLayout::R32G32B32:
        return IR::VertexLayout::R32G32;
    case IR::VertexLayout::R32G32:
        return IR::VertexLayout::R32;
    case IR::VertexLayout::R16G16B16A16:
        return IR::VertexLayout::R16G16B16;
    case IR::VertexLayout::R16G16B16:
        return IR::VertexLayout::R16G16;
    case IR::VertexLayout::R16G16:
        return IR::VertexLayout::R16;
    case IR::VertexLayout::R8G8B8A8:
    case IR::VertexLayout::X8B8G8R8:
        return IR::VertexLayout::R8G8B8;
    case IR::VertexLayout::R8G8B8:
        return IR::VertexLayout::R8G8;
    case IR::VertexLayout::R8G8:
    case IR::VertexLayout::G8R8:
        return IR::VertexLayout::R8;
    default:
        return size;
    }
}

} // Anonymous namespace

VkFormat VertexFormat(const Device& device, IR::VertexNumeric type, IR::VertexLayout size,
                      bool bgra) {
    if (device.MustEmulateScaledFormats()) {
        if (type == IR::VertexNumeric::SScaled) {
            type = IR::VertexNumeric::SInt;
        } else if (type == IR::VertexNumeric::UScaled) {
            type = IR::VertexNumeric::UInt;
        }
    }

    const VkFormat format{([&]() {
        switch (type) {
        case IR::VertexNumeric::None:
            ASSERT_MSG(false, "Invalid vertex attribute type!");
            break;
        case IR::VertexNumeric::UNorm:
            switch (size) {
            case IR::VertexLayout::R8:
            case IR::VertexLayout::A8:
                return VK_FORMAT_R8_UNORM;
            case IR::VertexLayout::R8G8:
            case IR::VertexLayout::G8R8:
                return VK_FORMAT_R8G8_UNORM;
            case IR::VertexLayout::R8G8B8:
                return VK_FORMAT_R8G8B8_UNORM;
            case IR::VertexLayout::R8G8B8A8:
            case IR::VertexLayout::X8B8G8R8:
                return bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
            case IR::VertexLayout::R16:
                return VK_FORMAT_R16_UNORM;
            case IR::VertexLayout::R16G16:
                return VK_FORMAT_R16G16_UNORM;
            case IR::VertexLayout::R16G16B16:
                return VK_FORMAT_R16G16B16_UNORM;
            case IR::VertexLayout::R16G16B16A16:
                return VK_FORMAT_R16G16B16A16_UNORM;
            case IR::VertexLayout::A2B10G10R10:
                return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            default:
                break;
            }
            break;
        case IR::VertexNumeric::SNorm:
            switch (size) {
            case IR::VertexLayout::R8:
            case IR::VertexLayout::A8:
                return VK_FORMAT_R8_SNORM;
            case IR::VertexLayout::R8G8:
            case IR::VertexLayout::G8R8:
                return VK_FORMAT_R8G8_SNORM;
            case IR::VertexLayout::R8G8B8:
                return VK_FORMAT_R8G8B8_SNORM;
            case IR::VertexLayout::R8G8B8A8:
            case IR::VertexLayout::X8B8G8R8:
                return VK_FORMAT_R8G8B8A8_SNORM;
            case IR::VertexLayout::R16:
                return VK_FORMAT_R16_SNORM;
            case IR::VertexLayout::R16G16:
                return VK_FORMAT_R16G16_SNORM;
            case IR::VertexLayout::R16G16B16:
                return VK_FORMAT_R16G16B16_SNORM;
            case IR::VertexLayout::R16G16B16A16:
                return VK_FORMAT_R16G16B16A16_SNORM;
            case IR::VertexLayout::A2B10G10R10:
                return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
            default:
                break;
            }
            break;
        case IR::VertexNumeric::UScaled:
            switch (size) {
            case IR::VertexLayout::R8:
            case IR::VertexLayout::A8:
                return VK_FORMAT_R8_USCALED;
            case IR::VertexLayout::R8G8:
            case IR::VertexLayout::G8R8:
                return VK_FORMAT_R8G8_USCALED;
            case IR::VertexLayout::R8G8B8:
                return VK_FORMAT_R8G8B8_USCALED;
            case IR::VertexLayout::R8G8B8A8:
            case IR::VertexLayout::X8B8G8R8:
                return VK_FORMAT_R8G8B8A8_USCALED;
            case IR::VertexLayout::R16:
                return VK_FORMAT_R16_USCALED;
            case IR::VertexLayout::R16G16:
                return VK_FORMAT_R16G16_USCALED;
            case IR::VertexLayout::R16G16B16:
                return VK_FORMAT_R16G16B16_USCALED;
            case IR::VertexLayout::R16G16B16A16:
                return VK_FORMAT_R16G16B16A16_USCALED;
            case IR::VertexLayout::A2B10G10R10:
                return VK_FORMAT_A2B10G10R10_USCALED_PACK32;
            default:
                break;
            }
            break;
        case IR::VertexNumeric::SScaled:
            switch (size) {
            case IR::VertexLayout::R8:
            case IR::VertexLayout::A8:
                return VK_FORMAT_R8_SSCALED;
            case IR::VertexLayout::R8G8:
            case IR::VertexLayout::G8R8:
                return VK_FORMAT_R8G8_SSCALED;
            case IR::VertexLayout::R8G8B8:
                return VK_FORMAT_R8G8B8_SSCALED;
            case IR::VertexLayout::R8G8B8A8:
            case IR::VertexLayout::X8B8G8R8:
                return VK_FORMAT_R8G8B8A8_SSCALED;
            case IR::VertexLayout::R16:
                return VK_FORMAT_R16_SSCALED;
            case IR::VertexLayout::R16G16:
                return VK_FORMAT_R16G16_SSCALED;
            case IR::VertexLayout::R16G16B16:
                return VK_FORMAT_R16G16B16_SSCALED;
            case IR::VertexLayout::R16G16B16A16:
                return VK_FORMAT_R16G16B16A16_SSCALED;
            case IR::VertexLayout::A2B10G10R10:
                return VK_FORMAT_A2B10G10R10_SSCALED_PACK32;
            default:
                break;
            }
            break;
        case IR::VertexNumeric::UInt:
            switch (size) {
            case IR::VertexLayout::R8:
            case IR::VertexLayout::A8:
                return VK_FORMAT_R8_UINT;
            case IR::VertexLayout::R8G8:
            case IR::VertexLayout::G8R8:
                return VK_FORMAT_R8G8_UINT;
            case IR::VertexLayout::R8G8B8:
                return VK_FORMAT_R8G8B8_UINT;
            case IR::VertexLayout::R8G8B8A8:
            case IR::VertexLayout::X8B8G8R8:
                return VK_FORMAT_R8G8B8A8_UINT;
            case IR::VertexLayout::R16:
                return VK_FORMAT_R16_UINT;
            case IR::VertexLayout::R16G16:
                return VK_FORMAT_R16G16_UINT;
            case IR::VertexLayout::R16G16B16:
                return VK_FORMAT_R16G16B16_UINT;
            case IR::VertexLayout::R16G16B16A16:
                return VK_FORMAT_R16G16B16A16_UINT;
            case IR::VertexLayout::R32:
                return VK_FORMAT_R32_UINT;
            case IR::VertexLayout::R32G32:
                return VK_FORMAT_R32G32_UINT;
            case IR::VertexLayout::R32G32B32:
                return VK_FORMAT_R32G32B32_UINT;
            case IR::VertexLayout::R32G32B32A32:
                return VK_FORMAT_R32G32B32A32_UINT;
            case IR::VertexLayout::A2B10G10R10:
                return VK_FORMAT_A2B10G10R10_UINT_PACK32;
            default:
                break;
            }
            break;
        case IR::VertexNumeric::SInt:
            switch (size) {
            case IR::VertexLayout::R8:
            case IR::VertexLayout::A8:
                return VK_FORMAT_R8_SINT;
            case IR::VertexLayout::R8G8:
            case IR::VertexLayout::G8R8:
                return VK_FORMAT_R8G8_SINT;
            case IR::VertexLayout::R8G8B8:
                return VK_FORMAT_R8G8B8_SINT;
            case IR::VertexLayout::R8G8B8A8:
            case IR::VertexLayout::X8B8G8R8:
                return VK_FORMAT_R8G8B8A8_SINT;
            case IR::VertexLayout::R16:
                return VK_FORMAT_R16_SINT;
            case IR::VertexLayout::R16G16:
                return VK_FORMAT_R16G16_SINT;
            case IR::VertexLayout::R16G16B16:
                return VK_FORMAT_R16G16B16_SINT;
            case IR::VertexLayout::R16G16B16A16:
                return VK_FORMAT_R16G16B16A16_SINT;
            case IR::VertexLayout::R32:
                return VK_FORMAT_R32_SINT;
            case IR::VertexLayout::R32G32:
                return VK_FORMAT_R32G32_SINT;
            case IR::VertexLayout::R32G32B32:
                return VK_FORMAT_R32G32B32_SINT;
            case IR::VertexLayout::R32G32B32A32:
                return VK_FORMAT_R32G32B32A32_SINT;
            case IR::VertexLayout::A2B10G10R10:
                return VK_FORMAT_A2B10G10R10_SINT_PACK32;
            default:
                break;
            }
            break;
        case IR::VertexNumeric::Float:
            switch (size) {
            case IR::VertexLayout::R16:
                return VK_FORMAT_R16_SFLOAT;
            case IR::VertexLayout::R16G16:
                return VK_FORMAT_R16G16_SFLOAT;
            case IR::VertexLayout::R16G16B16:
                return VK_FORMAT_R16G16B16_SFLOAT;
            case IR::VertexLayout::R16G16B16A16:
                return VK_FORMAT_R16G16B16A16_SFLOAT;
            case IR::VertexLayout::R32:
                return VK_FORMAT_R32_SFLOAT;
            case IR::VertexLayout::R32G32:
                return VK_FORMAT_R32G32_SFLOAT;
            case IR::VertexLayout::R32G32B32:
                return VK_FORMAT_R32G32B32_SFLOAT;
            case IR::VertexLayout::R32G32B32A32:
                return VK_FORMAT_R32G32B32A32_SFLOAT;
            case IR::VertexLayout::B10G11R11:
                return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
            default:
                break;
            }
            break;
        }
        return VK_FORMAT_UNDEFINED;
    })()};

    if (format == VK_FORMAT_UNDEFINED) {
        UNIMPLEMENTED_MSG("Unimplemented vertex format of type={} and size={}", type, size);
    }

    return device.GetSupportedFormat(format, VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT,
                                     FormatType::Buffer);
}

VkFormat VertexFormat(const Device& device, IR::VertexNumeric type, IR::VertexLayout size,
                      uint32_t offset, uint32_t stride, uint32_t used_components, bool bgra) {
    // Attributes reading past their binding stride are invalid on portability hosts and are
    // fetched incorrectly by Metal. Drop trailing components the shader never reads until the
    // format fits; keep the original format when that is impossible.
    const VkFormat original = VertexFormat(device, type, size, bgra);
    // A swapped format starts with the third component: dropping the last ones is not possible
    if (stride == 0 || offset >= stride || bgra) {
        return original;
    }
    const uint32_t original_size = VertexFormatSize(original);
    if (original_size == 0 || original_size <= stride - offset) {
        return original;
    }

    IR::VertexLayout reduced_size = size;
    while (true) {
        const IR::VertexLayout next_size = DropLastVertexComponent(reduced_size);
        if (next_size == reduced_size) {
            return original;
        }
        if (IR::ComponentCount(next_size) < used_components) {
            // A valid host layout cannot be obtained by discarding guest data that is read.
            // Keep the original format; such layouts require a separate repacking path.
            return original;
        }
        reduced_size = next_size;

        const VkFormat reduced = VertexFormat(device, type, reduced_size, false);
        const uint32_t host_size = VertexFormatSize(reduced);
        if (host_size != 0 && host_size <= stride - offset &&
            device.IsFormatSupported(reduced, VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT,
                                     FormatType::Buffer)) {
            return reduced;
        }
    }
}

VkIndexType IndexFormat(IR::IndexFormat index_format) {
    switch (index_format) {
    case IR::IndexFormat::U8:
        return VK_INDEX_TYPE_UINT8_EXT;
    case IR::IndexFormat::U16:
        return VK_INDEX_TYPE_UINT16;
    case IR::IndexFormat::U32:
        return VK_INDEX_TYPE_UINT32;
    }
    UNIMPLEMENTED_MSG("Unimplemented index_format={}", index_format);
    return {};
}

VkPolygonMode PolygonMode(IR::PolygonMode polygon_mode) {
    switch (polygon_mode) {
    case IR::PolygonMode::Point:
        return VK_POLYGON_MODE_POINT;
    case IR::PolygonMode::Line:
        return VK_POLYGON_MODE_LINE;
    case IR::PolygonMode::Fill:
        return VK_POLYGON_MODE_FILL;
    }
    UNIMPLEMENTED_MSG("Unimplemented polygon mode={}", polygon_mode);
    return {};
}

VkViewportCoordinateSwizzleNV ViewportSwizzle(IR::ViewportSwizzle swizzle) {
    switch (swizzle) {
    case IR::ViewportSwizzle::PositiveX:
        return VK_VIEWPORT_COORDINATE_SWIZZLE_POSITIVE_X_NV;
    case IR::ViewportSwizzle::NegativeX:
        return VK_VIEWPORT_COORDINATE_SWIZZLE_NEGATIVE_X_NV;
    case IR::ViewportSwizzle::PositiveY:
        return VK_VIEWPORT_COORDINATE_SWIZZLE_POSITIVE_Y_NV;
    case IR::ViewportSwizzle::NegativeY:
        return VK_VIEWPORT_COORDINATE_SWIZZLE_NEGATIVE_Y_NV;
    case IR::ViewportSwizzle::PositiveZ:
        return VK_VIEWPORT_COORDINATE_SWIZZLE_POSITIVE_Z_NV;
    case IR::ViewportSwizzle::NegativeZ:
        return VK_VIEWPORT_COORDINATE_SWIZZLE_NEGATIVE_Z_NV;
    case IR::ViewportSwizzle::PositiveW:
        return VK_VIEWPORT_COORDINATE_SWIZZLE_POSITIVE_W_NV;
    case IR::ViewportSwizzle::NegativeW:
        return VK_VIEWPORT_COORDINATE_SWIZZLE_NEGATIVE_W_NV;
    }
    ASSERT_MSG(false, "Invalid swizzle={}", swizzle);
    return {};
}

} // namespace Vulkan::IrToVK
