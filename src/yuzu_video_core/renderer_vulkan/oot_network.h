// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <unordered_map>
#include <vector>

#include <cstdint>
#include "yuzu_shader_recompiler/frontend/ampere/instruction.h"
#include "yuzu_video_core/ir/compute_command.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/textures/texture.h"

namespace Tegra {
class MemoryManager;
}

namespace VideoCore {
class RasterizerInterface;
}

namespace Vulkan {

/// The Legend of Zelda: Ocarina of Time (Switch 2) sends its movies and its tonemapped scene through tensor
/// networks. The direct Ampere translation (NXEMU_AMPERE_DIRECT) runs them as the game does; replacing
/// their output passes with scaled copies skips that work.
class OotNetwork {
public:
    using RenderTarget = VideoCommon::IR::TargetsBlock::Surface;

    static constexpr uint64_t PROGRAM_ID = 0x0400486024DEC000ULL;

    explicit OotNetwork(VideoCore::RasterizerInterface& rasterizer);

    /// Remembers the target of a draw that can hold the tonemapped scene.
    void TrackDraw(const RenderTarget& target);

    /// Returns true when the dispatch belongs to a network and must not run.
    bool ReplaceDispatch(const VideoCommon::IR::ComputeCommand& command, Tegra::MemoryManager& gpu_memory);

private:
    using Image = Tegra::Texture::TICEntry;

    struct Program {
        /// Start of the code, to notice that the game put another program at the same address
        Shader::Ampere::Instruction first;
        Shader::Ampere::Instruction last;
        GPUVAddr last_address{};
        /// Offsets in constant buffer 0 of the handles of the sampled and the stored images
        std::vector<uint32_t> reads;
        std::vector<uint32_t> stores;
        bool is_scene_output{};
        bool is_scene_network{};
        bool decodes_srgb{};
    };

    const Program& FindProgram(Tegra::MemoryManager& gpu_memory, GPUVAddr address);
    bool ReplaceMovieDispatch(const VideoCommon::IR::ComputeCommand& command, Tegra::MemoryManager& gpu_memory,
                              const Program& program);
    bool ReplaceSceneOutput(const VideoCommon::IR::ComputeCommand& command, Tegra::MemoryManager& gpu_memory);

    VideoCore::RasterizerInterface& m_rasterizer;
    std::unordered_map<GPUVAddr, Program> m_programs;

    /// Picture the running movie network reads
    std::optional<Image> m_movie_input;
    uint32_t m_movie_dispatches_left{};
    bool m_movie_copy_failed{};

    /// Latest draw target that can hold the tonemapped scene
    std::optional<RenderTarget> m_scene;
    /// Images of the previous scene output pass
    uint32_t m_scene_input_width{};
    uint32_t m_scene_input_height{};
    GPUVAddr m_scene_output{};
    /// The output pass, the only reader of the scene network, was replaced last time
    bool m_scene_replaced{};
    /// Network dispatches skipped since the last output pass
    uint32_t m_network_skips{};
    bool m_logged_network_skip{};
    bool m_logged_scene_copy{};
    bool m_logged_scene_failure{};
};

} // namespace Vulkan
