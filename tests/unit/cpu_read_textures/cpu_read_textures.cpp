// SPDX-License-Identifier: GPL-2.0-or-later
#include "common/state_archive.h"
#include "yuzu_video_core/texture_cache/cpu_read_textures.h"
#include "yuzu_video_core/texture_cache/readback_schedule.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <nxemu-module-spec/base.h>
#include <span>
#include <string>
#include <vector>

namespace
{
using VideoCommon::CpuReadTextures;
using VideoCommon::ReadbackBudget;
using VideoCommon::ReadbackSchedule;

constexpr uint64_t PoolObject = 0x1000;
constexpr uint64_t PoolBuilder = 0x2000;
constexpr uint64_t TextureObject = 0x3000;
constexpr uint64_t TextureBuilder = 0x4000;
constexpr uint64_t PoolMemory = 0x10'0000'0000;
constexpr uint64_t PoolSize = 0x100000;
constexpr uint64_t TextureSize = 0x3000;
constexpr uint64_t CpuNoAccess = 0x21;
constexpr uint64_t CpuUncached = 0x22;
constexpr uint64_t CpuCached = 0x24;

void Check(bool value, const char * message)
{
    if (!value)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

struct Hooks final : IFunctionHooks
{
    struct Entry
    {
        FunctionHook hook;
        void * user_data;
    };
    std::map<std::string, Entry> entries;

    void HookFunction(const char * name, FunctionHook hook, void * userData) override
    {
        entries[name] = {hook, userData};
    }
};

struct Game
{
    CpuReadTextures textures;
    Hooks hooks;

    Game()
    {
        textures.HookFunctions(hooks);
    }

    void Call(const char * name, uint64_t x0, uint64_t x1, uint64_t x2 = 0)
    {
        const uint64_t arguments[8]{x0, x1, x2};
        uint64_t result{};
        const std::map<std::string, Hooks::Entry>::const_iterator entry = hooks.entries.find(name);
        Check(entry != hooks.entries.end(), name);
        Check(!entry->second.hook(arguments, &result, entry->second.user_data), "the game's function runs too");
    }

    void MakePool(uint64_t memory = PoolMemory, uint64_t pool = PoolObject, uint64_t size = PoolSize, uint64_t flags = CpuNoAccess)
    {
        Call("nvnMemoryPoolBuilderSetDefaults", PoolBuilder, 0);
        Call("nvnMemoryPoolBuilderSetFlags", PoolBuilder, flags);
        Call("nvnMemoryPoolBuilderSetStorage", PoolBuilder, memory, size);
        Call("nvnMemoryPoolInitialize", pool, PoolBuilder);
    }

    void MakeTexture(uint64_t offset, uint64_t pool = PoolObject)
    {
        Call("nvnTextureBuilderSetStorage", TextureBuilder, pool, offset);
        Call("nvnTextureInitialize", TextureObject, TextureBuilder);
    }

    void Flush(uint64_t offset, uint64_t size, uint64_t pool = PoolObject)
    {
        Call("nvnMemoryPoolFlushMappedRange", pool, offset, size);
    }

    void Invalidate(uint64_t offset, uint64_t size, uint64_t pool = PoolObject)
    {
        Call("nvnMemoryPoolInvalidateMappedRange", pool, offset, size);
    }

    uint64_t LastReadHint(uint64_t offset, uint64_t size = TextureSize)
    {
        return textures.LastReadHint(PoolMemory + offset, size);
    }
};

void PicksTexturesWithCacheCalls()
{
    Game game;
    Check(game.LastReadHint(0) == 0, "nothing is known at first");
    game.MakePool();
    game.MakeTexture(0x4000);
    game.MakeTexture(0x8000);
    Check(game.LastReadHint(0x4000) == 0, "a texture without cache calls is only for the GPU");
    game.Flush(0x4000, TextureSize);
    const uint64_t flushed = game.LastReadHint(0x4000);
    Check(flushed != 0, "a flushed texture");
    Check(game.LastReadHint(0x8000) == 0, "its neighbour is not");
    game.Invalidate(0x4000, TextureSize);
    Check(game.LastReadHint(0x4000) > flushed, "each call counts");
    Check(game.LastReadHint(0x5000, 0x100) != 0, "a level drawn as its own image");
    std::puts("PASS: textures are picked by the cache calls on their memory");
}

void ExpectsAReadWhereTheCpuHasAccess()
{
    for (const uint64_t flags : {CpuCached, CpuUncached})
    {
        Game game;
        game.MakePool(PoolMemory, PoolObject, PoolSize, flags);
        game.MakeTexture(0x4000);
        const uint64_t first = game.LastReadHint(0x4000);
        Check(first != 0, "the CPU may read what is drawn first, before any cache call");
        Check(game.LastReadHint(0x4000) == first, "but that brings only one copy");
        Check(game.LastReadHint(0x3000, 0x1000) == 0, "memory before the texture");
        Check(game.textures.LastReadHint(PoolMemory + PoolSize, TextureSize) == 0, "memory after the pool");
        game.Invalidate(0x4000, TextureSize);
        const uint64_t invalidated = game.LastReadHint(0x4000);
        Check(invalidated > first, "a cache call brings the next one");
        game.MakeTexture(0x8000);
        Check(game.LastReadHint(0x8000) > invalidated, "each texture has its own first drawing");
        Check(game.LastReadHint(0x4000) == invalidated, "which is not about the others");
    }
    Game game;
    game.MakePool();
    game.Call("nvnMemoryPoolBuilderSetDefaults", PoolBuilder, 0);
    game.Call("nvnMemoryPoolBuilderSetStorage", PoolBuilder, PoolMemory, PoolSize);
    game.Call("nvnMemoryPoolInitialize", PoolObject, PoolBuilder);
    game.MakeTexture(0x4000);
    Check(game.LastReadHint(0x4000) != 0, "the flags of the last pool do not stay in its builder");
    std::puts("PASS: a first drawing the CPU has access to is copied without a cache call");
}

void IgnoresOtherMemory()
{
    Game game;
    game.MakePool();
    game.Flush(0x4000, TextureSize);
    game.MakeTexture(0x4000);
    Check(game.LastReadHint(0x4000) == 0, "a flush before the texture was made is about older contents");
    game.Flush(0x4000 + TextureSize, 0x1000);
    Check(game.LastReadHint(0x4000) == 0, "a flush past the texture");
    game.Flush(0x1000, 0x3000);
    Check(game.LastReadHint(0x4000) == 0, "a flush up to the texture");
    game.Flush(0x4000, TextureSize, 0x9999);
    game.Flush(PoolSize, 0x1000);
    game.Flush(0x4000, 0);
    Check(game.LastReadHint(0x4000) == 0, "unknown pools, ranges past the pool and empty ranges");
    game.Flush(0x0, ~uint64_t{0});
    Check(game.LastReadHint(0x4000) != 0, "a flush of the whole pool covers it");
    std::puts("PASS: cache calls on other memory pick nothing");
}

void CountsOnlyCallsOnTheImage()
{
    Game game;
    game.MakePool();
    game.MakeTexture(0x4000);
    game.MakeTexture(0x20000);
    game.Flush(0, PoolSize);
    const uint64_t whole_pool = game.LastReadHint(0x4000);
    Check(game.LastReadHint(0x4000, 0x8000) == whole_pool, "a larger image was here");
    game.Flush(0x4000 + TextureSize, 0x1000);
    game.Invalidate(0x10000, 0x1000);
    game.Flush(0x3000, 0x1000);
    Check(game.LastReadHint(0x4000) == whole_pool, "calls between textures are not about them");
    Check(game.LastReadHint(0x20000) == whole_pool, "nor about later ones");
    Check(game.LastReadHint(0x4000, 0x8000) > whole_pool, "the larger image was flushed again");
    game.Flush(0x5000, 0x100);
    const uint64_t part = game.LastReadHint(0x4000);
    Check(part > whole_pool, "a call on a part of the texture");
    Check(game.LastReadHint(0x4000, 0x1000) == whole_pool, "the part before it");
    Check(game.LastReadHint(0x5100, 0x100) == whole_pool, "the part after it");
    std::puts("PASS: only calls on the memory of an image count for it");
}

void IgnoresVirtualPools()
{
    Game game;
    game.MakePool(0);
    game.MakeTexture(0x4000);
    game.Flush(0x4000, TextureSize);
    Check(game.textures.LastReadHint(0x4000, TextureSize) == 0, "a pool without memory of its own");
    constexpr uint64_t VirtualPool = 0x1100;
    game.MakePool();
    game.MakeTexture(0x4000);
    game.Flush(0x4000, TextureSize);
    game.MakePool(0, VirtualPool, 2 * PoolMemory);
    Check(game.LastReadHint(0x4000) != 0, "its size says nothing about the memory at low addresses");
    std::puts("PASS: virtual pools are ignored");
}

void FollowsReusedMemory()
{
    Game game;
    game.MakePool();
    game.MakeTexture(0x4000);
    game.Flush(0x4000, TextureSize);
    game.MakeTexture(0x4000);
    Check(game.LastReadHint(0x4000) == 0, "a new texture starts over");
    game.Invalidate(0x4000, TextureSize);
    game.MakeTexture(0x4000);
    Check(game.LastReadHint(0x4000) == 0, "also after a read of the last one there");
    game.MakePool(PoolMemory, PoolObject, PoolSize, CpuCached);
    game.MakeTexture(0x4000);
    game.Invalidate(0x4000, TextureSize);
    uint64_t last = game.LastReadHint(0x4000);
    for (const char * replaced : {"a texture that was read", "a texture that was never read"})
    {
        game.MakeTexture(0x4000);
        Check(game.LastReadHint(0x4000) > last, replaced);
        last = game.LastReadHint(0x4000);
    }
    game.MakePool();
    game.MakeTexture(0x4000);
    Check(game.LastReadHint(0x4000) == 0, "a new pool starts over");
    std::puts("PASS: memory used again for another texture");
}

void KeepsPoolsApart()
{
    constexpr uint64_t NextPool = 0x1100;
    Game game;
    game.MakePool();
    game.MakePool(PoolMemory + PoolSize, NextPool);
    game.MakeTexture(0x4000);
    game.Flush(0x4000, TextureSize);
    game.Invalidate(0x8000, 0x1000, NextPool);
    game.MakeTexture(0x4000);
    Check(game.LastReadHint(0x4000) == 0, "the game read the next pool, not this texture");
    game.Flush(0x8000, TextureSize, NextPool);
    Check(game.LastReadHint(PoolSize + 0x8000) == 0, "a pool without textures does not go by those of the pool before it");
    std::puts("PASS: a read of one pool says nothing about another");
}

void WaitsForTheLastLevel()
{
    ReadbackSchedule schedule;
    schedule.StartDrawing(1);
    for (int level = 0; level < 7; level++)
    {
        schedule.Draw(1, false);
        Check(!schedule.FinishedDrawingAtFence(1), "levels are still being drawn");
    }
    schedule.Draw(1, true);
    Check(schedule.FinishedDrawingAtFence(1), "the last level is drawn");

    schedule.StartDrawing(2);
    schedule.Draw(2, false);
    Check(!schedule.FinishedDrawingAtFence(2), "the first level of the next drawing");
    Check(!schedule.FinishedDrawingAtFence(2), "a fence between two levels");
    schedule.Draw(2, true);
    Check(schedule.FinishedDrawingAtFence(2), "the last level after it");

    schedule.StartDrawing(3);
    schedule.Draw(3, false);
    Check(!schedule.FinishedDrawingAtFence(3), "drawing");
    schedule.Draw(3, false);
    Check(schedule.FinishedDrawingAtFence(4), "waits for the next frame at most");

    schedule.StartDrawing(5);
    schedule.Draw(5, true);
    Check(schedule.FinishedDrawingAtFence(5), "drawn, and left waiting for another cache call");
    schedule.WaitUntilDue(5);
    schedule.Draw(9, false);
    Check(!schedule.FinishedDrawingAtFence(9), "drawn again, it waits for its last level again");
    schedule.Draw(9, true);
    Check(schedule.FinishedDrawingAtFence(9), "the last level is drawn again");
    std::puts("PASS: one copy for a mip chain");
}

void CopiesOncePerCacheCall()
{
    ReadbackSchedule schedule;
    uint64_t frame = 1;
    schedule.Draw(frame, true);
    Check(schedule.IsCopyDue(1, frame), "the first drawing after a cache call is copied at once");
    schedule.NoteCopy(1);
    for (; frame <= 10'000; frame++)
    {
        schedule.Draw(frame, true);
        Check(!schedule.IsCopyDue(1, frame), "drawn all the time without another call");
    }
    Check(schedule.IsCopyDue(2, frame), "another call brings another copy");
    schedule.NoteCopy(2);
    Check(!schedule.IsCopyDue(2, frame), "but only one");
    std::puts("PASS: one copy for each cache call");
}

void CopiesTheLastContents()
{
    ReadbackSchedule schedule;
    schedule.Draw(1, true);
    schedule.NoteCopy(1);
    constexpr uint64_t LastDrawn = 10;
    schedule.Draw(LastDrawn, true);
    constexpr uint64_t Settled = LastDrawn + ReadbackSchedule::FRAMES_UNTIL_SETTLED;
    Check(!schedule.IsCopyDue(1, Settled - 1), "the game may still be drawing");
    Check(schedule.IsCopyDue(1, Settled), "the game stopped drawing");
    std::puts("PASS: the last contents are copied when drawing stops");
}

void WaitsForTheNextFrame()
{
    ReadbackSchedule schedule;
    Check(!schedule.IsWaiting(0), "nothing to wait for at first");
    schedule.WaitUntilDue(5);
    Check(schedule.IsWaiting(5), "the rest of the frame");
    Check(!schedule.IsWaiting(6), "the next frame");
    schedule.Draw(7, true);
    Check(schedule.FinishedDrawingAtFence(7), "drawn");
    schedule.WaitUntilDue(7);
    schedule.Draw(7, true);
    Check(!schedule.IsWaiting(7), "drawn again in the same frame, a cache call may have come since");
    Check(schedule.FinishedDrawingAtFence(7), "drawn");
    schedule.WaitForRoom(7);
    schedule.Draw(7, true);
    Check(schedule.IsWaiting(7), "drawing again makes no room in a full frame");
    std::puts("PASS: a texture without a due copy is looked at once a frame");
}

void GetsOverdueWithoutRoom()
{
    ReadbackSchedule schedule;
    for (uint64_t frame = 1; frame <= ReadbackSchedule::FRAMES_UNTIL_OVERDUE; frame++)
    {
        Check(!schedule.IsOverdue(), "it has not waited long");
        schedule.WaitForRoom(frame);
        Check(schedule.IsWaiting(frame) && !schedule.IsWaiting(frame + 1), "looked at again in the next frame");
    }
    Check(schedule.IsOverdue(), "other copies took the room for too long");
    ReadbackSchedule no_longer_due = schedule;
    no_longer_due.WaitUntilDue(100);
    Check(!no_longer_due.IsOverdue(), "drawn again, it waits for its turn like the others");
    schedule.NoteCopy(1);
    Check(!schedule.IsOverdue(), "copied");
    std::puts("PASS: a copy held up by others gets overdue");
}

void SpreadsCopiesOverFrames()
{
    constexpr uint64_t CopySize = ReadbackBudget::BYTES_PER_FRAME / 4;
    ReadbackBudget budget;
    uint32_t copies_left = 10;
    for (const uint32_t expected_left : {6U, 2U, 0U})
    {
        const uint64_t frame = copies_left;
        while (copies_left != 0 && budget.HasRoom(frame))
        {
            budget.Spend(frame, CopySize);
            copies_left--;
        }
        Check(copies_left == expected_left, "copies in one frame");
    }
    budget.Spend(100, ReadbackBudget::BYTES_PER_FRAME * 3);
    Check(!budget.HasRoom(100), "a copy larger than the budget has its frame alone");
    Check(budget.HasRoom(101), "and does not hold up the next frame");
    std::puts("PASS: copies due together are spread over frames");
}

void ComesBackWithAState()
{
    Game game;
    game.MakePool();
    game.MakePool(PoolMemory + PoolSize, PoolObject + 8, PoolSize, CpuCached);
    game.MakeTexture(0x4000);
    game.MakeTexture(0x8000);
    game.MakeTexture(0x4000, PoolObject + 8);
    game.Flush(0x4000, TextureSize);
    Common::StateArchive saving;
    game.textures.Serialize(saving);
    const std::vector<uint8_t> state = saving.TakeData();

    // A new run, where the game does not make its textures again
    Game next;
    next.MakePool();
    next.MakeTexture(0x4000);
    uint64_t newest = 0;
    for (int i = 0; i < 5; i++)
    {
        next.Flush(0x4000, TextureSize);
        newest = next.LastReadHint(0x4000);
    }
    Common::StateArchive loading{std::span<const uint8_t>(state)};
    next.textures.Serialize(loading);
    Check(loading.IsAtEnd(), "all of the state is read");
    Check(next.LastReadHint(0x4000) > newest, "a loaded hint is not one that was copied for already");
    Check(next.LastReadHint(0x8000) == 0, "a texture without cache calls is still only for the GPU");
    Check(next.LastReadHint(PoolSize + 0x4000) > newest, "a texture that the CPU has access to");
    const uint64_t loaded = next.LastReadHint(0x4000);
    next.Flush(0x4000, TextureSize);
    Check(next.LastReadHint(0x4000) > loaded, "the pools of the state are known");
    std::puts("PASS: a save state brings back what the game told NVN");
}
} // namespace

int main()
{
    ComesBackWithAState();
    PicksTexturesWithCacheCalls();
    ExpectsAReadWhereTheCpuHasAccess();
    IgnoresOtherMemory();
    CountsOnlyCallsOnTheImage();
    IgnoresVirtualPools();
    FollowsReusedMemory();
    KeepsPoolsApart();
    WaitsForTheLastLevel();
    CopiesOncePerCacheCall();
    CopiesTheLastContents();
    WaitsForTheNextFrame();
    GetsOverdueWithoutRoom();
    SpreadsCopiesOverFrames();
    return 0;
}
