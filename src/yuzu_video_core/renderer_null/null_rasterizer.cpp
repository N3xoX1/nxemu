// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/alignment.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/renderer_null/null_rasterizer.h"

namespace Null {

AccelerateDMA::AccelerateDMA() = default;

bool AccelerateDMA::BufferCopy(const VideoCommon::IR::BufferCopyCommand& command) {
    const auto& [start_address, end_address, amount] = command;
    return true;
}
bool AccelerateDMA::BufferClear(const VideoCommon::IR::BufferClearCommand& command) {
    const auto& [src_address, amount, value] = command;
    return true;
}

RasterizerNull::RasterizerNull(Tegra::GPU& gpu) : m_gpu{gpu} {}
RasterizerNull::~RasterizerNull() = default;

void RasterizerNull::Draw(bool is_indexed, uint32_t instance_count) {}
void RasterizerNull::DrawTexture(const VideoCommon::IR::DrawTextureCommand&) {}
void RasterizerNull::Clear(const VideoCommon::IR::ClearCommand&) {}
void RasterizerNull::DispatchCompute(const VideoCommon::IR::ComputeCommand&) {}
void RasterizerNull::ResetCounter(VideoCommon::QueryType type) {}
void RasterizerNull::Query(const VideoCommon::IR::QueryCommand& command) {
    const auto& [gpu_addr, type, flags, payload, subreport] = command;
    if (!gpu_memory) {
        return;
    }
    if (True(flags & VideoCommon::QueryPropertiesFlags::HasTimeout)) {
        uint64_t ticks = m_gpu.GetTicks();
        gpu_memory->Write<uint64_t>(gpu_addr + 8, ticks);
        gpu_memory->Write<uint64_t>(gpu_addr, static_cast<uint64_t>(payload));
    } else {
        gpu_memory->Write<uint32_t>(gpu_addr, payload);
    }
}
void RasterizerNull::BindGraphicsUniformBuffer(size_t stage, uint32_t index, GPUVAddr gpu_addr,
                                               uint32_t size) {}
void RasterizerNull::DisableGraphicsUniformBuffer(size_t stage, uint32_t index) {}
void RasterizerNull::FlushAll() {}
void RasterizerNull::FlushRegion(DAddr addr, uint64_t size, VideoCommon::CacheType) {}
bool RasterizerNull::MustFlushRegion(DAddr addr, uint64_t size, VideoCommon::CacheType) {
    return false;
}
void RasterizerNull::InvalidateRegion(DAddr addr, uint64_t size, VideoCommon::CacheType) {}
bool RasterizerNull::OnCPUWrite(DAddr addr, uint64_t size) {
    return false;
}
void RasterizerNull::OnCacheInvalidation(DAddr addr, uint64_t size) {}
RasterizerDownloadArea RasterizerNull::GetFlushArea(DAddr addr, uint64_t size) {
    RasterizerDownloadArea new_area{
        .startAddress = Common::AlignDown(addr, Core::DEVICE_PAGESIZE),
        .endAddress = Common::AlignUp(addr + size, Core::DEVICE_PAGESIZE),
        .preemtive = true,
    };
    return new_area;
}
void RasterizerNull::InvalidateGPUCache() {}
void RasterizerNull::UnmapMemory(DAddr addr, uint64_t size) {}
void RasterizerNull::ModifyGPUMemory(size_t as_id, GPUVAddr addr, uint64_t size, bool preserve_contents) {}
void RasterizerNull::SignalFence(std::function<void()>&& func) {
    func();
}
void RasterizerNull::SignalMemoryOperationFence(std::function<void()>&& func) {
    func();
}
void RasterizerNull::WaitForFence() {}
void RasterizerNull::SyncOperation(std::function<void()>&& func) {
    func();
}
void RasterizerNull::SignalSyncPoint(uint32_t value) {
    Tegra::Host1x::SyncpointManager& syncpoint_manager = m_gpu.Host1x().GetSyncpointManager();
    syncpoint_manager.IncrementGuest(value);
    syncpoint_manager.IncrementHost(value);
}
void RasterizerNull::SignalSyncPointPassedAtDecode(uint32_t value) {
    Tegra::Host1x::SyncpointManager& syncpoint_manager = m_gpu.Host1x().GetSyncpointManager();
    syncpoint_manager.IncrementGuest(value);
    syncpoint_manager.IncrementCompleted(value);
}
void RasterizerNull::SignalReference() {}
void RasterizerNull::ReleaseFences(bool) {}
void RasterizerNull::WaitForIdle() {}
void RasterizerNull::FragmentBarrier() {}
void RasterizerNull::TiledCacheBarrier() {}
void RasterizerNull::FlushCommands() {}
void RasterizerNull::TickFrame() {}
VideoCore::AccelerateDMAInterface& RasterizerNull::AccessAccelerateDMA() {
    return m_accelerate_dma;
}
bool RasterizerNull::AccelerateSurfaceCopy(const VideoCommon::IR::BlitSurface& src,
                                           const VideoCommon::IR::BlitSurface& dst,
                                           const VideoCommon::IR::BlitConfig& copy_config) {
    return true;
}
void RasterizerNull::AccelerateInlineToMemory(GPUVAddr address, size_t copy_size,
                                              std::span<const uint8_t> memory) {}
void RasterizerNull::LoadDiskResources(uint64_t title_id, std::stop_token stop_loading,
                                       const VideoCore::DiskResourceLoadCallback& callback, [[maybe_unused]] std::string_view content_identity, [[maybe_unused]] std::string_view game_path, [[maybe_unused]] std::string_view game_context, [[maybe_unused]] VideoCore::ShaderImportRequest* import) {}
void RasterizerNull::InitializeChannel(Tegra::Control::ChannelState& channel) {
    CreateChannel(channel);
}
void RasterizerNull::BindChannel(Tegra::Control::ChannelState& channel) {
    BindToChannel(channel.bind_id);
}
void RasterizerNull::ReleaseChannel(int32_t channel_id) {
    EraseChannel(channel_id);
}

} // namespace Null
