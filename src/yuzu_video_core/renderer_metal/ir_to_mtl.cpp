// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>

#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/renderer_metal/ir_to_mtl.h"

namespace Metal::IrToMTL {

MTL::VertexFormat VertexFormat(IR::VertexLayout layout, IR::VertexNumeric numeric, bool bgra) {
    using Layout = IR::VertexLayout;
    using Numeric = IR::VertexNumeric;

    switch (layout) {
    case Layout::R8:
        switch (numeric) {
        case Numeric::UNorm: return MTL::VertexFormatUCharNormalized;
        case Numeric::SNorm: return MTL::VertexFormatCharNormalized;
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUChar;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatChar;
        default: break;
        }
        break;
    case Layout::R8G8:
    case Layout::G8R8:
        switch (numeric) {
        case Numeric::UNorm: return MTL::VertexFormatUChar2Normalized;
        case Numeric::SNorm: return MTL::VertexFormatChar2Normalized;
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUChar2;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatChar2;
        default: break;
        }
        break;
    case Layout::R8G8B8:
        switch (numeric) {
        case Numeric::UNorm: return MTL::VertexFormatUChar3Normalized;
        case Numeric::SNorm: return MTL::VertexFormatChar3Normalized;
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUChar3;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatChar3;
        default: break;
        }
        break;
    case Layout::R8G8B8A8:
    case Layout::X8B8G8R8:
        switch (numeric) {
        case Numeric::UNorm:
            return bgra ? MTL::VertexFormatUChar4Normalized_BGRA
                        : MTL::VertexFormatUChar4Normalized;
        case Numeric::SNorm: return MTL::VertexFormatChar4Normalized;
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUChar4;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatChar4;
        default: break;
        }
        break;
    case Layout::R16:
        switch (numeric) {
        case Numeric::UNorm: return MTL::VertexFormatUShortNormalized;
        case Numeric::SNorm: return MTL::VertexFormatShortNormalized;
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUShort;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatShort;
        case Numeric::Float: return MTL::VertexFormatHalf;
        default: break;
        }
        break;
    case Layout::R16G16:
        switch (numeric) {
        case Numeric::UNorm: return MTL::VertexFormatUShort2Normalized;
        case Numeric::SNorm: return MTL::VertexFormatShort2Normalized;
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUShort2;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatShort2;
        case Numeric::Float: return MTL::VertexFormatHalf2;
        default: break;
        }
        break;
    case Layout::R16G16B16:
        switch (numeric) {
        case Numeric::UNorm: return MTL::VertexFormatUShort3Normalized;
        case Numeric::SNorm: return MTL::VertexFormatShort3Normalized;
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUShort3;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatShort3;
        case Numeric::Float: return MTL::VertexFormatHalf3;
        default: break;
        }
        break;
    case Layout::R16G16B16A16:
        switch (numeric) {
        case Numeric::UNorm: return MTL::VertexFormatUShort4Normalized;
        case Numeric::SNorm: return MTL::VertexFormatShort4Normalized;
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUShort4;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatShort4;
        case Numeric::Float: return MTL::VertexFormatHalf4;
        default: break;
        }
        break;
    case Layout::R32:
        switch (numeric) {
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUInt;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatInt;
        case Numeric::Float: return MTL::VertexFormatFloat;
        default: break;
        }
        break;
    case Layout::R32G32:
        switch (numeric) {
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUInt2;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatInt2;
        case Numeric::Float: return MTL::VertexFormatFloat2;
        default: break;
        }
        break;
    case Layout::R32G32B32:
        switch (numeric) {
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUInt3;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatInt3;
        case Numeric::Float: return MTL::VertexFormatFloat3;
        default: break;
        }
        break;
    case Layout::R32G32B32A32:
        switch (numeric) {
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUInt4;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatInt4;
        case Numeric::Float: return MTL::VertexFormatFloat4;
        default: break;
        }
        break;
    case Layout::A2B10G10R10:
        switch (numeric) {
        case Numeric::UNorm: return MTL::VertexFormatUInt1010102Normalized;
        case Numeric::SNorm: return MTL::VertexFormatInt1010102Normalized;
        default: break;
        }
        break;
    case Layout::B10G11R11:
        // Float only: a packed float format with no sign bit has no meaningful
        // normalised or integer reading, and Vulkan likewise handles this size
        // only in its Numeric::Float branch. Anything else falls through to Invalid
        // so the unsupported-attribute path reports it.
        switch (numeric) {
        case Numeric::Float: return MTL::VertexFormatFloatRG11B10;
        default: break;
        }
        break;
    case Layout::A8:
        // Same handling as R8, one 8-bit component, and Vulkan maps the two
        // sizes to the same format in all six type branches (maxwell_to_vk.cpp).
        // Only UNorm and UInt were covered here, so an SNorm, SInt, UScaled or
        // SScaled A8 attribute fell through to Invalid and the caller dropped it.
        // See the warning below, a dropped position collapses the mesh to the
        // origin.
        switch (numeric) {
        case Numeric::UNorm: return MTL::VertexFormatUCharNormalized;
        case Numeric::SNorm: return MTL::VertexFormatCharNormalized;
        case Numeric::UInt: case Numeric::UScaled: return MTL::VertexFormatUChar;
        case Numeric::SInt: case Numeric::SScaled: return MTL::VertexFormatChar;
        default: break;
        }
        break;
    default:
        break;
    }

    // Worth a warning: the caller drops the attribute entirely, so a dropped
    // position collapses the mesh to the origin.
    static std::atomic<uint32_t> reported{0};
    if (reported++ < 8) {
        LOG_WARNING(Render_Metal, "Unsupported vertex format: layout {} numeric {}",
                    static_cast<uint32_t>(layout), static_cast<uint32_t>(numeric));
    }
    return MTL::VertexFormatInvalid;
}

uint32_t VertexFormatSize(MTL::VertexFormat format) {
    switch (format) {
    case MTL::VertexFormatUChar:
    case MTL::VertexFormatChar:
    case MTL::VertexFormatUCharNormalized:
    case MTL::VertexFormatCharNormalized:
        return 1;
    case MTL::VertexFormatUChar2:
    case MTL::VertexFormatChar2:
    case MTL::VertexFormatUChar2Normalized:
    case MTL::VertexFormatChar2Normalized:
    case MTL::VertexFormatUShort:
    case MTL::VertexFormatShort:
    case MTL::VertexFormatUShortNormalized:
    case MTL::VertexFormatShortNormalized:
    case MTL::VertexFormatHalf:
        return 2;
    // Metal packs the three-component byte formats into three bytes, not four.
    case MTL::VertexFormatUChar3:
    case MTL::VertexFormatChar3:
    case MTL::VertexFormatUChar3Normalized:
    case MTL::VertexFormatChar3Normalized:
        return 3;
    case MTL::VertexFormatUChar4:
    case MTL::VertexFormatChar4:
    case MTL::VertexFormatUChar4Normalized:
    case MTL::VertexFormatChar4Normalized:
    case MTL::VertexFormatUShort2:
    case MTL::VertexFormatShort2:
    case MTL::VertexFormatUShort2Normalized:
    case MTL::VertexFormatShort2Normalized:
    case MTL::VertexFormatHalf2:
    case MTL::VertexFormatUInt:
    case MTL::VertexFormatInt:
    case MTL::VertexFormatFloat:
    case MTL::VertexFormatUInt1010102Normalized:
    case MTL::VertexFormatInt1010102Normalized:
    case MTL::VertexFormatFloatRG11B10:
        return 4;
    case MTL::VertexFormatUShort3:
    case MTL::VertexFormatShort3:
    case MTL::VertexFormatUShort3Normalized:
    case MTL::VertexFormatShort3Normalized:
    case MTL::VertexFormatHalf3:
        return 6;
    case MTL::VertexFormatUShort4:
    case MTL::VertexFormatShort4:
    case MTL::VertexFormatUShort4Normalized:
    case MTL::VertexFormatShort4Normalized:
    case MTL::VertexFormatHalf4:
    case MTL::VertexFormatUInt2:
    case MTL::VertexFormatInt2:
    case MTL::VertexFormatFloat2:
        return 8;
    case MTL::VertexFormatUInt3:
    case MTL::VertexFormatInt3:
    case MTL::VertexFormatFloat3:
        return 12;
    case MTL::VertexFormatUInt4:
    case MTL::VertexFormatInt4:
    case MTL::VertexFormatFloat4:
        return 16;
    default:
        return 0;
    }
}

MTL::PrimitiveType PrimitiveTopology(IR::Topology topology) {
    using Topology = IR::Topology;
    switch (topology) {
    case Topology::Points:
        return MTL::PrimitiveTypePoint;
    case Topology::Lines:
        return MTL::PrimitiveTypeLine;
    case Topology::LineStrip:
        return MTL::PrimitiveTypeLineStrip;
    case Topology::Triangles:
        return MTL::PrimitiveTypeTriangle;
    case Topology::TriangleStrip:
        return MTL::PrimitiveTypeTriangleStrip;
    default:
        // Metal has no fans, loops, adjacency primitives or quads, these get
        // rewritten into triangle or line lists before the draw.
        LOG_DEBUG(Render_Metal, "Topology {} needs index conversion",
                  static_cast<uint32_t>(topology));
        return MTL::PrimitiveTypeTriangle;
    }
}

MTL::PrimitiveTopologyClass TopologyClass(IR::Topology topology) {
    switch (topology) {
    case IR::Topology::Points:
        return MTL::PrimitiveTopologyClassPoint;
    case IR::Topology::Lines:
    case IR::Topology::LineLoop:
    case IR::Topology::LineStrip:
        return MTL::PrimitiveTopologyClassLine;
    default:
        return MTL::PrimitiveTopologyClassTriangle;
    }
}

} // namespace Metal::IrToMTL
