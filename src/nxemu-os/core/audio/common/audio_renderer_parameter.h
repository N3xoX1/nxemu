// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "core/audio/renderer/behavior/behavior_info.h"
#include "core/audio/renderer/memory/memory_pool_info.h"
#include "core/audio/renderer/upsampler/upsampler_manager.h"
#include <cstdint>

namespace AudioCore {
/**
 * Execution mode of the audio renderer.
 * Only Auto is currently supported.
 */
enum class ExecutionMode : uint8_t {
    Auto,
    Manual,
};

/**
 * Parameters from the game, passed to the audio renderer for initialisation.
 */
struct AudioRendererParameterInternal {
    /* 0x00 */ uint32_t sample_rate;
    /* 0x04 */ uint32_t sample_count;
    /* 0x08 */ uint32_t mixes;
    /* 0x0C */ uint32_t sub_mixes;
    /* 0x10 */ uint32_t voices;
    /* 0x14 */ uint32_t sinks;
    /* 0x18 */ uint32_t effects;
    /* 0x1C */ uint32_t perf_frames;
    /* 0x20 */ uint8_t voice_drop_enabled;
    /* 0x21 */ uint8_t unk_21;
    /* 0x22 */ uint8_t rendering_device;
    /* 0x23 */ ExecutionMode execution_mode;
    /* 0x24 */ uint32_t splitter_infos;
    /* 0x28 */ int32_t splitter_destinations;
    /* 0x2C */ uint32_t external_context_size;
    /* 0x30 */ uint32_t revision;
};
static_assert(sizeof(AudioRendererParameterInternal) == 0x34,
              "AudioRendererParameterInternal has the wrong size!");

/**
 * Context for rendering, contains a bunch of useful fields for the command generator.
 */
struct AudioRendererSystemContext {
    int32_t session_id;
    int8_t channels;
    int16_t mix_buffer_count;
    Renderer::BehaviorInfo* behavior;
    std::span<int32_t> depop_buffer;
    Renderer::UpsamplerManager* upsampler_manager;
    Renderer::MemoryPoolInfo* memory_pool_info;
};

} // namespace AudioCore
