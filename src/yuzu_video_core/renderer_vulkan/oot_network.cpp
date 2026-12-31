// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>

#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ampere/program_override.h"
#include "yuzu_video_core/engines/fermi_2d.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/native_program.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/renderer_vulkan/oot_network.h"
#include "yuzu_video_core/textures/decoders.h"

namespace Vulkan {

using Shader::Ampere::Instruction;
using Tegra::Engines::Fermi2D;
using Tegra::Texture::TextureFormat;
using Tegra::Texture::TICEntry;

namespace {

// Keys of the programs version 1.0.0 and update 1.1.1 finish a scene with
constexpr std::array<uint64_t, 7> SCENE_OUTPUT_KEYS{
    0x1e49acb491d9fb59ULL, 0x2142429c43740683ULL, 0xd01939a775921a6cULL, 0x33c278200d771cd9ULL,
    0x83deec1743ddee73ULL, 0x58bdd5733e364169ULL, 0xda6df3e54c716df2ULL,
};

// Keys of the scene network that only the scene output pass reads
constexpr std::array<uint64_t, 1> SCENE_NETWORK_KEYS{
    0x966bfec3ab678da5ULL,
};
constexpr uint32_t MAX_NETWORK_SKIPS = 4;

// Offsets in constant buffer 0 of the handles of the scene output pass. It samples the scene from before the tonemap.
constexpr uint32_t SCENE_INPUT_HANDLE = 0xC0;
constexpr uint32_t SCENE_OUTPUT_HANDLE = 0xD0;

// The first pass of the movie network is the only one that reads a picture here and stores none
constexpr uint32_t MOVIE_INPUT_HANDLE = 0x58;
// A network that never reaches its output pass must not swallow other dispatches for long
constexpr uint32_t MAX_MOVIE_DISPATCHES = 32;
constexpr uint32_t MIN_MOVIE_SIZE = 64;

struct ImageHandle {
    uint32_t buffer;
    uint32_t offset;
};

ImageHandle HandleOf(const Instruction& instruction) {
    return {(instruction.words[1] >> 22) & 0x1F, ((instruction.words[1] >> 8) & 0x3FFF) * 4};
}

void AddOffset(std::vector<uint32_t>& offsets, const ImageHandle& handle) {
    if (handle.buffer == 0 && std::ranges::find(offsets, handle.offset) == offsets.end()) {
        offsets.push_back(handle.offset);
    }
}

std::optional<TICEntry> ReadImage(const VideoCommon::IR::ComputeCommand& command, Tegra::MemoryManager& gpu_memory,
                                  uint32_t handle_offset) {
    const GPUVAddr buffer = command.constant_buffer_addresses[0];
    if (!command.Enabled(0) || handle_offset + sizeof(uint32_t) > command.constant_buffer_sizes[0] ||
        !gpu_memory.IsFullyMappedRange(buffer + handle_offset, sizeof(uint32_t))) {
        return std::nullopt;
    }
    const uint32_t handle = gpu_memory.Read<uint32_t>(buffer + handle_offset);
    const uint32_t index = handle & 0xFFFFF;
    const GPUVAddr address = command.texture_table + uint64_t{index} * sizeof(TICEntry);
    if (handle == 0 || index > command.TextureTableLimit() || !gpu_memory.IsFullyMappedRange(address, sizeof(TICEntry))) {
        return std::nullopt;
    }
    TICEntry image;
    gpu_memory.ReadBlock(address, &image, sizeof(image));
    if (image.Address() == 0 || !image.IsBlockLinear() || image.Width() == 0 || image.Height() == 0) {
        return std::nullopt;
    }
    return image;
}

std::optional<Tegra::RenderTargetFormat> CopyFormat(TextureFormat format) {
    switch (format) {
    case TextureFormat::B10G11R11:
        return Tegra::RenderTargetFormat::B10G11R11_FLOAT;
    case TextureFormat::R16G16B16A16:
        return Tegra::RenderTargetFormat::R16G16B16A16_FLOAT;
    case TextureFormat::A8B8G8R8:
        return Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
    case TextureFormat::A2B10G10R10:
        return Tegra::RenderTargetFormat::A2B10G10R10_UNORM;
    default:
        return std::nullopt;
    }
}

Fermi2D::Surface MakeSurface(GPUVAddr address, uint32_t width, uint32_t height, Tegra::RenderTargetFormat format,
                             const std::array<uint32_t, 3>& block) {
    Fermi2D::Surface surface{};
    surface.format = format;
    surface.linear = Fermi2D::MemoryLayout::BlockLinear;
    surface.block_width.Assign(block[0]);
    surface.block_height.Assign(block[1]);
    surface.block_depth.Assign(block[2]);
    surface.depth = 1;
    surface.width = width;
    surface.height = height;
    surface.addr_upper = static_cast<uint32_t>(address >> 32);
    surface.addr_lower = static_cast<uint32_t>(address);
    return surface;
}

std::optional<Fermi2D::Surface> MakeSurface(const TICEntry& image) {
    const std::optional<Tegra::RenderTargetFormat> format = CopyFormat(image.format);
    if (!format) {
        return std::nullopt;
    }
    return MakeSurface(image.Address(), image.Width(), image.Height(), *format,
                       {image.block_width, image.block_height, image.block_depth});
}

bool CopyScaled(VideoCore::RasterizerInterface& rasterizer, const Fermi2D::Surface& source,
                const Fermi2D::Surface& destination, Fermi2D::Operation operation) {
    const Fermi2D::Config config{
        .operation = operation,
        .filter = Fermi2D::Filter::Bilinear,
        .must_accelerate = true,
        .dst_x0 = 0,
        .dst_y0 = 0,
        .dst_x1 = static_cast<int32_t>(destination.width),
        .dst_y1 = static_cast<int32_t>(destination.height),
        .src_x0 = 0,
        .src_y0 = 0,
        .src_x1 = static_cast<int32_t>(source.width),
        .src_y1 = static_cast<int32_t>(source.height),
    };
    return rasterizer.AccelerateSurfaceCopy(Fermi2D::DecodeSurface(source),
                                            Fermi2D::DecodeSurface(destination), config);
}

/// Whether to is from enlarged up to four times, with about the same aspect ratio
bool IsUpscaleOf(const TICEntry& from, const TICEntry& to) {
    const uint64_t from_width = from.Width();
    const uint64_t from_height = from.Height();
    const uint64_t to_width = to.Width();
    const uint64_t to_height = to.Height();
    const uint64_t cross_a = to_width * from_height;
    const uint64_t cross_b = to_height * from_width;
    const uint64_t difference = cross_a > cross_b ? cross_a - cross_b : cross_b - cross_a;
    return from.Address() != to.Address() && to_width > from_width && to_width <= from_width * 4 &&
           difference * 32 <= cross_a;
}

bool SameInstruction(const Instruction& a, const Instruction& b) {
    return std::memcmp(&a, &b, sizeof(Instruction)) == 0;
}

} // Anonymous namespace

OotNetwork::OotNetwork(VideoCore::RasterizerInterface& rasterizer) : m_rasterizer{rasterizer} {}

void OotNetwork::TrackDraw(const RenderTarget& target) {
    // The tonemap is the last draw of the scene's size before the output pass, whichever shader draws it
    if (target.format != VideoCore::Surface::PixelFormat::B10G11R11_FLOAT ||
        target.tiling != VideoCommon::IR::SurfaceTiling::Block || target.address == 0 ||
        target.address == m_scene_output || m_scene_input_width == 0 ||
        target.width != m_scene_input_width || target.height != m_scene_input_height) {
        return;
    }
    m_scene = target;
}

bool OotNetwork::ReplaceDispatch(const VideoCommon::IR::ComputeCommand& command, Tegra::MemoryManager& gpu_memory) {
    const GPUVAddr address = command.program_base + command.program_start;
    const Program& program = FindProgram(gpu_memory, address);
    if (program.is_scene_output) {
        m_scene_replaced = ReplaceSceneOutput(command, gpu_memory);
        m_network_skips = 0;
        return m_scene_replaced;
    }
    if (program.is_scene_network) {
        // Its result is only read by the output pass, which a copy of the tonemapped scene replaces.
        // It dispatches twice a frame: more skips without an output pass run it again.
        if (m_scene_replaced && ++m_network_skips > MAX_NETWORK_SKIPS) {
            m_scene_replaced = false;
        }
        if (m_scene_replaced) {
            if (!std::exchange(m_logged_network_skip, true)) {
                LOG_INFO(Render_Vulkan, "Scene network skipped while its output pass is replaced");
            }
            return true;
        }
        return false;
    }
    return ReplaceMovieDispatch(command, gpu_memory, program);
}

const OotNetwork::Program& OotNetwork::FindProgram(Tegra::MemoryManager& gpu_memory, GPUVAddr address) {
    const auto read = [&gpu_memory](GPUVAddr from) {
        Instruction instruction{};
        if (gpu_memory.IsFullyMappedRange(from, sizeof(instruction))) {
            gpu_memory.ReadBlockUnsafe(from, &instruction, sizeof(instruction));
        }
        return instruction;
    };
    Program& program = m_programs[address];
    if (program.last_address != 0 && SameInstruction(program.first, read(address)) &&
        SameInstruction(program.last, read(program.last_address))) {
        return program;
    }
    program = {};
    std::vector<Instruction> code;
    try {
        code = VideoCommon::ReadNativeCode(gpu_memory, address);
    } catch (const Shader::Exception& exception) {
        LOG_ERROR(Render_Vulkan, "{}", exception.what());
        return program;
    }
    bool has_srgb_threshold = false;
    bool has_srgb_exponent = false;
    for (const Instruction& instruction : code) {
        switch (instruction.words[0] & 0xFFF) {
        case 0xb60: // TEX
        case 0xb63: // TLD4
        case 0xb66: // TLD
        case 0xb6d: // TXD
            AddOffset(program.reads, HandleOf(instruction));
            break;
        case 0xb9b: // SUST.P
            AddOffset(program.stores, HandleOf(instruction));
            break;
        case 0x434:
            has_srgb_threshold |= instruction.words[1] == 0x292D292D;
            break;
        case 0x832:
            has_srgb_exponent |= instruction.words[1] == 0x40CC40CC;
            break;
        default:
            break;
        }
    }
    const uint64_t key = Shader::Ampere::NativeProgramKey(code);
    program.is_scene_output = std::ranges::find(SCENE_OUTPUT_KEYS, key) != SCENE_OUTPUT_KEYS.end();
    program.is_scene_network = std::ranges::find(SCENE_NETWORK_KEYS, key) != SCENE_NETWORK_KEYS.end();
    program.decodes_srgb = has_srgb_threshold && has_srgb_exponent;
    program.first = code.front();
    program.last = code.back();
    program.last_address = address + (code.size() - 1) * sizeof(Instruction);
    return program;
}

bool OotNetwork::ReplaceMovieDispatch(const VideoCommon::IR::ComputeCommand& command, Tegra::MemoryManager& gpu_memory,
                                      const Program& program) {
    if (m_movie_copy_failed) {
        return false;
    }
    if (program.stores.empty() && program.reads.size() == 1 && program.reads.front() == MOVIE_INPUT_HANDLE) {
        m_movie_input = ReadImage(command, gpu_memory, MOVIE_INPUT_HANDLE);
        if (m_movie_input && (m_movie_input->Width() < MIN_MOVIE_SIZE || m_movie_input->Height() < MIN_MOVIE_SIZE)) {
            m_movie_input.reset();
        }
        m_movie_dispatches_left = m_movie_input ? MAX_MOVIE_DISPATCHES : 0;
        return m_movie_input.has_value();
    }
    if (!m_movie_input) {
        return false;
    }
    for (const uint32_t store : program.stores) {
        const std::optional<Image> output = ReadImage(command, gpu_memory, store);
        if (!output || !IsUpscaleOf(*m_movie_input, *output)) {
            continue;
        }
        const std::optional<Fermi2D::Surface> source = MakeSurface(*m_movie_input);
        const std::optional<Fermi2D::Surface> destination = MakeSurface(*output);
        const Fermi2D::Operation operation =
            program.decodes_srgb ? Fermi2D::Operation::SrcCopySrgbToLinear : Fermi2D::Operation::SrcCopy;
        const bool copied = source && destination && CopyScaled(m_rasterizer, *source, *destination, operation);
        if (!copied) {
            LOG_ERROR(Render_Vulkan, "Cannot copy a {}x{} movie picture of format {:#x} to {}x{} format {:#x}",
                      m_movie_input->Width(), m_movie_input->Height(), static_cast<uint32_t>(m_movie_input->format.Value()),
                      output->Width(), output->Height(), static_cast<uint32_t>(output->format.Value()));
            m_movie_copy_failed = true;
        }
        m_movie_input.reset();
        return copied;
    }
    if (--m_movie_dispatches_left == 0) {
        m_movie_input.reset();
    }
    return true;
}

bool OotNetwork::ReplaceSceneOutput(const VideoCommon::IR::ComputeCommand& command, Tegra::MemoryManager& gpu_memory) {
    const std::optional<RenderTarget> scene = std::exchange(m_scene, std::nullopt);
    const std::optional<Image> input = ReadImage(command, gpu_memory, SCENE_INPUT_HANDLE);
    const std::optional<Image> output = ReadImage(command, gpu_memory, SCENE_OUTPUT_HANDLE);
    if (!input || !output || output->format != TextureFormat::B10G11R11) {
        if (!std::exchange(m_logged_scene_failure, true)) {
            LOG_ERROR(Render_Vulkan, "Unexpected images in the scene's output pass");
        }
        return false;
    }
    // Draws are compared with the previous pass, so the first one only tells what to look for
    m_scene_input_width = input->Width();
    m_scene_input_height = input->Height();
    m_scene_output = output->Address();
    if (!scene || scene->address == m_scene_output || scene->width > output->Width() ||
        scene->height > output->Height()) {
        return false;
    }
    // Fermi counts blocks in GOBs
    const Fermi2D::Surface source =
        MakeSurface(scene->address, scene->width, scene->height, Tegra::RenderTargetFormat::B10G11R11_FLOAT,
                    {static_cast<uint32_t>(scene->block_bytes_log2 - Tegra::Texture::GOB_SIZE_X_SHIFT),
                     static_cast<uint32_t>(scene->block_rows_log2 - Tegra::Texture::GOB_SIZE_Y_SHIFT),
                     static_cast<uint32_t>(scene->block_slices_log2 - Tegra::Texture::GOB_SIZE_Z_SHIFT)});
    const bool copied = CopyScaled(m_rasterizer, source, *MakeSurface(*output), Fermi2D::Operation::SrcCopy);
    if (!std::exchange(m_logged_scene_copy, true)) {
        LOG_INFO(Render_Vulkan, "Scene output pass replaced by a copy from {}x{} to {}x{}: {}", scene->width,
                 scene->height, output->Width(), output->Height(), copied);
    }
    return copied;
}

} // namespace Vulkan
