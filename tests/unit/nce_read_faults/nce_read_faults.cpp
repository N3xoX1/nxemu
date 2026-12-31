// SPDX-License-Identifier: GPL-2.0-or-later
// A guest thread that reads a page the GPU still has to write must find the result there: the
// fault handler brings it back before it opens the page. Letting fences signal before their
// downloads are done relies on it.
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

namespace {

constexpr uint64_t YUZU_PAGEBITS = 12;
constexpr uint64_t YUZU_PAGESIZE = uint64_t{1} << YUZU_PAGEBITS;
constexpr uint64_t YUZU_PAGEMASK = YUZU_PAGESIZE - 1;
constexpr uint64_t GuestPage = 0x5000;

struct RasterizerDownloadArea {
    bool release{};
};

struct World {
    bool only_read_cached{true};
    bool mapped{true};
    bool read_cached{true};
    /// Something the GPU never writes back can hold the page as well
    bool held_after_download{};
    std::string steps;
    uint8_t memory[8 * YUZU_PAGESIZE]{};
};

struct Video {
    RasterizerDownloadArea HandleRasterizerDownload(const uint8_t* pointer, uint64_t size,
                                                    RasterizerDownloadArea area) {
        const bool whole_page = pointer == world->memory + GuestPage && size == YUZU_PAGESIZE;
        world->steps += whole_page && area.release ? "download " : "wrong-download ";
        world->read_cached = world->held_after_download;
        return area;
    }
    World* world;
};

struct System {
    Video& GetVideo() {
        return video;
    }
    Video video;
};

struct Buffer {
    void DeferredMapSeparateHeap(uint64_t) {
        world->steps += "open ";
    }
    World* world;
};

struct Impl {
    explicit Impl(World& world_) : world{world_}, system{{&world_}}, heap{&world_}, buffer{&heap} {}
    bool ProtectOnlyReadCachedPages() const {
        return world.only_read_cached;
    }
    bool IsReadCachedPage(uint64_t page) const {
        return page == GuestPage >> YUZU_PAGEBITS && world.read_cached;
    }
    template <class Unmapped, class Rasterizer>
    const uint8_t* GetPointerImpl(uint64_t vaddr, Unmapped&&, Rasterizer&&) const {
        return world.mapped ? world.memory + vaddr : nullptr;
    }
    World& world;
    System system;
    Buffer heap;
    Buffer* buffer;
};

struct Memory {
    explicit Memory(World& world) : impl{std::make_unique<Impl>(world)} {}
    bool NceTrackReads(uint64_t vaddr) {
#include "read_fault.inc"
    }
    std::unique_ptr<Impl> impl;
};

int failures = 0;

void CheckFault(World world, uint64_t address, bool handled, const char* steps, const char* what) {
    Memory memory{world};
    if (memory.NceTrackReads(address) != handled || world.steps != steps) {
        std::fprintf(stderr, "FAIL: %s (%s)\n", what, world.steps.c_str());
        ++failures;
    }
}

} // namespace

int main() {
    CheckFault({}, GuestPage + 0x123, true, "download open ",
               "the result arrives before the page opens");
    CheckFault({.held_after_download = true}, GuestPage, false, "download ",
               "a page still held is left to the write path");
    CheckFault({.read_cached = false}, GuestPage, false, "", "a page without results is not ours");
    CheckFault({}, GuestPage + YUZU_PAGESIZE, false, "", "neither is the next one");
    CheckFault({.only_read_cached = false}, GuestPage, false, "",
               "without reactive flushing nothing is brought back");
    CheckFault({.mapped = false}, GuestPage, false, "", "an unmapped page is a guest error");
    return failures == 0 ? 0 : 1;
}
