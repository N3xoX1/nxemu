// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <bit>
#include <optional>
#include <vector>

#include "yuzu_shader_recompiler/frontend/ampere/direct/visitor.h"
#include "yuzu_shader_recompiler/frontend/ir/modifiers.h"

// Texture instructions (sm_70 to sm_89).
//
//   texture: 0xbXX a constant buffer word, offset / 4 at 40-53 and bank at 54-58;
//            0xfXX a uniform register at 40; 0x3XX (.B, bit 59) a register among the values
//   16-23 first destination (the first two returned components), 64-71 second destination
//   (the third and fourth), 72-75 component mask, 24-31 Ra and 32-39 Rb (the values)
//   59 .B, 60 packed values, 61-63 dimension (0 1D, 1 2D, 2 3D, 3 CUBE, 4 ARRAY_1D, 5 ARRAY_2D,
//   7 ARRAY_CUBE), 76 offsets, 77 .NDV, 78 depth compare (TEX, TLD4) or multisample (TLD),
//   79-80 results (0 float, 1 half rounded to nearest, 2 half rounded toward zero), 81-83 a fault predicate, 87-89 level mode (0 implicit, 1 zero,
//   2 bias, 3 level), 90 .NODEP
//
// The values form one list: [array index] coordinates [handle] [level or bias] [offsets]
// [depth reference] [sample]. Ra holds its first part (the array index and coordinates) and Rb
// the rest. Packed (bit 60), a list of up to four values is split evenly instead, Ra taking
// ceil(n / 2): 1+0, 1+1, 2+1, 2+2. Mesa NAK's nak_nir_lower_tex.c builds the same lists.

namespace Shader::Ampere {
namespace {

struct Dimension {
    Shader::TextureType type;
    uint32_t coordinates; // without the array index
    bool array;
};

std::optional<Dimension> DimensionOf(uint32_t value) {
    switch (value) {
    case 0:
        return Dimension{Shader::TextureType::Color1D, 1, false};
    case 1:
        return Dimension{Shader::TextureType::Color2D, 2, false};
    case 2:
        return Dimension{Shader::TextureType::Color3D, 3, false};
    case 3:
        return Dimension{Shader::TextureType::ColorCube, 3, false};
    case 4:
        return Dimension{Shader::TextureType::ColorArray1D, 1, true};
    case 5:
        return Dimension{Shader::TextureType::ColorArray2D, 2, true};
    case 7:
        return Dimension{Shader::TextureType::ColorArrayCube, 3, true};
    default:
        return std::nullopt;
    }
}

/// Reads the value list of a texture instruction from Ra and Rb
class Values {
public:
    Values(Visitor& v_, uint32_t first_part, uint32_t total) : v{v_} {
        const bool packed = v.Bit(60);
        in_a = packed && total <= 4 ? (total + 1) / 2 : first_part;
        a = v.VReg(24);
        b = v.VReg(32);
    }

    IR::U32 U32(uint32_t i) {
        if (i < in_a) {
            return v.X(Visitor::Next(a, static_cast<int>(i)));
        }
        return v.X(Visitor::Next(b, static_cast<int>(i - in_a)));
    }
    IR::F32 F32(uint32_t i) {
        return v.ir.BitCast<IR::F32>(U32(i));
    }

private:
    Visitor& v;
    uint32_t in_a;
    IR::Reg a;
    IR::Reg b;
};

/// The coordinates as the IR takes them: floats (or integers for fetches), the array layer last
IR::Value Coordinates(Visitor& v, Values& values, const Dimension& dim, bool integer) {
    std::vector<IR::Value> parts;
    const uint32_t first = dim.array ? 1 : 0;
    for (uint32_t i = 0; i < dim.coordinates; ++i) {
        parts.push_back(integer ? IR::Value{values.U32(first + i)} : IR::Value{values.F32(first + i)});
    }
    if (dim.array) {
        // An integer layer, its low 16 bits used
        const IR::U32 layer = values.U32(0);
        parts.push_back(integer ? IR::Value{layer} : IR::Value{v.ir.ConvertUToF(32, 16, layer)});
    }
    switch (parts.size()) {
    case 1:
        return parts[0];
    case 2:
        return v.ir.CompositeConstruct(parts[0], parts[1]);
    case 3:
        return v.ir.CompositeConstruct(parts[0], parts[1], parts[2]);
    default:
        return v.ir.CompositeConstruct(parts[0], parts[1], parts[2], parts[3]);
    }
}

/// Offsets packed 4 bits (8 for gathers) per component
IR::Value Offsets(Visitor& v, const IR::U32& packed, uint32_t count, uint32_t bits) {
    const auto component = [&](uint32_t i) {
        return v.ir.BitFieldExtract(packed, v.ir.Imm32(i * bits), v.ir.Imm32(bits), true);
    };
    switch (count) {
    case 1:
        return component(0);
    case 2:
        return v.ir.CompositeConstruct(component(0), component(1));
    default:
        return v.ir.CompositeConstruct(component(0), component(1), component(2));
    }
}

} // Anonymous namespace

/// The texture of a texture instruction: its constant buffer word for 0xbXX forms, which the
/// texture pass tracks as it does a handle loaded from a constant buffer, or a uniform register
static std::optional<IR::Value> FixedHandle(Visitor& v) {
    switch (v.Opcode() >> 8) {
    case 0xb:
        return IR::Value{v.ir.GetCbuf(v.ir.Imm32(v.Bits(54, 5)), v.ir.Imm32(v.Bits(40, 14) * 4))};
    case 0xf:
        return IR::Value{v.X(v.UReg(40))};
    default:
        return std::nullopt;
    }
}

/// Writes the returned components: the first two enabled ones to the first destination and the
/// one after it, the others to the second destination. With half results (bits 79-80 = 1, .F16.RN)
/// each pair goes into one register instead, the first of the pair in the low half and +0 in the
/// high half when the pair is incomplete, as Maxwell's TEXS.F16 packs them.
static void WriteResults(Visitor& v, const IR::Value& sample, uint32_t mask, bool scalar_result) {
    const IR::Reg dst = v.Dst();
    const IR::Reg dst2 = v.VReg(64);
    std::vector<IR::F32> values;
    for (uint32_t element = 0; element < 4; ++element) {
        if (((mask >> element) & 1) != 0) {
            values.push_back(scalar_result ? IR::F32{sample} : IR::F32{v.ir.CompositeExtract(sample, element)});
        }
    }
    if (v.Bits(79, 2) == 1) {
        for (size_t pair = 0; pair * 2 < values.size(); ++pair) {
            const IR::F32 high = pair * 2 + 1 < values.size() ? values[pair * 2 + 1] : v.ir.Imm32(0.0f);
            v.X(pair == 0 ? dst : dst2, v.ir.PackHalf2x16(v.ir.CompositeConstruct(values[pair * 2], high)));
        }
        return;
    }
    for (size_t written = 0; written < values.size(); ++written) {
        const IR::Reg target = written < 2 ? Visitor::Next(dst, static_cast<int>(written))
                                           : Visitor::Next(dst2, static_cast<int>(written - 2));
        v.F(target, values[written]);
    }
}

static void CheckCommon(Visitor& v, bool has_fault = true) {
    // TMML has no fault predicate field
    v.Require(!has_fault || v.Bits(81, 3) == 7, "texture fault predicate");
    // Half results rounded toward zero (2) are not done; TMML has no half form
    v.Require(v.Bits(79, 2) == 0 || (v.Bits(79, 2) == 1 && has_fault), "texture half float results");
    const uint32_t mask = v.Bits(72, 4);
    v.Require(mask != 0, "texture empty mask");
    // With no second destination, a third component's register is unclear: leave it to the
    // lowering
    v.Require(v.VReg(64) != IR::Reg::RZ || std::popcount(mask) <= 2 || v.Dst() == IR::Reg::RZ,
              "texture components without a second destination");
}

void Visitor::TEX() {
    CheckCommon(*this);
    const auto dim = DimensionOf(Bits(61, 3));
    Require(dim.has_value(), "TEX dimension");
    const uint32_t lod_mode = Bits(87, 3);
    Require(lod_mode <= 3, "TEX level mode");
    const bool offsets = Bit(76);
    const bool depth = Bit(78);
    std::optional<IR::Value> handle = FixedHandle(*this);
    const uint32_t first_part = dim->coordinates + (dim->array ? 1 : 0);
    const bool has_lod = lod_mode == 2 || lod_mode == 3;
    const uint32_t total = first_part + (handle ? 0 : 1) + (has_lod ? 1 : 0) + (offsets ? 1 : 0) + (depth ? 1 : 0);
    Values values{*this, first_part, total};
    const IR::Value coords = Coordinates(*this, values, *dim, false);
    uint32_t next = first_part;
    if (!handle) {
        handle = IR::Value{values.U32(next++)};
    }
    const IR::F32 lod = has_lod ? values.F32(next++) : ir.Imm32(0.0f);
    IR::Value offset;
    if (offsets) {
        Require(dim->type != Shader::TextureType::ColorCube && dim->type != Shader::TextureType::ColorArrayCube,
                "TEX cube offsets");
        offset = Offsets(*this, values.U32(next++), dim->coordinates, 4);
    }
    IR::F32 dref;
    if (depth) {
        dref = values.F32(next++);
    }
    IR::TextureInstInfo info{};
    info.type.Assign(dim->type);
    info.is_depth.Assign(depth ? 1 : 0);
    info.has_bias.Assign(lod_mode == 2 ? 1 : 0);
    info.ndv_is_active.Assign(Bit(77) ? 1 : 0);
    const bool explicit_lod = lod_mode == 1 || lod_mode == 3;
    IR::F32 lod_clamp;
    IR::Value sample;
    if (!depth) {
        sample = explicit_lod ? ir.ImageSampleExplicitLod(*handle, coords, lod, offset, info)
                              : ir.ImageSampleImplicitLod(*handle, coords, lod, offset, lod_clamp, info);
    } else {
        sample = explicit_lod ? IR::Value{ir.ImageSampleDrefExplicitLod(*handle, coords, dref, lod, offset, info)}
                              : IR::Value{ir.ImageSampleDrefImplicitLod(*handle, coords, dref, lod, offset,
                                                                        lod_clamp, info)};
    }
    const uint32_t mask = Bits(72, 4);
    if (depth) {
        Require(Bits(79, 2) == 0, "TEX depth compare half results");
        // One result, then 1.0 for the other components
        uint32_t written = 0;
        for (uint32_t element = 0; element < 4; ++element) {
            if (((mask >> element) & 1) == 0) {
                continue;
            }
            const IR::F32 value = element < 3 ? IR::F32{sample} : ir.Imm32(1.0f);
            const IR::Reg target = written < 2 ? Next(Dst(), static_cast<int>(written))
                                               : Next(VReg(64), static_cast<int>(written - 2));
            F(target, value);
            ++written;
        }
        return;
    }
    WriteResults(*this, sample, mask, false);
}

void Visitor::TLD() {
    CheckCommon(*this);
    const auto dim = DimensionOf(Bits(61, 3));
    Require(dim.has_value() && dim->type != Shader::TextureType::ColorCube &&
                dim->type != Shader::TextureType::ColorArrayCube,
            "TLD dimension");
    const uint32_t lod_mode = Bits(87, 3);
    Require(lod_mode == 1 || lod_mode == 3, "TLD level mode");
    const bool offsets = Bit(76);
    const bool multisample = Bit(78);
    std::optional<IR::Value> handle = FixedHandle(*this);
    const uint32_t first_part = dim->coordinates + (dim->array ? 1 : 0);
    const bool has_lod = lod_mode == 3;
    const uint32_t total =
        first_part + (handle ? 0 : 1) + (has_lod ? 1 : 0) + (offsets ? 1 : 0) + (multisample ? 1 : 0);
    Values values{*this, first_part, total};
    const IR::Value coords = Coordinates(*this, values, *dim, true);
    uint32_t next = first_part;
    if (!handle) {
        handle = IR::Value{values.U32(next++)};
    }
    const IR::U32 lod = has_lod ? values.U32(next++) : ir.Imm32(0);
    IR::Value offset;
    if (offsets) {
        offset = Offsets(*this, values.U32(next++), dim->coordinates, 4);
    }
    IR::U32 sample_index;
    if (multisample) {
        sample_index = values.U32(next++);
    }
    IR::TextureInstInfo info{};
    info.type.Assign(dim->type);
    const IR::Value sample = ir.ImageFetch(*handle, coords, offset, lod, sample_index, info);
    WriteResults(*this, sample, Bits(72, 4), false);
}

void Visitor::TLD4() {
    // The gathered component at 87-88; offsets at 76-77: 1 one packed word, 8 bits each (.AOFFI);
    // 2 an offset per gathered texel (.PTP), two words of four bytes x0 y0 x1 y1 and x2 y2 x3 y3,
    // each a signed 6-bit value in its byte as Maxwell's TLD4.PTP takes them. The result's
    // component i is the texel at offset i.
    CheckCommon(*this);
    const auto dim = DimensionOf(Bits(61, 3));
    Require(dim.has_value(), "TLD4 dimension");
    const uint32_t offset_mode = Bits(76, 2);
    Require(offset_mode <= 2, "TLD4 offset mode");
    Require(offset_mode != 2 || dim->type == Shader::TextureType::Color2D ||
                dim->type == Shader::TextureType::ColorArray2D,
            "TLD4 per pixel offsets dimension");
    const bool depth = Bit(78);
    std::optional<IR::Value> handle = FixedHandle(*this);
    const uint32_t first_part = dim->coordinates + (dim->array ? 1 : 0);
    const uint32_t total = first_part + (handle ? 0 : 1) + offset_mode + (depth ? 1 : 0);
    Values values{*this, first_part, total};
    const IR::Value coords = Coordinates(*this, values, *dim, false);
    uint32_t next = first_part;
    if (!handle) {
        handle = IR::Value{values.U32(next++)};
    }
    IR::Value offset;
    IR::Value offset2;
    if (offset_mode == 1) {
        offset = Offsets(*this, values.U32(next++), dim->coordinates, 8);
    } else if (offset_mode == 2) {
        const auto taps = [&](const IR::U32& word) {
            const auto part = [&](uint32_t i) {
                return ir.BitFieldExtract(word, ir.Imm32(i * 8), ir.Imm32(6), true);
            };
            return ir.CompositeConstruct(part(0), part(1), part(2), part(3));
        };
        offset = taps(values.U32(next++));
        offset2 = taps(values.U32(next++));
    }
    IR::F32 dref;
    if (depth) {
        dref = values.F32(next++);
    }
    IR::TextureInstInfo info{};
    info.type.Assign(dim->type);
    info.is_depth.Assign(depth ? 1 : 0);
    info.gather_component.Assign(Bits(87, 2));
    const IR::Value sample = depth ? ir.ImageGatherDref(*handle, coords, offset, offset2, dref, info)
                                   : ir.ImageGather(*handle, coords, offset, offset2, info);
    WriteResults(*this, sample, Bits(72, 4), false);
}

void Visitor::TMML() {
    // The level of detail: components 0 and 1 as 8.8 fixed point (as the Maxwell translator
    // gives them), as Maxwell's TMML
    CheckCommon(*this, false);
    const auto dim = DimensionOf(Bits(61, 3));
    Require(dim.has_value(), "TMML dimension");
    const uint32_t mask = Bits(72, 4);
    Require((mask & 0b1100) == 0, "TMML components 2 and 3");
    std::optional<IR::Value> handle = FixedHandle(*this);
    const uint32_t first_part = dim->coordinates + (dim->array ? 1 : 0);
    const uint32_t total = first_part + (handle ? 0 : 1);
    Values values{*this, first_part, total};
    const IR::Value coords = Coordinates(*this, values, *dim, false);
    if (!handle) {
        handle = IR::Value{values.U32(first_part)};
    }
    IR::TextureInstInfo info{};
    info.type.Assign(dim->type);
    const IR::Value lod = ir.ImageQueryLod(*handle, coords, info);
    uint32_t written = 0;
    for (uint32_t element = 0; element < 2; ++element) {
        if (((mask >> element) & 1) == 0) {
            continue;
        }
        const IR::F32 value{ir.CompositeExtract(lod, element)};
        X(Next(Dst(), static_cast<int>(written)), ir.ShiftLeftLogical(ir.ConvertFToU(32, value), ir.Imm32(8)));
        ++written;
    }
}

void Visitor::TXQ() {
    // Bits 60-63: the query (0: dimensions). Bound (0xb6f): the level in Ra; 0x370 (.B): handle
    // in Ra and level in Ra+1; 0xf6f: handle in a uniform register at 40, the level in Ra.
    // Results: width, height, depth, levels, by the mask.
    Require(Bits(60, 4) == 0, "TXQ query");
    const uint32_t mask = Bits(72, 4);
    Require(mask != 0, "TXQ empty mask");
    Require(VReg(64) != IR::Reg::RZ || std::popcount(mask) <= 2, "TXQ components without a second destination");
    std::optional<IR::Value> handle = FixedHandle(*this);
    const IR::Reg a = VReg(24);
    IR::U32 lod;
    if (handle) {
        lod = X(a);
    } else {
        handle = IR::Value{X(a)};
        lod = X(Next(a));
    }
    const IR::Value query = ir.ImageQueryDimension(*handle, lod, ir.Imm1(false));
    uint32_t written = 0;
    for (uint32_t element = 0; element < 4; ++element) {
        if (((mask >> element) & 1) == 0) {
            continue;
        }
        const IR::Reg target = written < 2 ? Next(Dst(), static_cast<int>(written))
                                           : Next(VReg(64), static_cast<int>(written - 2));
        X(target, IR::U32{ir.CompositeExtract(query, element)});
        ++written;
    }
}

void Visitor::TXD() {
    // TXD (0xb6c), a sample with explicit gradients, 2D (1) or ARRAY_2D (5) only. Its values do
    // not follow the TEX list: ptxas (sm_86, tex.grad) puts x, y and then the layer in Ra..Ra+2
    // (the layer clamped to 0xffff first, so its low 16 bits count) and the gradients in
    // Rb..Rb+3 interleaved: dPdx.x, dPdy.x, dPdx.y, dPdy.y, the order the IR takes them. Only the
    // seen form: no offsets, level clamp or half results (bits 76-89 as 0x001e0000), .NODEP at 90.
    CheckCommon(*this);
    Require((insn.words[2] & ~(0xfffu | (1u << 26))) == 0x001e0000u && Bits(59, 2) == 0, "TXD mode");
    const uint32_t dimension = Bits(61, 3);
    Require(dimension == 1 || dimension == 5, "TXD dimension");
    const bool array = dimension == 5;
    const IR::Reg a = VReg(24);
    const IR::Reg b = VReg(32);
    const IR::F32 x = ir.BitCast<IR::F32>(X(a));
    const IR::F32 y = ir.BitCast<IR::F32>(X(Next(a, 1)));
    const IR::Value coords = array ? ir.CompositeConstruct(x, y, ir.ConvertUToF(32, 16, X(Next(a, 2))))
                                   : ir.CompositeConstruct(x, y);
    const auto gradient = [&](int i) { return ir.BitCast<IR::F32>(X(Next(b, i))); };
    const IR::Value derivatives = ir.CompositeConstruct(gradient(0), gradient(1), gradient(2), gradient(3));
    IR::TextureInstInfo info{};
    info.type.Assign(array ? Shader::TextureType::ColorArray2D : Shader::TextureType::Color2D);
    info.num_derivatives.Assign(2);
    const IR::Value sample = ir.ImageGradient(*FixedHandle(*this), coords, derivatives, {}, {}, info);
    WriteResults(*this, sample, Bits(72, 4), false);
}

// Surface instructions (SULD.P 0xb97, SUST.P 0xb9b), with the descriptor in a constant buffer
// word as for textures (offset / 4 at 40-53, bank at 54-58):
//   24-31 the coordinates, 16-23 SULD's first destination, 32-39 SUST's first data register,
//   59-60 none, 61-63 dimension (0 1D, 1 BUFFER, 2 ARRAY_1D, 3 2D, 4 ARRAY_2D, 5 3D), 72-75
//   component mask, 77-80 memory order (0 constant, 4 weak, 5/7/10 strong CTA/GPU/system), 81-83
//   SULD's fault predicate (PT), 84 .IGN (out of bounds accesses are ignored)

namespace {

struct SurfaceDimension {
    Shader::TextureType type;
    uint32_t coordinates; // without the array index, which comes after them
    bool array;
};

std::optional<SurfaceDimension> SurfaceDimensionOf(uint32_t value) {
    switch (value) {
    case 0:
        return SurfaceDimension{Shader::TextureType::Color1D, 1, false};
    case 1:
        return SurfaceDimension{Shader::TextureType::Buffer, 1, false};
    case 2:
        return SurfaceDimension{Shader::TextureType::ColorArray1D, 1, true};
    case 3:
        return SurfaceDimension{Shader::TextureType::Color2D, 2, false};
    case 4:
        return SurfaceDimension{Shader::TextureType::ColorArray2D, 2, true};
    case 5:
        return SurfaceDimension{Shader::TextureType::Color3D, 3, false};
    default:
        return std::nullopt;
    }
}

/// The integer coordinates, the array layer (its low 16 bits) last
IR::Value SurfaceCoordinates(Visitor& v, const SurfaceDimension& dim) {
    const IR::Reg reg = v.VReg(24);
    std::vector<IR::Value> parts;
    for (uint32_t i = 0; i < dim.coordinates; ++i) {
        parts.push_back(v.X(Visitor::Next(reg, static_cast<int>(i))));
    }
    if (dim.array) {
        const IR::U32 layer = v.X(Visitor::Next(reg, static_cast<int>(dim.coordinates)));
        parts.push_back(v.ir.BitFieldExtract(layer, v.ir.Imm32(0), v.ir.Imm32(16)));
    }
    switch (parts.size()) {
    case 1:
        return parts[0];
    case 2:
        return v.ir.CompositeConstruct(parts[0], parts[1]);
    default:
        return v.ir.CompositeConstruct(parts[0], parts[1], parts[2]);
    }
}

/// Whether the memory order (77-80) is strong, which fences the access on both sides
bool StrongSurfaceOrder(Visitor& v) {
    const uint32_t order = v.Bits(77, 4);
    v.Require(order == 0 || order == 4 || order == 5 || order == 7 || order == 10, "surface memory order");
    return order == 5 || order == 7 || order == 10;
}

} // Anonymous namespace

void Visitor::SULD() {
    // SULD.P.<dimension>.IGN Rd, [Ra], bank, offset: a formatted load of the components in the
    // mask, to consecutive registers
    Require(Opcode() == 0xb97, "SULD form");
    Require((insn.words[2] & ~0x1ef00u) == 0x001e0000 && Bits(59, 2) == 0, "SULD mode");
    const auto dim = SurfaceDimensionOf(Bits(61, 3));
    Require(dim.has_value(), "SULD dimension");
    const uint32_t mask = Bits(72, 4);
    Require(mask != 0, "SULD mask");
    const bool strong = StrongSurfaceOrder(*this);
    IR::Reg dest = Dst();
    Require(dest != IR::Reg::RZ, "SULD to RZ");
    IR::TextureInstInfo info{};
    info.type.Assign(dim->type);
    info.image_format.Assign(ImageFormat::Typeless);
    const IR::Value coords = SurfaceCoordinates(*this, *dim);
    if (strong) {
        ir.DeviceMemoryBarrier();
    }
    const IR::Value result = ir.ImageRead(*FixedHandle(*this), coords, info);
    if (strong) {
        ir.DeviceMemoryBarrier();
    }
    for (uint32_t component = 0; component < 4; ++component) {
        if (((mask >> component) & 1) != 0) {
            X(dest, IR::U32{ir.CompositeExtract(result, component)});
            dest = Next(dest);
        }
    }
}

void Visitor::SUST() {
    // SUST.P.<dimension>.IGN [Ra], Rb, bank, offset: a formatted store of the components in the
    // mask (R, RG or RGBA) from consecutive registers. The components the mask leaves out are
    // given as zero, which a format without them drops (what the card writes there is not checked).
    const uint32_t mode = insn.words[2] & ~0x1ef00u;
    Require(mode == 0x00100000 && Bits(59, 2) == 0, "SUST mode");
    const auto dim = SurfaceDimensionOf(Bits(61, 3));
    Require(dim.has_value(), "SUST dimension");
    const uint32_t mask = Bits(72, 4);
    Require(mask == 1 || mask == 3 || mask == 15, "SUST mask");
    const bool strong = StrongSurfaceOrder(*this);
    const IR::Reg data = VReg(32);
    std::array<IR::U32, 4> colors{ir.Imm32(0), ir.Imm32(0), ir.Imm32(0), ir.Imm32(0)};
    for (int i = 0; i < std::popcount(mask); ++i) {
        colors[static_cast<size_t>(i)] = data == IR::Reg::RZ ? ir.Imm32(0) : X(Next(data, i));
    }
    IR::TextureInstInfo info{};
    info.type.Assign(dim->type);
    info.image_format.Assign(ImageFormat::Typeless);
    const IR::Value coords = SurfaceCoordinates(*this, *dim);
    if (strong) {
        ir.DeviceMemoryBarrier();
    }
    ir.ImageWrite(*FixedHandle(*this), coords, ir.CompositeConstruct(colors[0], colors[1], colors[2], colors[3]), info);
    if (strong) {
        ir.DeviceMemoryBarrier();
    }
}

} // namespace Shader::Ampere
