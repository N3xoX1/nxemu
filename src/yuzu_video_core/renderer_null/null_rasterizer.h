// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/rasterizer_interface.h"

namespace Core {
class System;
}

namespace Null {

class RasterizerNull;

class AccelerateDMA : public VideoCore::AccelerateDMAInterface {
public:
    explicit AccelerateDMA();
    bool BufferCopy(const VideoCommon::IR::BufferCopyCommand&) override;
    bool BufferClear(const VideoCommon::IR::BufferClearCommand&) override;
    bool ImageToBuffer(const VideoCommon::IR::ImageCopy& copy_info,
                       const VideoCommon::IR::ImageOperand& src,
                       const VideoCommon::IR::BufferOperand& dst) override {
        return false;
    }
    bool BufferToImage(const VideoCommon::IR::ImageCopy& copy_info,
                       const VideoCommon::IR::BufferOperand& src,
                       const VideoCommon::IR::ImageOperand& dst) override {
        return false;
    }
};

class RasterizerNull final : public VideoCore::RasterizerInterface,
                             protected VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo> {
public:
    explicit RasterizerNull(Tegra::GPU& gpu);
    ~RasterizerNull() override;

    void Draw(bool is_indexed, uint32_t instance_count) override;
    void DrawTexture(const VideoCommon::IR::DrawTextureCommand&) override;
    void Clear(const VideoCommon::IR::ClearCommand&) override;
    void DispatchCompute(const VideoCommon::IR::ComputeCommand&) override;
    void ResetCounter(VideoCommon::QueryType type) override;
    void Query(const VideoCommon::IR::QueryCommand&) override;
    void BindGraphicsUniformBuffer(size_t stage, uint32_t index, GPUVAddr gpu_addr, uint32_t size) override;
    void DisableGraphicsUniformBuffer(size_t stage, uint32_t index) override;
    void FlushAll() override;
    void FlushRegion(DAddr addr, uint64_t size,
                     VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    bool MustFlushRegion(DAddr addr, uint64_t size,
                         VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    void InvalidateRegion(DAddr addr, uint64_t size,
                          VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    void OnCacheInvalidation(DAddr addr, uint64_t size) override;
    bool OnCPUWrite(DAddr addr, uint64_t size) override;
    RasterizerDownloadArea GetFlushArea(DAddr addr, uint64_t size) override;
    void InvalidateGPUCache() override;
    void UnmapMemory(DAddr addr, uint64_t size) override;
    void ModifyGPUMemory(size_t as_id, GPUVAddr addr, uint64_t size, bool preserve_contents = false) override;
    void SignalFence(std::function<void()>&& func) override;
    void SignalMemoryOperationFence(std::function<void()>&& func) override;
    void WaitForFence() override;
    void SyncOperation(std::function<void()>&& func) override;
    void SignalSyncPoint(uint32_t value) override;
    void SignalSyncPointPassedAtDecode(uint32_t value) override;
    void SignalReference() override;
    void ReleaseFences(bool force) override;
    void WaitForIdle() override;
    void FragmentBarrier() override;
    void TiledCacheBarrier() override;
    void FlushCommands() override;
    void TickFrame() override;
    bool AccelerateSurfaceCopy(const VideoCommon::IR::BlitSurface& src,
                               const VideoCommon::IR::BlitSurface& dst,
                               const VideoCommon::IR::BlitConfig& copy_config) override;
    VideoCore::AccelerateDMAInterface& AccessAccelerateDMA() override;
    void AccelerateInlineToMemory(GPUVAddr address, size_t copy_size,
                                  std::span<const uint8_t> memory) override;
    void LoadDiskResources(uint64_t title_id, std::stop_token stop_loading,
                           const VideoCore::DiskResourceLoadCallback& callback, std::string_view content_identity = {}, std::string_view game_path = {}, std::string_view game_context = {}, VideoCore::ShaderImportRequest* import = nullptr) override;
    void InitializeChannel(Tegra::Control::ChannelState& channel) override;
    void BindChannel(Tegra::Control::ChannelState& channel) override;
    void ReleaseChannel(int32_t channel_id) override;

private:
    Tegra::GPU& m_gpu;
    AccelerateDMA m_accelerate_dma;
};

} // namespace Null
