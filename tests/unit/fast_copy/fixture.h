// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/virtual_buffer.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/engines/fast_copy.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include <cstdint>
#include <cstring>
#include <vector>

struct TestDMA : Tegra::Engines::AccelerateDMAInterface {
    uint64_t image_attempts{};
    bool ImageToImage(Tegra::MemoryManager&, const Tegra::DMA::ImageCopy&,
                      const Tegra::DMA::ImageOperand&, const Tegra::DMA::ImageOperand&) override {
        ++image_attempts;
        return false;
    }
    bool BufferCopy(const VideoCommon::IR::BufferCopyCommand&) override {
        return false;
    }
    bool BufferClear(const VideoCommon::IR::BufferClearCommand&) override {
        return false;
    }
    bool ImageToBuffer(const Tegra::DMA::ImageCopy&, const Tegra::DMA::ImageOperand&,
                       const Tegra::DMA::BufferOperand&) override {
        return false;
    }
    bool BufferToImage(const Tegra::DMA::ImageCopy&, const Tegra::DMA::BufferOperand&,
                       const Tegra::DMA::ImageOperand&) override {
        return false;
    }
};

// Deliberately models cache notifications only; this fixture is not a GPU renderer.
struct TestRasterizer : VideoCore::RasterizerInterface {
    TestDMA dma;
    bool dirty{};
    uint64_t flushes{}, invalidations{}, dirty_checks{};
    void FlushRegion(DAddr, uint64_t, VideoCommon::CacheType) override {
        ++flushes;
    }
    bool MustFlushRegion(DAddr, uint64_t, VideoCommon::CacheType) override {
        ++dirty_checks;
        return dirty;
    }
    void InvalidateRegion(DAddr, uint64_t, VideoCommon::CacheType) override {
        ++invalidations;
    }
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override {
        return dma;
    }
    void Draw(bool is_indexed, uint32_t instance_count) override {}
    void DrawTexture(const VideoCommon::IR::DrawTextureCommand&) override {}
    void Clear(const VideoCommon::IR::ClearCommand&) override {}
    void DispatchCompute(const VideoCommon::IR::ComputeCommand&) override {}
    void ResetCounter(VideoCommon::QueryType type) override {}
    void Query(const VideoCommon::IR::QueryCommand&) override {}
    void BindGraphicsUniformBuffer(size_t stage, uint32_t index, GPUVAddr gpu_addr, uint32_t size) override {}
    void DisableGraphicsUniformBuffer(size_t stage, uint32_t index) override {}
    void SignalFence(std::function<void()>&& func) override {}
    void WaitForFence() override {}
    void SyncOperation(std::function<void()>&& func) override {}
    void SignalSyncPoint(uint32_t value) override {}
    void SignalSyncPointPassedAtDecode(uint32_t value) override {}
    void SignalReference() override {}
    void ReleaseFences(bool force) override {}
    RasterizerDownloadArea GetFlushArea(DAddr addr, uint64_t size) override {
        return {};
    }
    void OnCacheInvalidation(DAddr addr, uint64_t size) override {}
    bool OnCPUWrite(DAddr addr, uint64_t size) override {
        return {};
    }
    void InvalidateGPUCache() override {}
    void UnmapMemory(DAddr addr, uint64_t size) override {}
    void ModifyGPUMemory(size_t as_id, GPUVAddr addr, uint64_t size, bool preserve_contents) override {}
    void WaitForIdle() override {}
    void FragmentBarrier() override {}
    void TiledCacheBarrier() override {}
    void FlushCommands() override {}
    void TickFrame() override {}
    void AccelerateInlineToMemory(GPUVAddr address, size_t copy_size,
                                  std::span<const uint8_t> memory) override {}
};

struct TestMemory : IDeviceMemory, IMemory {
    Common::VirtualBuffer<uint8_t> bytes{64 * 1024 * 1024};
    const uint8_t* BackingBasePointer() const override {
        return bytes.data();
    }
    uint64_t BackingSize() const override {
        return bytes.size();
    }
    uint8_t* VirtualBasePointer() override {
        return bytes.data();
    }
    void EnableDirectMappedAddress() override {}
    void MarkBackingPinned(uint64_t, uint64_t) const override {}
    void UnmarkBackingPinned(uint64_t, uint64_t) const override {}
    uint8_t* GetPointerSilent(uint64_t addr) override {
        return bytes.data() + addr;
    }
    bool ReadBlock(uint64_t addr, void* dst, uint64_t size) override {
        std::memcpy(dst, bytes.data() + addr, size);
        return true;
    }
    bool WriteBlock(uint64_t addr, const void* src, uint64_t size) override {
        std::memcpy(bytes.data() + addr, src, size);
        return true;
    }
    bool ReadBlockUnsafe(uint64_t addr, void* dst, uint64_t size) override {
        return ReadBlock(addr, dst, size);
    }
    bool WriteBlockUnsafe(uint64_t addr, const void* src, uint64_t size) override {
        return WriteBlock(addr, src, size);
    }
    uint8_t* GetSpan(uint64_t addr, uint64_t) override {
        return bytes.data() + addr;
    }
    bool IsValidVirtualAddressRange(uint64_t base, uint64_t size) const override {
        return {};
    }
    bool InvalidateNCE(uint64_t vaddr, uint64_t size) override {
        return {};
    }
    bool NceAccessAllowed(uint64_t vaddr, bool write) override {
        return {};
    }
    bool NceTrackWrites(uint64_t vaddr) override {
        return {};
    }
    bool NcePrepareCanonicalWrite(uint64_t vaddr) override {
        return false;
    }
    /// The pages whose CPU writes fault, and those that stopped to since the test cleared the list
    std::vector<bool> write_protected = std::vector<bool>(64 * 1024 * 1024 / 4096);
    std::vector<uint64_t> unprotected;
    void UpdateGuestPageWatch(uint64_t vaddr, uint64_t size, GuestPageWatch watch, int32_t delta) override {
        if (watch != GuestPageWatch::Cached) {
            return;
        }
        for (uint64_t page = vaddr / 4096; page < (vaddr + size + 4095) / 4096; ++page) {
            if (delta < 0 && write_protected[page]) {
                unprotected.push_back(page * 4096);
            }
            write_protected[page] = delta > 0;
        }
    }
    /// CPU reads of read-cached pages fault, as on x64 with fastmem
    bool protects_read_cached{};
    bool ProtectsReadCachedRegions() override {
        return protects_read_cached;
    }
    const uint64_t* GpuHeldPages(bool write, uint64_t& page_count) const override {
        page_count = 0;
        return nullptr;
    }
    /// CPU accesses to a result the GPU has not written yet fault
    bool protects_query_results{};
    bool ProtectsQueryResults() override {
        return protects_query_results;
    }
    bool NceTrackReads(uint64_t vaddr) override {
        return false;
    }
    void RasterizerSetNativeReadAccess(uint64_t vaddr, uint64_t size, bool readable) override {}
    uint8_t Read8(uint64_t addr) override {
        return {};
    }
    uint16_t Read16(uint64_t addr) override {
        return {};
    }
    uint32_t Read32(uint64_t addr) override {
        return {};
    }
    uint64_t Read64(uint64_t addr) override {
        return {};
    }
    void Write8(uint64_t addr, uint8_t value) override {}
    void Write16(uint64_t addr, uint16_t value) override {}
    void Write32(uint64_t addr, uint32_t value) override {}
    void Write64(uint64_t addr, uint64_t value) override {}
    bool WriteExclusive8(uint64_t addr, uint8_t value, uint8_t expected) override {
        return {};
    }
    bool WriteExclusive16(uint64_t addr, uint16_t value, uint16_t expected) override {
        return {};
    }
    bool WriteExclusive32(uint64_t addr, uint32_t value, uint32_t expected) override {
        return {};
    }
    bool WriteExclusive64(uint64_t addr, uint64_t value, uint64_t expected) override {
        return {};
    }
    bool WriteExclusive128(uint64_t addr, uint64_t valueHi, uint64_t valueLow, uint64_t expectedHi,
                           uint64_t expectedLow) override {
        return {};
    }
    bool WriteGpuReadback(uint64_t vaddr, uint8_t* dst, const uint8_t* src, uint64_t size,
                          void (*copy)(uint8_t*, const uint8_t*, uint64_t, void*),
                          void* user) override {
        return false;
    }
    bool TryRunInPlaceGpuReadback(uint64_t vaddr, uint8_t* dst, uint64_t size,
                                  void (*fn)(uint8_t*, uint64_t, void*), void* user) override {
        fn(dst, size, user);
        return true;
    }
};

struct CopyFixture {
    TestMemory physical;
    TestRasterizer rasterizer;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::MemoryManager gpu{device, 32, 1ULL << 32};
    static constexpr GPUVAddr Source = 0x100000;
    static constexpr GPUVAddr Destination = 0x2000000;
    static constexpr size_t RegionSize = 16 * 1024 * 1024;
    CopyFixture() {
        device.BindInterface(&rasterizer);
        const auto asid = device.RegisterProcess(&physical);
        device.Map(Source, Source, RegionSize, asid, true);
        device.Map(Destination, Destination, RegionSize, asid, true);
        gpu.BindRasterizer(&rasterizer);
        gpu.Map(Source, Source, RegionSize);
        gpu.Map(Destination, Destination, RegionSize);
    }
};
