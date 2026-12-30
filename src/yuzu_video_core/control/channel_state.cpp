// SPDX-FileCopyrightText: 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu_video_core/capture/gpu_capture.h"
#include "common/asserts.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dma_pusher.h"
#include "yuzu_video_core/engines/fermi_2d.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/kepler_memory.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/maxwell_dma.h"
#include "yuzu_video_core/engines/puller.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/memory_manager.h"

namespace Tegra::Control {

ChannelState::ChannelState(int32_t bind_id_) : bind_id{bind_id_}, initialized{} {}

void ChannelState::Init(GPU& gpu, uint64_t program_id_, bool signal_fences_at_decode) {
    ASSERT(memory_manager);
    program_id = program_id_;
    dma_pusher = std::make_unique<Tegra::DmaPusher>(gpu, *memory_manager, *this);
    maxwell_3d = std::make_unique<Engines::Maxwell3D>(*memory_manager);
    maxwell_3d->SetBackQueue(&gpu.BackQueue());
    if (signal_fences_at_decode)
    {
        dma_pusher->SignalFencesAtDecode();
        maxwell_3d->SignalFencesAtDecode(gpu.Host1x().GetSyncpointManager());
    }
    fermi_2d = std::make_unique<Engines::Fermi2D>(*memory_manager);
    kepler_compute = std::make_unique<Engines::KeplerCompute>(*memory_manager);
    maxwell_dma = std::make_unique<Engines::MaxwellDMA>(*memory_manager);
    kepler_memory = std::make_unique<Engines::KeplerMemory>(*memory_manager);
    initialized = true;
}

VideoCommon::IR::GraphicsState& ChannelState::Graphics() const {
    return maxwell_3d->graphics;
}

void ChannelState::BindRasterizer(VideoCore::RasterizerInterface* rasterizer) {
    dma_pusher->BindRasterizer(rasterizer);
    memory_manager->BindRasterizer(rasterizer);
    maxwell_3d->BindRasterizer(rasterizer);
    fermi_2d->BindRasterizer(rasterizer);
    kepler_memory->BindRasterizer(rasterizer);
    kepler_compute->BindRasterizer(rasterizer);
    maxwell_dma->BindRasterizer(rasterizer);
}

} // namespace Tegra::Control

IChannelStatePtr::IChannelStatePtr(Tegra::GPU & gpu, Tegra::MemoryManagerRegistry & registry) :
    m_gpu(gpu),
    m_registry(registry)
{
}

IChannelStatePtr::IChannelStatePtr(Tegra::GPU & gpu, Tegra::MemoryManagerRegistry & registry, std::shared_ptr<Tegra::Control::ChannelState> && channelState) :
    m_gpu(gpu),
    m_registry(registry),
    m_channelState(channelState)
{
}

IChannelStatePtr::~IChannelStatePtr()
{
}

bool IChannelStatePtr::Initialized() const
{
    return m_channelState->initialized;
}

int32_t IChannelStatePtr::BindId() const
{
    return m_channelState->bind_id;
}

void IChannelStatePtr::Init(uint64_t programId)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    if (capture)
    {
        const int32_t bind_id = m_channelState->bind_id;
        capture->Write(VideoCapture::Rec::ChannelInit, bind_id, programId);
    }
    m_gpu.InitChannel(*m_channelState, programId);
}

void IChannelStatePtr::SetMemoryManager(uint32_t id)
{
    const VideoCapture::Recorder::Session capture = VideoCapture::Recorder::Acquire();
    if (capture)
    {
        const int32_t bind_id = m_channelState->bind_id;
        capture->Write(VideoCapture::Rec::ChannelSetMemoryManager, bind_id, id);
    }
    m_channelState->memory_manager = m_registry.GetMemoryManager(id);
}

void IChannelStatePtr::Release()
{
    delete this;
}
