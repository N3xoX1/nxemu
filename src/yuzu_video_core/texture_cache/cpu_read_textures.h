// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <nxemu-module-spec/base.h>
#include <unordered_map>

namespace Common {
class StateArchive;
}

namespace VideoCommon {

/// For its CPU to read a texture, NVN has the game give the CPU access to the memory pool, and
/// flush or invalidate the CPU cache of that memory for each read.
class CpuReadTextures {
public:
    static constexpr uint64_t NoReadHint = 0;

    /// The game's threads call the hooks for as long as the game runs
    void HookFunctions(IFunctionHooks& function_hooks);

    [[nodiscard]] uint64_t LastReadHint(uint64_t image_address, uint64_t image_size);

    /// The game does not make its pools and textures again after the load of a state
    void Serialize(Common::StateArchive& ar);

private:
    struct Range {
        uint64_t begin{};
        uint64_t end{};

        void Serialize(Common::StateArchive& ar);
    };

    struct Pool {
        Range memory;
        bool cpu_access = true;

        void Serialize(Common::StateArchive& ar);
    };

    struct TextureStorage {
        uint64_t address{};
        uint64_t pool_end{};
        bool cpu_access{};

        void Serialize(Common::StateArchive& ar);
    };

    struct Texture {
        uint64_t pool_end{};
        uint64_t hints_before{};
        uint64_t made_for_cpu{};

        void Serialize(Common::StateArchive& ar);
    };

    struct CacheCall {
        uint64_t end{};
        uint64_t number{};

        void Serialize(Common::StateArchive& ar);
    };

    template <void (CpuReadTextures::*OnCall)(const uint64_t* arguments)>
    static bool Hook(const uint64_t* arguments, uint64_t* result, void* textures);

    void OnPoolBuilderSetDefaults(const uint64_t* arguments);
    void OnPoolBuilderSetFlags(const uint64_t* arguments);
    void OnPoolBuilderSetStorage(const uint64_t* arguments);
    void OnPoolInitialize(const uint64_t* arguments);
    void OnPoolCacheCall(const uint64_t* arguments);
    void OnTextureBuilderSetStorage(const uint64_t* arguments);
    void OnTextureInitialize(const uint64_t* arguments);

    [[nodiscard]] Range PoolMemory(uint64_t pool, uint64_t offset, uint64_t size) const;
    [[nodiscard]] std::map<uint64_t, Texture>::iterator LastTextureStartingBy(uint64_t address);
    [[nodiscard]] std::map<uint64_t, CacheCall>::iterator FirstCacheCallEndingAfter(uint64_t address);
    void NoteCacheCall(Range range);
    void ForgetCacheCalls(Range range);

    std::mutex mutex;
    std::unordered_map<uint64_t, Pool> pool_builders;
    std::unordered_map<uint64_t, Pool> pools;
    std::unordered_map<uint64_t, TextureStorage> texture_builders;
    std::map<uint64_t, Texture> textures;
    std::map<uint64_t, CacheCall> cache_calls;
    uint64_t hint_count{};
};

} // namespace VideoCommon
