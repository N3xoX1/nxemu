// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <limits>
#include <optional>
#include <span>

#include "yuzu_video_core/buffer_cache/buffer_cache_base.h"
#include "yuzu_video_core/engines/fast_copy.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/recursive_mutex.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/types.h"

namespace VideoCommon {

/// Copies of the DMA engine done by the host GPU. Derived provides, reachable from here:
///  - CopyScope, made from the scheduler: what has to hold while a copy is recorded
///  - COPIES_IMAGES: whether an image can be copied to another one
///  - AcceptsImageRows and AcceptsImageCopy: host limits on a download, before and after the
///    buffer is known
///  - MarkCopied: note that a GPU copy uses the buffer
template <class Derived, class BufferCache, class TextureCache, class Scheduler>
class AccelerateDMACore : public VideoCore::AccelerateDMAInterface {
public:
    explicit AccelerateDMACore(BufferCache& buffer_cache_, TextureCache& texture_cache_,
                               Scheduler& scheduler_)
        : buffer_cache{buffer_cache_}, texture_cache{texture_cache_}, scheduler{scheduler_} {}

    bool BufferCopy(const IR::BufferCopyCommand& command) final {
        const auto& [src_address, dest_address, amount] = command;
        Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
        if (!buffer_cache.AcceptsDMACopy(src_address, dest_address, amount)) {
            // MaxwellDMA copies it through tracked writes, which notify the texture cache
            return false;
        }
        [[maybe_unused]] const typename Derived::CopyScope scope{scheduler};
        // Before the copy writes guest memory: images it covers in part publish their other bytes
        texture_cache.NotifyUnsafeWrite(dest_address, amount, NULL_IMAGE_ID, true);
        return buffer_cache.DMACopy(src_address, dest_address, amount);
    }

    bool BufferClear(const IR::BufferClearCommand& command) final {
        const auto& [src_address, amount, value] = command;
        Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
        if (!buffer_cache.AcceptsDMAClear(src_address, amount)) {
            // MaxwellDMA writes through tracked guest memory, which notifies the texture cache
            return false;
        }
        [[maybe_unused]] const typename Derived::CopyScope scope{scheduler};
        // An accelerated clear bypasses the normal tracked guest write.
        texture_cache.NotifyUnsafeWrite(src_address, amount * sizeof(uint32_t), NULL_IMAGE_ID, true);
        return buffer_cache.DMAClear(src_address, amount, value);
    }

    bool ImageToBuffer(const IR::ImageCopy& copy_info, const IR::ImageOperand& image_operand,
                       const IR::BufferOperand& buffer_operand) final {
        return DmaBufferImageCopy<false>(copy_info, buffer_operand, image_operand);
    }

    bool BufferToImage(const IR::ImageCopy& copy_info, const IR::BufferOperand& buffer_operand,
                       const IR::ImageOperand& image_operand) final {
        return DmaBufferImageCopy<true>(copy_info, buffer_operand, image_operand);
    }

    bool ImageToImage(Tegra::MemoryManager& gpu_memory, const IR::ImageCopy& copy_info,
                      const IR::ImageOperand& src, const IR::ImageOperand& dst) final {
        if constexpr (!Derived::COPIES_IMAGES) {
            return false;
        } else {
            const size_t size = Tegra::Engines::DmaImageCopySize(copy_info, src, dst);
            if (size == 0) {
                return false;
            }
            Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
            const std::optional<DAddr> cpu_src = gpu_memory.GpuToCpuAddress(src.address);
            const std::optional<DAddr> cpu_dst = gpu_memory.GpuToCpuAddress(dst.address);
            if (!cpu_src || !cpu_dst || gpu_memory.MaxContinuousRange(src.address, size) != size ||
                gpu_memory.MaxContinuousRange(dst.address, size) != size ||
                buffer_cache.IsRegionRegistered(*cpu_src, size) ||
                buffer_cache.IsRegionRegistered(*cpu_dst, size)) {
                return false;
            }
            return texture_cache.DmaImageToImage(copy_info, src, dst);
        }
    }

private:
    /// Refusing is not free: the fallback of the engine goes through guest memory, where a render
    /// target the GPU never wrote back reads as nothing.
    template <bool IS_IMAGE_UPLOAD>
    bool DmaBufferImageCopy(const IR::ImageCopy& copy_info, const IR::BufferOperand& buffer_operand,
                            const IR::ImageOperand& image_operand) {
        [[maybe_unused]] const typename Derived::CopyScope scope{scheduler};
        Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
        const ImageId image_id =
            texture_cache.DmaImageId(copy_info, image_operand, IS_IMAGE_UPLOAD);
        if (image_id == NULL_IMAGE_ID) {
            return false;
        }
        const uint64_t full_buffer_size = static_cast<uint64_t>(buffer_operand.pitch) * buffer_operand.height;
        if (full_buffer_size == 0 || full_buffer_size > (std::numeric_limits<uint32_t>::max)()) {
            return false;
        }
        const uint32_t buffer_size = static_cast<uint32_t>(full_buffer_size);
        const uint32_t required_alignment =
            IS_IMAGE_UPLOAD
                ? 1U
                : VideoCore::Surface::BytesPerBlock(texture_cache.ImageFormat(image_id));
        if (!buffer_cache.CanObtainContinuousBuffer(buffer_operand.address, buffer_size,
                                                    required_alignment)) {
            return false;
        }
        if constexpr (!IS_IMAGE_UPLOAD) {
            if (!Derived::AcceptsImageRows(texture_cache.GetImage(image_id), copy_info,
                                           buffer_operand, image_operand)) {
                return false;
            }
            // Before ObtainBuffer reads guest memory into the buffer: the copy writes rows with
            // padding between them, and the buffer writes all of it back.
            texture_cache.NotifyUnsafeWrite(buffer_operand.address, buffer_size, image_id, false);
        }
        constexpr ObtainBufferOperation post_op = IS_IMAGE_UPLOAD
                                                      ? ObtainBufferOperation::DoNothing
                                                      : ObtainBufferOperation::MarkAsWritten;
        const auto [buffer, offset] =
            buffer_cache.ObtainBuffer(buffer_operand.address, buffer_size,
                                      ObtainBufferSynchronize::FullSynchronize, post_op);
        // The image copy runs in order: later uploads to these bytes must not move ahead of it.
        buffer->MarkUsage(offset, buffer_size);
        Derived::MarkCopied(*buffer);

        const auto [image, copy] = texture_cache.DmaBufferImageCopy(
            copy_info, buffer_operand, image_operand, image_id, IS_IMAGE_UPLOAD);
        const std::span copy_span{&copy, 1};

        if constexpr (IS_IMAGE_UPLOAD) {
            texture_cache.PrepareImage(image_id, true, false);
            image->UploadMemory(buffer->Handle(), offset, copy_span);
        } else {
            // A buffer other than the checked one can hold the range: the copy needs a texel
            // aligned offset
            if (offset % VideoCore::Surface::BytesPerBlock(image->info.format) != 0 ||
                !Derived::AcceptsImageCopy(*image, copy, full_buffer_size)) {
                return false;
            }
            texture_cache.DownloadImageIntoBuffer(image, buffer->Handle(), offset, copy_span);
        }
        // Running out of memory above submits: the copy is then in a later tick than the mark,
        // and Metal forgets the marks of an earlier tick.
        buffer->MarkUsage(offset, buffer_size);
        if (buffer_cache.DependenciesEnabled()) [[unlikely]] {
            texture_cache.RecordImageTransferAccesses(
                scheduler.CurrentTick(), image_id, *image, copy.image_subresource,
                buffer_operand.address, buffer_size, IS_IMAGE_UPLOAD);
        }
        return true;
    }

    BufferCache& buffer_cache;
    TextureCache& texture_cache;
    Scheduler& scheduler;
};

} // namespace VideoCommon
