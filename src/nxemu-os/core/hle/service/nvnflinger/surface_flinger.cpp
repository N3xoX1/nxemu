// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>

#include "core/core.h"
#include "core/frame_lead.h"
#include "core/hle/service/nvdrv/devices/nvdisp_disp0.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/nvnflinger/display.h"
#include "core/hle/service/nvnflinger/hos_binder_driver_server.h"
#include "core/hle/service/nvnflinger/surface_flinger.h"
#include "core/hle/service/sm/sm.h"
#include "common/asserts.h"
#include <nxemu-module-spec/video.h>

#include "core/hle/service/nvnflinger/buffer_queue_consumer.h"
#include "core/hle/service/nvnflinger/buffer_queue_core.h"
#include "core/hle/service/nvnflinger/buffer_queue_producer.h"
#include "core/hle/service/nvnflinger/graphic_buffer_table.h"
#include "core/save_state/archive.h"

namespace Service::Nvnflinger {

namespace {

int64_t HostTimeNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// Tells when each frame is ready to be shown: queued, and reached by the GPU thread
void TrackFrame(Core::System& system, int32_t consumer_id, const android::BufferItem& item) {
    Core::FrameLead& frame_lead = system.FrameLead();
    if (!frame_lead.IsActive()) {
        return;
    }
    std::array<Nvidia::NvFence, 4> fences;
    uint32_t num_fences = 0;
    for (std::size_t i = 0; i < std::min<std::size_t>(item.fence.num_fences, fences.size()); i++) {
        const Nvidia::NvFence& fence = item.fence.fences[i];
        if (fence.id >= 0 && static_cast<uint32_t>(fence.id) < Nvidia::MaxSyncPoints) {
            fences[num_fences++] = fence;
        }
    }
    frame_lead.OnFrameQueued();
    if (num_fences == 0) {
        frame_lead.OnFrameReady(HostTimeNs(), consumer_id, item.frame_number);
        return;
    }
    const uint32_t ticket = frame_lead.ExpectFences(consumer_id, item.frame_number, num_fences);
    const HostActionCallback on_reached = [](uint32_t ticket, void* lead) {
        static_cast<Core::FrameLead*>(lead)->OnFenceReached(HostTimeNs(), ticket);
    };
    for (uint32_t i = 0; i < num_fences; i++) {
        system.GetVideo().SyncpointRegisterGuestAction(fences[i].id, fences[i].value, on_reached,
                                                       ticket, &frame_lead);
    }
}

} // namespace

SurfaceFlinger::SurfaceFlinger(Core::System& system, HosBinderDriverServer& server)
    : m_system(system), m_server(server), m_context(m_system, "SurfaceFlinger") {
    nvdrv = m_system.ServiceManager().GetService<Nvidia::NVDRV>("nvdrv:s", true)->GetModule();
    disp_fd = nvdrv->Open("/dev/nvdisp_disp0", {});
    m_nvdisp = nvdrv->GetDevice<Nvidia::Devices::nvdisp_disp0>(disp_fd);
    ASSERT(m_nvdisp);
}

SurfaceFlinger::~SurfaceFlinger() {
    // Release remaining acquired buffers before closing nvdisp.
    while (!m_displays.empty()) {
        RemoveDisplay(m_displays.back().id);
    }
    nvdrv->Close(disp_fd);
}

void SurfaceFlinger::AddDisplay(uint64_t display_id) {
    m_displays.emplace_back(display_id);
}

void SurfaceFlinger::RemoveDisplay(uint64_t display_id) {
    if (const auto display = this->FindDisplay(display_id)) {
        auto& nvdisp = *m_nvdisp;
        for (const auto& layer : display->stack.layers) {
            m_composer.RemoveLayerLocked(*display, layer->consumer_id, nvdisp);
        }
    }
    std::erase_if(m_displays, [&](auto& display) { return display.id == display_id; });
}

void SurfaceFlinger::WaitForComposite() {
    m_nvdisp->WaitForComposite();
}

bool SurfaceFlinger::NeedsFramebufferUpdate(uint64_t display_id) {
    const auto display = this->FindDisplay(display_id);
    return display && m_composer.NeedsFramebufferUpdate(*display);
}

bool SurfaceFlinger::DisplayHasLayers(uint64_t display_id) {
    const auto display = this->FindDisplay(display_id);
    return display && display->stack.HasLayers();
}

bool SurfaceFlinger::ComposeDisplay(int32_t* out_swap_interval, float* out_compose_speed_scale,
                                    uint64_t display_id, bool allow_framebuffer_update) {
    auto* const display = this->FindDisplay(display_id);
    if (!display || !display->stack.HasLayers()) {
        return false;
    }

    *out_swap_interval = m_composer.ComposeLocked(out_compose_speed_scale, *display, *m_nvdisp,
                                                 allow_framebuffer_update);
    return true;
}

std::optional<ShownFrame> SurfaceFlinger::GetShownFrame(uint64_t display_id) {
    Display* const display = this->FindDisplay(display_id);
    return display ? m_composer.GetShownFrame(*display) : std::nullopt;
}

bool SurfaceFlinger::HasEarlyFrame(uint64_t display_id, int32_t depth) {
    Display* const display = this->FindDisplay(display_id);
    return display && m_composer.HasEarlyFrame(*display, depth);
}

bool SurfaceFlinger::IsNextFrameShown(uint64_t display_id) {
    Display* const display = this->FindDisplay(display_id);
    return display && m_composer.IsNextFrameShown(*display);
}

void SurfaceFlinger::ShowEarly(uint64_t display_id, int32_t depth) {
    if (Display* const display = this->FindDisplay(display_id)) {
        m_composer.ShowEarlyLocked(*display, *m_nvdisp, depth);
    }
}

void SurfaceFlinger::CreateLayer(int32_t consumer_binder_id) {
    auto binder = std::static_pointer_cast<android::BufferQueueConsumer>(
        m_server.TryGetBinder(consumer_binder_id));
    if (!binder) {
        return;
    }

    std::shared_ptr<android::BufferItemConsumer> buffer_item_consumer = std::make_shared<android::BufferItemConsumer>(
        std::move(binder), [&system = m_system, consumer_binder_id](const android::BufferItem& item) {
            TrackFrame(system, consumer_binder_id, item);
        });
    buffer_item_consumer->Connect(false);

    m_layers.layers.emplace_back(
        std::make_shared<Layer>(std::move(buffer_item_consumer), consumer_binder_id));
}

void SurfaceFlinger::DestroyLayer(int32_t consumer_binder_id) {
    for (const auto& display : m_displays) {
        this->RemoveLayerFromDisplayStack(display.id, consumer_binder_id);
    }
    std::erase_if(m_layers.layers,
                  [&](auto& layer) { return layer->consumer_id == consumer_binder_id; });
}

void SurfaceFlinger::AddLayerToDisplayStack(uint64_t display_id, int32_t consumer_binder_id) {
    auto* const display = this->FindDisplay(display_id);
    auto layer = this->FindLayer(consumer_binder_id);

    if (!display || !layer) {
        return;
    }

    display->stack.layers.emplace_back(std::move(layer));
}

void SurfaceFlinger::RemoveLayerFromDisplayStack(uint64_t display_id, int32_t consumer_binder_id) {
    auto* const display = this->FindDisplay(display_id);
    if (!display) {
        return;
    }

    m_composer.RemoveLayerLocked(*display, consumer_binder_id,
                                 *m_nvdisp);
    std::erase_if(display->stack.layers,
                  [&](auto& layer) { return layer->consumer_id == consumer_binder_id; });
}

void SurfaceFlinger::SetLayerVisibility(int32_t consumer_binder_id, bool visible) {
    if (const auto layer = this->FindLayer(consumer_binder_id); layer != nullptr) {
        layer->visible = visible;
        return;
    }
}

void SurfaceFlinger::SetLayerBlending(int32_t consumer_binder_id, LayerBlending blending) {
    if (const auto layer = this->FindLayer(consumer_binder_id); layer != nullptr) {
        layer->blending = blending;
        return;
    }
}

Display* SurfaceFlinger::FindDisplay(uint64_t display_id) {
    for (auto& display : m_displays) {
        if (display.id == display_id) {
            return &display;
        }
    }

    return nullptr;
}

std::shared_ptr<Layer> SurfaceFlinger::FindLayer(int32_t consumer_binder_id) {
    for (auto& layer : m_layers.layers) {
        if (layer->consumer_id == consumer_binder_id) {
            return layer;
        }
    }

    return nullptr;
}

void SurfaceFlinger::CreateBufferQueue(int32_t* out_consumer_binder_id, int32_t* out_producer_binder_id) {
    auto& nvmap = nvdrv->GetContainer().GetNvMapFile();
    auto core = std::make_shared<android::BufferQueueCore>();
    auto producer = std::make_shared<android::BufferQueueProducer>(m_context, core, nvmap);
    auto consumer = std::make_shared<android::BufferQueueConsumer>(core);

    *out_consumer_binder_id = m_server.RegisterBinder(std::move(consumer));
    *out_producer_binder_id = m_server.RegisterBinder(std::move(producer));
}

void SurfaceFlinger::DestroyBufferQueue(int32_t consumer_binder_id, int32_t producer_binder_id) {
    m_server.UnregisterBinder(producer_binder_id);
    m_server.UnregisterBinder(consumer_binder_id);
}

void SurfaceFlinger::SerializeLayer(SaveState::Archive& ar, android::GraphicBufferTable& buffers,
                                    const BufferQueueIds& ids) {
    // The game can have released its end already.
    std::shared_ptr<android::BufferQueueProducer> producer = std::static_pointer_cast<android::BufferQueueProducer>(
        m_server.TryGetBinder(ids.producer));
    bool has_producer = producer != nullptr;
    ar(has_producer);
    if (ar.IsLoading()) {
        std::shared_ptr<android::BufferQueueCore> core = std::make_shared<android::BufferQueueCore>();
        m_server.RestoreBinder(ids.consumer, std::make_shared<android::BufferQueueConsumer>(core));
        if (has_producer) {
            producer = std::make_shared<android::BufferQueueProducer>(
                m_context, std::move(core), nvdrv->GetContainer().GetNvMapFile());
            m_server.RestoreBinder(ids.producer, producer);
        }
        this->CreateLayer(ids.consumer);
    }

    const std::shared_ptr<Layer> layer = this->FindLayer(ids.consumer);
    layer->buffer_item_consumer->Serialize(ar, buffers);
    if (has_producer) {
        producer->Serialize(ar);
    }
    ar(layer->blending, layer->z_index, layer->visible);
}

void SurfaceFlinger::Serialize(SaveState::Archive& ar, std::span<const BufferQueueIds> queues) {
    // The buffers of the queues and the display device are in the state of the devices.
    ar.Shared(*nvdrv);
    ar(disp_fd);
    if (ar.IsLoading()) {
        m_nvdisp = nvdrv->GetDevice<Nvidia::Devices::nvdisp_disp0>(disp_fd);
        if (!m_nvdisp) {
            throw Common::StateError("The state is damaged: the display device is missing");
        }
    }

    android::GraphicBufferTable buffers{ar, nvdrv->GetContainer().GetNvMapFile()};
    for (const BufferQueueIds& ids : queues) {
        SerializeLayer(ar, buffers, ids);
    }
    m_composer.Serialize(ar, buffers);
    ar(m_server);

    for (Display& display : m_displays) {
        std::vector<int32_t> stack;
        for (const std::shared_ptr<Layer>& layer : display.stack.layers) {
            stack.push_back(layer->consumer_id);
        }
        ar(stack);
        if (ar.IsLoading()) {
            for (const int32_t consumer_id : stack) {
                this->AddLayerToDisplayStack(display.id, consumer_id);
            }
        }
    }
}

} // namespace Service::Nvnflinger
