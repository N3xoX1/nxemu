// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/texture_cache/cpu_read_textures.h"
#include <algorithm>
#include <iterator>

#include "common/state_archive.h"

namespace VideoCommon {

namespace {
constexpr uint64_t NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS = 1;
} // namespace

template <void (CpuReadTextures::*OnCall)(const uint64_t* arguments)>
bool CpuReadTextures::Hook(const uint64_t* arguments, uint64_t* /*result*/, void* textures) {
    CpuReadTextures& self = *static_cast<CpuReadTextures*>(textures);
    std::scoped_lock lock{self.mutex};
    (self.*OnCall)(arguments);
    return false;
}

void CpuReadTextures::HookFunctions(IFunctionHooks& function_hooks) {
    using Textures = CpuReadTextures;
    function_hooks.HookFunction("nvnMemoryPoolBuilderSetDefaults", Hook<&Textures::OnPoolBuilderSetDefaults>, this);
    function_hooks.HookFunction("nvnMemoryPoolBuilderSetFlags", Hook<&Textures::OnPoolBuilderSetFlags>, this);
    function_hooks.HookFunction("nvnMemoryPoolBuilderSetStorage", Hook<&Textures::OnPoolBuilderSetStorage>, this);
    function_hooks.HookFunction("nvnMemoryPoolInitialize", Hook<&Textures::OnPoolInitialize>, this);
    function_hooks.HookFunction("nvnMemoryPoolFlushMappedRange", Hook<&Textures::OnPoolCacheCall>, this);
    function_hooks.HookFunction("nvnMemoryPoolInvalidateMappedRange", Hook<&Textures::OnPoolCacheCall>, this);
    function_hooks.HookFunction("nvnTextureBuilderSetStorage", Hook<&Textures::OnTextureBuilderSetStorage>, this);
    function_hooks.HookFunction("nvnTextureInitialize", Hook<&Textures::OnTextureInitialize>, this);
}

uint64_t CpuReadTextures::LastReadHint(uint64_t image_address, uint64_t image_size) {
    std::scoped_lock lock{mutex};
    const std::map<uint64_t, Texture>::iterator found = LastTextureStartingBy(image_address);
    if (found == textures.end() || image_address >= found->second.pool_end) {
        return NoReadHint;
    }
    const Texture& texture = found->second;
    uint64_t last_call = 0;
    std::map<uint64_t, CacheCall>::iterator it = FirstCacheCallEndingAfter(image_address);
    for (; it != cache_calls.end() && it->first < image_address + image_size; ++it) {
        last_call = std::max(last_call, it->second.number);
    }
    return last_call > texture.hints_before ? last_call : texture.made_for_cpu;
}

void CpuReadTextures::Range::Serialize(Common::StateArchive& ar) {
    ar(begin, end);
}

void CpuReadTextures::Pool::Serialize(Common::StateArchive& ar) {
    ar(memory, cpu_access);
}

void CpuReadTextures::TextureStorage::Serialize(Common::StateArchive& ar) {
    ar(address, pool_end, cpu_access);
}

void CpuReadTextures::Texture::Serialize(Common::StateArchive& ar) {
    ar(pool_end, hints_before, made_for_cpu);
}

void CpuReadTextures::CacheCall::Serialize(Common::StateArchive& ar) {
    ar(end, number);
}

void CpuReadTextures::Serialize(Common::StateArchive& ar) {
    std::scoped_lock lock{mutex};
    const uint64_t hints_of_this_run = hint_count;
    ar(pool_builders, pools, texture_builders, textures, cache_calls, hint_count);
    if (ar.IsLoading()) {
        // No loaded hint may look like one that an image of this run was already copied for.
        for (auto& [address, texture] : textures) {
            texture.hints_before += hints_of_this_run;
            if (texture.made_for_cpu != NoReadHint) {
                texture.made_for_cpu += hints_of_this_run;
            }
        }
        for (auto& [address, call] : cache_calls) {
            call.number += hints_of_this_run;
        }
        hint_count += hints_of_this_run;
    }
}

void CpuReadTextures::OnPoolBuilderSetDefaults(const uint64_t* arguments) {
    pool_builders[arguments[0]] = {};
}

void CpuReadTextures::OnPoolBuilderSetFlags(const uint64_t* arguments) {
    const uint64_t flags = arguments[1];
    pool_builders[arguments[0]].cpu_access = (flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) == 0;
}

void CpuReadTextures::OnPoolBuilderSetStorage(const uint64_t* arguments) {
    const uint64_t builder = arguments[0];
    const uint64_t memory = arguments[1];
    const uint64_t size = arguments[2];
    const bool is_virtual = memory == 0;
    pool_builders[builder].memory = is_virtual ? Range{} : Range{memory, memory + size};
}

void CpuReadTextures::OnPoolInitialize(const uint64_t* arguments) {
    const uint64_t pool = arguments[0];
    const uint64_t builder = arguments[1];
    pools[pool] = pool_builders[builder];
    const Range memory = pools[pool].memory;
    if (memory.begin < memory.end) {
        textures.erase(textures.lower_bound(memory.begin), textures.lower_bound(memory.end));
        ForgetCacheCalls(memory);
    }
}

void CpuReadTextures::OnPoolCacheCall(const uint64_t* arguments) {
    NoteCacheCall(PoolMemory(arguments[0], arguments[1], arguments[2]));
}

void CpuReadTextures::OnTextureBuilderSetStorage(const uint64_t* arguments) {
    const uint64_t builder = arguments[0];
    const uint64_t pool = arguments[1];
    const uint64_t offset = arguments[2];
    const Range to_pool_end = PoolMemory(pool, offset, ~uint64_t{0});
    texture_builders[builder] = {to_pool_end.begin, to_pool_end.end, pools[pool].cpu_access};
}

void CpuReadTextures::OnTextureInitialize(const uint64_t* arguments) {
    const uint64_t builder = arguments[1];
    const TextureStorage storage = texture_builders[builder];
    if (storage.address == 0) {
        return;
    }
    Texture& texture = textures[storage.address];
    texture.pool_end = storage.pool_end;
    texture.hints_before = hint_count;
    texture.made_for_cpu = storage.cpu_access ? ++hint_count : NoReadHint;
}

CpuReadTextures::Range CpuReadTextures::PoolMemory(uint64_t pool, uint64_t offset,
                                                   uint64_t size) const {
    const std::unordered_map<uint64_t, Pool>::const_iterator found = pools.find(pool);
    if (found == pools.end()) {
        return {};
    }
    const Range& memory = found->second.memory;
    const uint64_t pool_size = memory.end - memory.begin;
    if (offset >= pool_size) {
        return {};
    }
    const uint64_t begin = memory.begin + offset;
    return {begin, begin + std::min(size, pool_size - offset)};
}

std::map<uint64_t, CpuReadTextures::Texture>::iterator CpuReadTextures::LastTextureStartingBy(
    uint64_t address) {
    const std::map<uint64_t, Texture>::iterator next = textures.upper_bound(address);
    return next == textures.begin() ? textures.end() : std::prev(next);
}

std::map<uint64_t, CpuReadTextures::CacheCall>::iterator CpuReadTextures::FirstCacheCallEndingAfter(
    uint64_t address) {
    // The ranges never overlap, so only the one before can reach past the address.
    const std::map<uint64_t, CacheCall>::iterator next = cache_calls.upper_bound(address);
    const bool previous_reaches_address =
        next != cache_calls.begin() && std::prev(next)->second.end > address;
    return previous_reaches_address ? std::prev(next) : next;
}

void CpuReadTextures::NoteCacheCall(Range range) {
    if (range.begin < range.end) {
        ForgetCacheCalls(range);
        cache_calls[range.begin] = {range.end, ++hint_count};
    }
}

void CpuReadTextures::ForgetCacheCalls(Range range) {
    std::map<uint64_t, CacheCall>::iterator it = FirstCacheCallEndingAfter(range.begin);
    while (it != cache_calls.end() && it->first < range.end) {
        const uint64_t begin = it->first;
        const CacheCall call = it->second;
        it = cache_calls.erase(it);
        if (begin < range.begin) {
            cache_calls[begin] = {range.begin, call.number};
        }
        if (call.end > range.end) {
            cache_calls[range.end] = call;
        }
    }
}

} // namespace VideoCommon
