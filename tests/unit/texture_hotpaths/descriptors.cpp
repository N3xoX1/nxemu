// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/bindings/draw_bindings.h"
#include <algorithm>
#include <cstdio>
#include <map>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>
unsigned checks{};
void Check(bool ok, const char *text) {
  ++checks;
  if (!ok)
    throw std::runtime_error(text);
}
enum class CacheType { TextureCache = 1 };
struct TICEntry {
  uint8_t raw[32];
};
struct TSCEntry {
  uint8_t raw[32];
};
struct DeviceMemory {
  std::map<DAddr, int> cached;
  std::vector<std::pair<DAddr, uint64_t>> flush_regions;
  void UpdatePagesCachedCount(DAddr addr, size_t size, int delta) {
    for (DAddr page = addr & ~DAddr{0xFFF}; page < addr + size; page += 0x1000)
      cached[page] += delta;
  }
  void RegisterFlushCacheRegion(DAddr addr, uint64_t size, CacheType) {
    flush_regions.emplace_back(addr, size);
  }
  bool Registered(DAddr addr) const {
    return std::ranges::any_of(flush_regions, [&](const std::pair<DAddr, uint64_t> &r) {
      return r.first <= addr && addr < r.first + r.second;
    });
  }
};
struct GpuMemory {
  std::map<GPUVAddr, DAddr> pages;
  std::optional<DAddr> GpuToCpuAddress(GPUVAddr addr) const {
    const auto it = pages.find(addr & ~GPUVAddr{0xFFF});
    if (it == pages.end())
      return std::nullopt;
    return it->second + (addr & 0xFFF);
  }
  // Bytes from addr that map to one linear device range
  uint64_t MaxContinuousRange(GPUVAddr addr, uint64_t size) const {
    const std::optional<DAddr> first = GpuToCpuAddress(addr);
    if (!first)
      return 0;
    uint64_t bytes = 0x1000 - (addr & 0xFFF);
    while (bytes < size) {
      const std::optional<DAddr> next = GpuToCpuAddress(addr + bytes);
      if (!next || *next != *first + bytes)
        return bytes;
      bytes += 0x1000;
    }
    return size;
  }
};
// Fixture for the descriptor table tracking of TextureCache; only memory is replaced
struct Tables {
  DeviceMemory device_memory;
  GpuMemory gpu;
  GpuMemory *gpu_memory = &gpu;
  int channel{};
  const void *channel_state = &channel;
  VideoCommon::Bindings::Signal view_binding_signal;
  const void *tracked_channel{};
  GPUVAddr tracked_tic_addr{};
  GPUVAddr tracked_tsc_addr{};
  uint32_t tracked_tic_limit{};
  uint32_t tracked_tsc_limit{};
  bool tables_tracked{};
  bool tables_checked{};
  std::vector<std::pair<DAddr, size_t>> table_ranges;
  uint64_t runtime_table_epoch = 1;
  std::vector<std::pair<DAddr, size_t>> runtime_table_ranges;
#include "descriptor_members.inc"
  void TrackGraphicsDescriptorTables(GPUVAddr, uint32_t, GPUVAddr, uint32_t);
  void UntrackGraphicsDescriptorTables();
  void ClearGraphicsDescriptorCleanBits() noexcept {}
  bool OverlapsDescriptorTables(DAddr, size_t) const noexcept;
  bool OverlapsRuntimeDescriptorTables(DAddr, size_t) const noexcept;
  bool OverlapsDescriptorTablesGPU(GPUVAddr, size_t) const noexcept;
  // Images are outside this fixture: only the descriptor table side of a write is checked
  using ImageId = uint32_t;
  struct UnsafeWriteImages {};
  void CollectUnsafeWriteImages(DAddr, size_t, ImageId, bool, UnsafeWriteImages &) {}
  void ApplyUnsafeWrite(const UnsafeWriteImages &) {}
  void NotifyUnsafeWrite(GPUVAddr, size_t, ImageId = 0, bool = true);
};
#include "descriptors.inc"

constexpr GPUVAddr TIC = 0x10000, TSC = 0x20000;
constexpr DAddr TIC_DEVICE = 0x500000, TSC_DEVICE = 0x700000;
// The signal of the tables is atomic: a fixture is mapped in place
void Map(Tables &t) {
  t.gpu.pages = {{TIC, TIC_DEVICE},
                 {TSC, TSC_DEVICE},
                 {0x30000, 0x900000},
                 {0x40000, TIC_DEVICE}};
}
// What a draw compares with its previous draw: the view binding signal, zero when untracked
uint64_t ViewBinding(const Tables &t) {
  return t.GraphicsTablesTracked() ? t.ViewBindingSignal() : 0;
}
// Each draw synchronizes the tables first
uint64_t Draw(Tables &t) {
  t.TrackGraphicsDescriptorTables(TIC, 127, TSC, 15);
  return ViewBinding(t);
}
void Tests() {
  {
    Tables t;
    Map(t);
    const uint64_t first = Draw(t);
    Check(first != 0, "tables were not tracked");
    Check(t.device_memory.cached[TIC_DEVICE] == 1 && t.device_memory.cached[TSC_DEVICE] == 1,
          "table pages were not counted as cached");
    Check(t.device_memory.Registered(TIC_DEVICE) && t.device_memory.Registered(TSC_DEVICE + 0x1FF),
          "table pages were not registered in the flush cache filter");
    Check(Draw(t) == first, "an unchanged draw did not reuse");

    t.NotifyUnsafeWrite(0x30000, 0x1000);
    Check(Draw(t) == first, "a DMA write elsewhere stopped reuse");
    t.NotifyUnsafeWrite(TSC + 0x10, 16);
    const uint64_t after_tsc = Draw(t);
    Check(after_tsc != first, "a DMA write to the sampler table was reused");
    t.NotifyUnsafeWrite(0x40100, 4);
    const uint64_t after_alias = Draw(t);
    Check(after_alias != after_tsc, "a DMA write through an alias of the texture table was reused");
    t.NotifyUnsafeWrite(TSC - 0x800, 0x1000);
    Check(Draw(t) != after_alias, "a DMA write from an unmapped page into a table was reused");

    Check(!t.OverlapsDescriptorTablesGPU(0x30000, 0x10000), "an unrelated mapping change moved the tables");
    Check(t.OverlapsDescriptorTablesGPU(TIC + 0xFF0, 0x20), "a mapping change of the texture table was missed");
    Check(t.OverlapsDescriptorTablesGPU(TSC - 0x10, 0x11), "a mapping change of the sampler table was missed");
    Check(!t.OverlapsDescriptorTablesGPU(TSC + 0x200, 0x1000), "the sampler table limit was ignored");

    t.UntrackGraphicsDescriptorTables();
    Check(ViewBinding(t) == 0, "untracked tables kept reuse on");
    Check(t.device_memory.cached[TIC_DEVICE] == 0 && t.device_memory.cached[TSC_DEVICE] == 0,
          "untracking left the table pages cached");
    t.NotifyUnsafeWrite(TSC, 4);
    Check(Draw(t) != 0, "tables were not tracked again");
  }
  {
    // Runtime (bindless) tables have their own epoch; a graphics table write must not move it
    Tables t;
    Map(t);
    t.runtime_table_ranges = {{0x900000, 0x1000}};
    t.NotifyUnsafeWrite(0x30010, 4);
    Check(t.runtime_table_epoch == 2, "a DMA write to a runtime table was reused");
    t.NotifyUnsafeWrite(TIC, 4);
    Check(t.runtime_table_epoch == 2, "a DMA write elsewhere moved the runtime table epoch");
  }
  {
    Tables t;
    Map(t);
    t.gpu.pages.erase(TSC);
    Check(Draw(t) == 0, "a table with an unmapped page was tracked");
    Check(t.device_memory.cached[TIC_DEVICE] == 0, "an untrackable table left pages cached");
    Check(t.table_ranges.empty(), "an untrackable table kept its ranges");
  }
  {
    Tables t;
    Map(t);
    t.TrackGraphicsDescriptorTables(TIC, (4u << 20) / 32, TSC, 15);
    Check(ViewBinding(t) == 0, "a table over 4 MiB was tracked");
  }
  {
    Tables t;
    Map(t);
    const uint64_t first = Draw(t);
    int other_channel{};
    t.channel_state = &other_channel;
    Check(Draw(t) != first, "a channel change kept reuse");
  }
  std::printf("descriptor tables: %u checks passed\n", checks);
}
int main() {
  try {
    Tests();
    return 0;
  } catch (const std::exception &e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return 1;
  }
}
