// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>

#include <boost/container/small_vector.hpp>

#include "core/hle/service/nvdrv/devices/nvdisp_disp0.h"
#include "core/hle/service/nvnflinger/buffer_item.h"
#include "core/hle/service/nvnflinger/buffer_item_consumer.h"
#include "core/hle/service/nvnflinger/graphic_buffer_table.h"
#include "core/hle/service/nvnflinger/hardware_composer.h"
#include "core/hle/service/nvnflinger/hwc_layer.h"
#include "core/hle/service/nvnflinger/ui/graphic_buffer.h"
#include "core/save_state/archive.h"

namespace Service::Nvnflinger {

namespace {

int32_t NormalizeSwapInterval(float* out_speed_scale, int32_t swap_interval) {
    if (swap_interval <= 0) {
        // As an extension, treat nonpositive swap interval as speed multiplier.
        if (out_speed_scale) {
            *out_speed_scale = 2.f * static_cast<float>(1 - swap_interval);
        }

        swap_interval = 1;
    }

    if (swap_interval >= 5) {
        // As an extension, treat high swap interval as precise speed control.
        if (out_speed_scale) {
            *out_speed_scale = static_cast<float>(swap_interval) / 100.f;
        }

        swap_interval = 1;
    }

    return swap_interval;
}

HwcLayer MakeHwcLayer(const Layer& layer, const android::BufferItem& item) {
    const android::GraphicBuffer& igbp_buffer = *item.graphic_buffer;
    return HwcLayer{
        .buffer_handle = igbp_buffer.BufferId(),
        .offset = igbp_buffer.Offset(),
        .format = igbp_buffer.ExternalFormat(),
        .width = igbp_buffer.Width(),
        .height = igbp_buffer.Height(),
        .stride = igbp_buffer.Stride(),
        .z_index = layer.z_index,
        .blending = layer.blending,
        .transform = static_cast<android::BufferTransformFlags>(item.transform),
        .crop_rect = item.crop,
        .acquire_fence = item.fence,
    };
}

} // namespace

HardwareComposer::HardwareComposer() = default;
HardwareComposer::~HardwareComposer() = default;

uint32_t HardwareComposer::ComposeLocked(float* out_speed_scale, Display& display,
                                    Nvidia::Devices::nvdisp_disp0& nvdisp,
                                    bool allow_framebuffer_update) {
    boost::container::small_vector<HwcLayer, 2> composition_stack;

    // Set default speed limit to 100%.
    *out_speed_scale = 1.0f;

    // Determine the number of vsync periods to wait before composing again.
    std::optional<int32_t> swap_interval{};
    bool has_pending_frame{};
    bool missing_presented_buffer{};

    // Acquire all necessary framebuffers.
    for (auto& layer : display.stack.layers) {
        const auto consumer_id = layer->consumer_id;
        const auto result =
            this->CacheFramebufferLocked(*layer, consumer_id, allow_framebuffer_update);

        if (result == CacheStatus::NoBufferAvailable) {
            const auto it = m_framebuffers.find(consumer_id);
            if (layer->visible && it != m_framebuffers.end() &&
                it->second.waiting_for_replacement) {
                missing_presented_buffer = true;
            }
            continue;
        }

        const auto& buffer = m_framebuffers[consumer_id];
        has_pending_frame |= buffer.needs_present;
        if (result == CacheStatus::BufferAcquired && !buffer.needs_present) {
            nvdisp.OnEarlyFrameAcquired();
        }
        const auto& item = buffer.item;
        if (allow_framebuffer_update && layer->visible) {
            composition_stack.emplace_back(MakeHwcLayer(*layer, item));
        }

        const int32_t item_swap_interval = NormalizeSwapInterval(out_speed_scale, item.swap_interval);
        if (swap_interval) {
            swap_interval = std::min(*swap_interval, item_swap_interval);
        } else {
            swap_interval = item_swap_interval;
        }
    }

    // A previously presented layer may temporarily have no buffer after releasing a single-slot
    // queue. Keep the last complete host frame until its replacement is available.
    if (allow_framebuffer_update && !missing_presented_buffer && has_pending_frame) {
        std::stable_sort(composition_stack.begin(), composition_stack.end(),
                         [&](auto& l, auto& r) { return l.z_index < r.z_index; });
        nvdisp.Composite(composition_stack, swap_interval.value_or(1), *out_speed_scale);
        for (const auto& layer : display.stack.layers) {
            if (const auto it = m_framebuffers.find(layer->consumer_id);
                it != m_framebuffers.end()) {
                it->second.needs_present = false;
            }
        }
    }

    const uint32_t frame_advance = missing_presented_buffer ? 1 : swap_interval.value_or(1);
    m_frame_number += frame_advance;
    return frame_advance;
}

bool HardwareComposer::NeedsFramebufferUpdate(Display& display) const {
    for (const auto& layer : display.stack.layers) {
        const auto it = m_framebuffers.find(layer->consumer_id);
        if (it != m_framebuffers.end() && it->second.needs_present) {
            return true;
        }
        const auto [has_pending_buffer, producer_waiting] =
            layer->buffer_item_consumer->GetBufferQueueHints();

        if (it == m_framebuffers.end() || !it->second.is_acquired) {
            if (has_pending_buffer) {
                return true;
            }
            continue;
        }

        if (it->second.release_frame_number > m_frame_number) {
            continue;
        }

        if (has_pending_buffer || producer_waiting) {
            return true;
        }
    }

    return false;
}

std::optional<ShownFrame> HardwareComposer::GetShownFrame(const Display& display) const {
    if (display.stack.layers.size() != 1 || !display.stack.layers.front()->visible) {
        return std::nullopt;
    }
    const boost::container::flat_map<ConsumerId, Framebuffer>::const_iterator it =
        m_framebuffers.find(display.stack.layers.front()->consumer_id);
    if (it == m_framebuffers.end() || it->second.needs_present) {
        return std::nullopt;
    }
    return ShownFrame{it->first, it->second.item.frame_number};
}

std::optional<android::BufferItem> HardwareComposer::PeekEarlyFrame(const Display& display,
                                                                    int32_t depth) const {
    const std::optional<ShownFrame> shown = this->GetShownFrame(display);
    if (!shown) {
        return std::nullopt;
    }
    // The next refresh has to be the one that acquires it
    const Framebuffer& framebuffer = m_framebuffers.at(shown->consumer_id);
    android::BufferItem item{};
    if (!framebuffer.is_acquired || framebuffer.release_frame_number > m_frame_number ||
        !display.stack.layers.front()->buffer_item_consumer->PeekBuffer(&item, depth) ||
        item.is_droppable) {
        return std::nullopt;
    }
    return item;
}

std::optional<android::BufferItem> HardwareComposer::NextEarlyFrame(const Display& display,
                                                                    int32_t depth) const {
    for (int32_t i = 1; i <= depth; i++) {
        std::optional<android::BufferItem> item = this->PeekEarlyFrame(display, i);
        if (!item) {
            break;
        }
        const Framebuffer& framebuffer =
            m_framebuffers.at(display.stack.layers.front()->consumer_id);
        if (item->frame_number > framebuffer.early_item.frame_number) {
            return item;
        }
    }
    return std::nullopt;
}

bool HardwareComposer::HasEarlyFrame(const Display& display, int32_t depth) const {
    return this->NextEarlyFrame(display, depth).has_value();
}

bool HardwareComposer::IsNextFrameShown(const Display& display) const {
    if (!m_has_early_frame) {
        return false;
    }
    const std::optional<android::BufferItem> item = this->PeekEarlyFrame(display, 1);
    return item &&
           item->frame_number <= m_framebuffers.at(display.stack.layers.front()->consumer_id)
                                     .early_item.frame_number;
}

void HardwareComposer::ShowEarlyLocked(Display& display, Nvidia::Devices::nvdisp_disp0& nvdisp,
                                       int32_t depth) {
    // Looked at once: the game can empty its queue at any time
    std::optional<android::BufferItem> item = this->NextEarlyFrame(display, depth);
    if (!item) {
        return;
    }
    float speed_scale = 1.0f;
    const int32_t swap_interval = NormalizeSwapInterval(&speed_scale, item->swap_interval);
    if (speed_scale != 1.0f) {
        return;
    }
    const Layer& layer = *display.stack.layers.front();
    const std::array stack{MakeHwcLayer(layer, *item)};
    nvdisp.Composite(stack, swap_interval, speed_scale, true);
    m_framebuffers.at(layer.consumer_id).early_item = std::move(*item);
    m_has_early_frame = true;
}

void HardwareComposer::RemoveLayerLocked(Display& display, ConsumerId consumer_id,
                                         Nvidia::Devices::nvdisp_disp0& nvdisp) {
    const auto layer = display.stack.FindLayer(consumer_id);
    if (!layer) {
        return;
    }

    const auto it = m_framebuffers.find(consumer_id);
    if (it == m_framebuffers.end()) {
        return;
    }

    if (it->second.is_acquired) {
        nvdisp.CancelPendingComposite();
        layer->buffer_item_consumer->ReleaseBuffer(it->second.item, android::Fence::NoFence());
    }

    m_framebuffers.erase(it);
    m_has_early_frame = std::any_of(m_framebuffers.begin(), m_framebuffers.end(),
                                    [](const auto& entry) { return entry.second.early_item.frame_number != 0; });
}

bool HardwareComposer::TryAcquireFramebufferLocked(Layer& layer, Framebuffer& framebuffer) {
    const auto status = layer.buffer_item_consumer->AcquireBuffer(&framebuffer.item, {}, false);
    if (status != android::Status::NoError) {
        return false;
    }

    const int32_t swap_interval = NormalizeSwapInterval(nullptr, framebuffer.item.swap_interval);
    framebuffer.release_frame_number = m_frame_number + swap_interval;
    framebuffer.is_acquired = true;
    framebuffer.waiting_for_replacement = false;
    framebuffer.needs_present = framebuffer.item.frame_number > framebuffer.early_item.frame_number;
    if (framebuffer.item.frame_number >= framebuffer.early_item.frame_number) {
        framebuffer.early_item = {};
        m_has_early_frame = std::any_of(m_framebuffers.begin(), m_framebuffers.end(),
                                        [](const auto& entry) { return entry.second.early_item.frame_number != 0; });
    }
    return true;
}

HardwareComposer::CacheStatus HardwareComposer::CacheFramebufferLocked(
    Layer& layer, ConsumerId consumer_id, bool allow_framebuffer_update) {
    const auto it = m_framebuffers.find(consumer_id);
    if (it != m_framebuffers.end()) {
        auto& framebuffer = it->second;

        if (framebuffer.is_acquired) {
            if (!allow_framebuffer_update || framebuffer.release_frame_number > m_frame_number) {
                return CacheStatus::CachedBufferReused;
            }

            const auto [pending_hint, waiting_hint] =
                layer.buffer_item_consumer->GetBufferQueueHints();
            if (!pending_hint && !waiting_hint) {
                return CacheStatus::CachedBufferReused;
            }

            bool has_pending_buffer{};
            const auto status = layer.buffer_item_consumer->ReleaseBufferIfNeeded(
                framebuffer.item, has_pending_buffer);
            if (status == android::Status::WouldBlock) {
                return CacheStatus::CachedBufferReused;
            }
            framebuffer.is_acquired = false;
            framebuffer.waiting_for_replacement = true;

            if (!has_pending_buffer) {
                return CacheStatus::NoBufferAvailable;
            }
        } else if (!allow_framebuffer_update) {
            return CacheStatus::NoBufferAvailable;
        }

        if (this->TryAcquireFramebufferLocked(layer, framebuffer)) {
            return CacheStatus::BufferAcquired;
        }

        return CacheStatus::NoBufferAvailable;
    }

    if (!allow_framebuffer_update) {
        return CacheStatus::NoBufferAvailable;
    }

    Framebuffer framebuffer{};
    if (this->TryAcquireFramebufferLocked(layer, framebuffer)) {
        m_framebuffers.emplace(consumer_id, std::move(framebuffer));
        return CacheStatus::BufferAcquired;
    }

    return CacheStatus::NoBufferAvailable;
}

void HardwareComposer::Serialize(SaveState::Archive& ar, android::GraphicBufferTable& buffers) {
    std::vector<ConsumerId> consumers;
    for (const auto& [consumer_id, framebuffer] : m_framebuffers) {
        consumers.push_back(consumer_id);
    }
    ar(m_frame_number, consumers);
    for (const ConsumerId consumer_id : consumers) {
        Framebuffer& framebuffer = m_framebuffers[consumer_id];
        framebuffer.item.Serialize(ar, buffers);
        ar(framebuffer.release_frame_number, framebuffer.is_acquired,
           framebuffer.waiting_for_replacement, framebuffer.needs_present);
        if (ar.IsLoading()) {
            // Show the image of the state again, although the game has shown it before.
            framebuffer.needs_present = framebuffer.is_acquired;
            framebuffer.early_item = {};
        }
    }
    if (ar.IsLoading()) {
        m_has_early_frame = false;
    }
}

} // namespace Service::Nvnflinger
