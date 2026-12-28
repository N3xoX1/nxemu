// SPDX-FileCopyrightText: Copyright 2026 NXEmu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// How draws and dispatches read the resources of a shader, on every host

#include <array>
#include <cstddef>
#include <span>
#include <type_traits>
#include <utility>

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/bindings/draw_bindings.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/pointer_windows.h"
#include "yuzu_video_core/texture_cache/texture_cache_base.h"
#include "yuzu_video_core/textures/texture.h"

namespace VideoCommon::Bindings {

/// The value of every signal the bindings of a draw depend on, now
template <typename BufferCache, typename TextureCache>
[[nodiscard]] Stamp CurrentStamp(const Tegra::Engines::Maxwell3D& maxwell3d,
                                 const Tegra::MemoryManager& gpu_memory,
                                 const BufferCache& buffer_cache,
                                 const TextureCache& texture_cache, uint64_t tick,
                                 bool linked_samplers) {
    return Stamp{
        .channel = &maxwell3d,
        .undeclared = maxwell3d.UndeclaredEffects(),
        .mapping = gpu_memory.MappingGeneration(),
        .buffer_binding = buffer_cache.BindingSignal(),
        .buffer_content = buffer_cache.ContentSignal(),
        .engine_write = buffer_cache.EngineWriteSignal(),
        .view_binding =
            texture_cache.GraphicsTablesTracked() ? texture_cache.ViewBindingSignal() : 0,
        .view_content = texture_cache.ViewContentSignal(),
        .tick = tick,
        .guest_sync = buffer_cache.GuestSyncSignal(),
        .linked_samplers = linked_samplers,
    };
}

/// What changed for a published set of bindings since it was resolved
template <typename BufferCache>
[[nodiscard]] Changes CompareWithBuffers(const Stamp& published, const WatchedVersions& uniforms,
                                         const Stamp& now,
                                         const Tegra::Engines::Maxwell3D& maxwell3d,
                                         const WatchedSlotTable& watched, uint64_t streamed_uniforms,
                                         BufferCache& buffer_cache) {
    return CompareWatched(
        published, uniforms, now, maxwell3d.UniformSignals(), watched, streamed_uniforms,
        [&](uint32_t buffer_index, DAddr begin, DAddr end) noexcept {
            return buffer_cache.WatchedWriteVersion(buffer_index, begin, end);
        },
        [&](DAddr begin, DAddr end) noexcept {
            return buffer_cache.HasUnreportedCpuWrites(begin, end);
        });
}

/// Records the ranges and the write versions of the uniform buffers a draw has just bound
template <typename BufferCache>
void TakeWatchedUniforms(WatchedVersions& uniforms, const WatchedSlotTable& watched,
                         const Tegra::Engines::Maxwell3D& maxwell3d, uint64_t mapping,
                         BufferCache& buffer_cache) {
    uniforms.Take(
        watched, maxwell3d.UniformSignals(), mapping,
        [&](size_t stage, uint32_t slot) noexcept {
            const Tegra::Engines::ConstBufferInfo& cb =
                maxwell3d.state.shader_stages[stage].const_buffers[slot];
            return buffer_cache.UniformBufferDeviceRange(stage, slot, cb.enabled, cb.size);
        },
        [&](size_t stage, uint32_t slot, DAddr begin, DAddr end) noexcept {
            return buffer_cache.WatchedUniformBuffer(stage, slot, begin, end);
        });
}

/// Binds the storage buffers of one stage, after unbinding those of the last draw
template <typename BufferCache, typename Descriptors>
void BindStageStorageBuffers(BufferCache& buffer_cache, size_t stage,
                             const Descriptors& descriptors, PointerWindows& windows) {
    buffer_cache.UnbindGraphicsStorageBuffers(stage);
    size_t index{};
    for (const Shader::StorageBufferDescriptor& desc : descriptors) {
        ASSERT(desc.count == 1);
        if (desc.is_pointer_window) {
            // PointerWindowBuilder checked the range, so every stage binds what the words of the
            // shader describe; an unused window is a null binding searched with a zero size
            const PointerWindowRange& window = windows.ranges[desc.cbuf_offset];
            const auto [bound_addr, bound_size] = buffer_cache.BindGraphicsStorageBufferRange(
                stage, index, window.gpu_addr, window.size, desc.is_written && window.size != 0);
            if (bound_size != window.size) {
                // The mapping changed under the window: the shader must not search a null buffer
                windows.words[desc.cbuf_offset *
                                  Shader::Backend::SPIRV::NUM_POINTER_WINDOW_WORDS +
                              2] = 0;
            }
        } else {
            buffer_cache.BindGraphicsStorageBuffer(stage, index, desc);
        }
        ++index;
    }
}

/// Emits the texture handle of each element of `desc`, laid out the way the shader recompiler
/// describes it: `stride` bytes apart, optionally offset by an index read from a constant buffer,
/// composed with a secondary handle and constant bits. A descriptor with `sources` names one
/// handle per alternative.
/// `bind(bank, count)` returns the bound constant buffer (see DescriptorCbufReader), or nothing
/// when the bank is not enabled: its address may walk into unmapped guest memory.
template <typename Desc, typename Bind, typename Emit>
void ForEachTextureHandle(const Desc& desc, Bind&& bind, bool via_header_index, Emit&& emit) {
    using Tegra::Texture::TexturePair;
    using OptionalBound = std::invoke_result_t<Bind&, uint32_t, uint32_t>;
    const auto emit_array = [&](const auto& d) {
        const OptionalBound primary = bind(d.cbuf_index, d.count);
        if (!primary) {
            for (uint32_t index = 0; index < d.count; ++index) {
                emit(TexturePair(0u, via_header_index));
            }
            return;
        }
        uint32_t uniform_offset{};
        bool checked{};
        bool invalid{};
        if constexpr (requires { d.has_index_cbuf; }) {
            if (d.has_index_cbuf) {
                checked = true;
                const OptionalBound index_buffer = bind(d.index_cbuf_index, 1);
                invalid = !index_buffer || index_buffer->size < sizeof(uint32_t) ||
                          d.index_cbuf_offset > index_buffer->size - sizeof(uint32_t);
                if (!invalid) {
                    uniform_offset = index_buffer->Read(d.index_cbuf_offset) << d.index_shift;
                }
            }
        }
        uint32_t secondary{};
        if constexpr (requires { d.has_secondary; }) {
            if (d.has_secondary) {
                if (const OptionalBound buffer = bind(d.secondary_cbuf_index, 1)) {
                    secondary = buffer->Read(d.secondary_cbuf_offset);
                }
            }
        }
        uint32_t extra_or{};
        if constexpr (requires { d.extra_terms; }) {
            if (!d.extra_terms.empty()) [[unlikely]] {
                for (const Shader::TextureHandleTerm& term : d.extra_terms) {
                    if (term.shift_left >= 32) {
                        continue;
                    }
                    if (const OptionalBound buffer = bind(term.cbuf_index, 1)) {
                        extra_or |= (buffer->Read(term.cbuf_offset) << term.shift_left) & term.mask;
                    }
                }
            }
        }
        for (uint32_t index = 0; index < d.count; ++index) {
            const uint32_t offset = d.cbuf_offset + index * d.stride + uniform_offset;
            if (checked &&
                (invalid || primary->size < sizeof(uint32_t) || offset > primary->size - sizeof(uint32_t))) {
                emit(TexturePair(0u, via_header_index));
                continue;
            }
            emit(TexturePair(
                Tegra::Texture::ComposeTextureHandle(d, primary->Read(offset), secondary, extra_or),
                via_header_index));
        }
    };
    if constexpr (requires { desc.sources; }) {
        if (!desc.sources.empty()) {
            for (const Shader::TextureHandleSource& source : desc.sources) {
                emit_array(source);
            }
            return;
        }
    }
    emit_array(desc);
}

/// A pixel local read of the fragment stage, and which of the views of the draw it samples
struct AttachmentRead {
    size_t view{};
    Shader::PixelLocalRead kind{};
};

/// Picks the color attachment that each pixel local read of the fragment shader takes in place of
/// a sampled view, four bits per read, and nulls that view: sampling nothing, the read sees what
/// earlier draws wrote to the attachment.
/// - `attachments` are those the shader declares and that hold the bytes of their image
/// - `covers(size)` tells if the viewport maps the screen position varying to the texel of the
///   pixel being shaded, for a texture of that size
/// - `same_image(sampled, target, index)` is what the host asks on top for a view of that image
template <typename TextureCache, typename Covers, typename SameImage>
[[nodiscard]] uint32_t SelectAttachmentReads(TextureCache& texture_cache,
                                        std::span<const AttachmentRead> reads,
                                        std::span<ImageViewInOut> views, uint32_t attachments,
                                        bool lower_left_origin, Covers&& covers,
                                        SameImage&& same_image) {
    uint32_t selected{Shader::Backend::SPIRV::NO_ATTACHMENT_READS};
    for (size_t slot = 0; slot < reads.size(); ++slot) {
        const Shader::PixelLocalRead kind = reads[slot].kind;
        if (lower_left_origin && kind == Shader::PixelLocalRead::FragCoord) {
            // The reflected coordinate may read a different row than the current fragment
            continue;
        }
        ImageViewInOut& view = views[reads[slot].view];
        if (!view.id) {
            continue;
        }
        const typename TextureCache::ImageView& sampled = texture_cache.GetImageView(view.id);
        for (uint32_t index = 0; index < Tegra::Engines::Maxwell3D::Regs::NumRenderTargets; ++index) {
            const ImageViewId target_id = texture_cache.ColorBufferViewId(index);
            if (((attachments >> index) & 1) == 0 || !target_id) {
                continue;
            }
            const typename TextureCache::ImageView& target = texture_cache.GetImageView(target_id);
            if (sampled.image_id != target.image_id || sampled.range.base != target.range.base ||
                !same_image(sampled, target, index)) {
                continue;
            }
            // Should the view not match this slot, another aliased one cannot match it either
            if (sampled.type == ImageViewType::e2D && sampled.range.extent.levels == 1 &&
                sampled.range.extent.layers == 1 && sampled.format == target.format &&
                sampled.HasIdentitySwizzle() &&
                (kind != Shader::PixelLocalRead::ScreenPosition || covers(sampled.size))) {
                const uint32_t shift = static_cast<uint32_t>(slot) * 4;
                selected = (selected & ~(0xFU << shift)) | (index << shift);
                view.id = NULL_IMAGE_VIEW_ID;
            }
            break;
        }
    }
    return selected;
}

/// Which textures and images of a stage are rescaled, one bit each in the order the shader expects
class RescalingMasks {
public:
    using Words = std::array<uint32_t, Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS>;

    RescalingMasks() = default;
    explicit RescalingMasks(const Words& data) noexcept : words{data} {}

    void PushTexture(bool is_rescaled) noexcept {
        Push(0, Shader::Backend::SPIRV::NUM_TEXTURE_SCALING_WORDS, num_textures++, is_rescaled);
    }

    void PushImage(bool is_rescaled) noexcept {
        Push(Shader::Backend::SPIRV::NUM_TEXTURE_SCALING_WORDS,
             Shader::Backend::SPIRV::NUM_IMAGE_SCALING_WORDS, num_images++, is_rescaled);
    }

    [[nodiscard]] const Words& Data() const noexcept {
        return words;
    }

private:
    void Push(uint32_t first_word, uint32_t num_words, uint32_t index, bool is_rescaled) noexcept {
        if (index / 32 < num_words) {
            words[first_word + index / 32] |= static_cast<uint32_t>(is_rescaled) << (index % 32);
        }
    }

    Words words{};
    uint32_t num_textures{};
    uint32_t num_images{};
};

} // namespace VideoCommon::Bindings
