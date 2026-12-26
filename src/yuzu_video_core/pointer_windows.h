// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <span>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/shader_info.h"

namespace Tegra {
class MemoryManager;
namespace Engines {
class Maxwell3D;
}
} // namespace Tegra

namespace VideoCommon {

/// Guest GPU memory bound as a storage buffer for global memory a graphics shader reaches through
/// pointers loaded from a table (Shader::Info::pointer_table_descriptors)
struct PointerWindowRange {
    GPUVAddr gpu_addr{};
    /// Zero for an unused window: it is bound as a null buffer and searched with a zero size
    uint32_t size{};
};

struct PointerWindows {
    std::array<PointerWindowRange, Shader::NUM_POINTER_WINDOWS> ranges{};
    /// The push constant words the shaders read: base low, base high, size, padding
    Shader::Backend::SPIRV::PointerWindowWords words{};
};

/// Reads the pointer tables of a draw's stages and groups what they point to into the windows
class PointerWindowBuilder {
public:
    using StageTables = std::array<std::span<const Shader::PointerTableDescriptor>, 5>;

    /// Every window is aligned down to `alignment` and covers one device-contiguous range, so
    /// the backends bind exactly the range the words describe
    void Build(const Tegra::MemoryManager& gpu_memory, const Tegra::Engines::Maxwell3D& maxwell3d,
               const StageTables& tables, uint32_t alignment, PointerWindows& out);

private:
    std::vector<uint64_t> raw;
    std::vector<GPUVAddr> pointers;
    /// What the last build read and made
    std::vector<uint64_t> last_raw;
    PointerWindows last_out{};
    const Tegra::MemoryManager* last_memory{};
    uint64_t last_generation{};
    uint32_t last_alignment{};
    bool last_valid{};
};

} // namespace VideoCommon
