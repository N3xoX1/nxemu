// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "yuzu_shader_recompiler/backend/spirv/spirv_emit_context.h"

namespace Shader::Backend::SPIRV {
namespace {
void MemoryBarrier(EmitContext& ctx, spv::Scope scope) {
    const spv::MemorySemanticsMask semantics{
        spv::MemorySemanticsMask::AcquireRelease | spv::MemorySemanticsMask::UniformMemory |
        spv::MemorySemanticsMask::WorkgroupMemory | spv::MemorySemanticsMask::AtomicCounterMemory |
        spv::MemorySemanticsMask::ImageMemory};
    ctx.OpMemoryBarrier(ctx.Const(static_cast<uint32_t>(scope)), ctx.Const(static_cast<uint32_t>(semantics)));
}

/// The memory scope of a workgroup memory barrier. Vulkan allows the Workgroup memory scope in
/// compute programs; tessellation control programs would need the Vulkan memory model, and the
/// other stages have no workgroup. Elsewhere the device scope, which every stage allows, orders
/// at least as much.
spv::Scope WorkgroupMemoryScope(const EmitContext& ctx) {
    return ctx.stage == Stage::Compute ? spv::Scope::Workgroup : spv::Scope::Device;
}
} // Anonymous namespace

void EmitBarrier(EmitContext& ctx) {
    if (ctx.stage == Stage::TessellationControl) {
        // A tessellation control barrier orders the patch's outputs by itself, and the Workgroup
        // memory scope is not allowed in this stage without the Vulkan memory model. glslang emits
        // barrier() here with the Invocation memory scope and no semantics.
        ctx.OpControlBarrier(ctx.Const(static_cast<uint32_t>(spv::Scope::Workgroup)),
                             ctx.Const(static_cast<uint32_t>(spv::Scope::Invocation)),
                             ctx.u32_zero_value);
        return;
    }
    const spv::Scope execution{spv::Scope::Workgroup};
    const spv::Scope memory{spv::Scope::Workgroup};
    const spv::MemorySemanticsMask memory_semantics{spv::MemorySemanticsMask::AcquireRelease |
                                spv::MemorySemanticsMask::WorkgroupMemory};
    ctx.OpControlBarrier(ctx.Const(static_cast<uint32_t>(execution)),
                         ctx.Const(static_cast<uint32_t>(memory)),
                         ctx.Const(static_cast<uint32_t>(memory_semantics)));
}

void EmitWorkgroupMemoryBarrier(EmitContext& ctx) {
    MemoryBarrier(ctx, WorkgroupMemoryScope(ctx));
}

void EmitDeviceMemoryBarrier(EmitContext& ctx) {
    MemoryBarrier(ctx, spv::Scope::Device);
}

} // namespace Shader::Backend::SPIRV
