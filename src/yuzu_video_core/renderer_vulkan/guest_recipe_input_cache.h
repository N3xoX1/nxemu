// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "yuzu_video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "yuzu_video_core/shader_profile_journal.h"
#include "common/cityhash.h"
#include <array>
#include <cstdint>
#include <atomic>
#include <memory>
#include <bit>
#include <cstring>

namespace Vulkan {
struct GuestInputHash {
    uint64_t operator()(const void* data, size_t size) const noexcept {
        return Common::CityHash64(static_cast<const char*>(data), size);
    }
};

// Ephemeral, bounded memoization only. Hash matches always compare complete raw
// input words/keys; eviction merely causes another canonical capture. No shader
// instructions, guest addresses, persistent identities or renderer keys change.
template <class Hash = GuestInputHash>
class GuestRecipeInputCache {
    static constexpr size_t Groups=7, Sets=512, Ways=4, Slots=Sets*Ways;
    using Key=std::array<uint64_t,Groups+3>;
    struct RawSlot { uint64_t hash{}, id{}; };
    struct Group {
        std::vector<uint16_t> methods;
        std::vector<uint32_t> current, values;
        std::vector<RawSlot> slots;
        std::vector<uint8_t> next;
    };
public:
    void EnableDiagnosticKeys() noexcept { diagnostic_keys = true; }
    const Key& DiagnosticKey() const noexcept { return diagnostic_key; }
    static constexpr size_t StateSlots = Slots;
    struct State {
        Key key{};
        // Non-owning: the recorder's copy for this slot (see SlotOf), null until
        // the state's recipe is known. A slot reused for other inputs resets it.
        const VideoCommon::ShaderProfile::Journal::Entry* entry{};
        FixedPipelineState projected{};
        bool valid{};
    };
    struct Result { State* state; bool hit; };
private:
    struct Storage {
        std::array<Group,Groups+1> groups;
        std::array<State,Slots> states;
        std::array<uint8_t,Sets> next{};
    };
public:
    // Ids of one cache never collide with another's, so a memo left by an
    // earlier recorder can only miss, never match other prefix words.
    GuestRecipeInputCache() : storage(std::make_unique<Storage>()),
        generation(instances.fetch_add(1, std::memory_order_relaxed) << 40) {
        std::unique_ptr<Tegra::Engines::Maxwell3D::DirtyState> dirty=std::make_unique<Tegra::Engines::Maxwell3D::DirtyState>();
        GuestPipelineState::Track(*dirty);
        static_assert(Maxwell::NUM_REGS <= UINT16_MAX);
        for(size_t method=0;method<Maxwell::NUM_REGS;++method)
            for(size_t group=0;group<Groups;++group)
                if(dirty->shader_profile_registers[method] & (1U<<group))
                    storage->groups[group].methods.push_back(static_cast<uint16_t>(method));
        for(size_t i=0;i<=Groups;++i) {
            Group& group=storage->groups[i];
            group.current.resize(i==Groups?104:group.methods.size());
            // Shader combinations need more ways to survive revisits than the
            // low-cardinality register groups. Keep all policies bounded; a
            // collision/eviction still falls back to exact canonical capture.
            const size_t slots=i==Groups?4096:(1U<<i)==GuestPipelineState::VertexInput?1024:256;
            group.slots.resize(slots);
            group.next.resize(slots/Ways);
            group.values.resize(group.current.size()*slots);
        }
    }
    Result Find(const Maxwell& regs, uint64_t changes, bool full,
                Maxwell::PrimitiveTopology topology,
                Tegra::Engines::Maxwell3D::EngineHint hint, uint32_t features,
                const void* prefix, bool prefix_changed, uint64_t known_prefix=0) {
        // A known prefix id was assigned to these exact prefix words earlier;
        // ids are never reused, so it stands for them without hashing again.
        // Input traces keep hashing so their keys stay comparable.
        if(diagnostic_keys)known_prefix=0;
        if(known_prefix)key[Groups+2]=known_prefix;
        uint64_t remaining=(full?GuestPipelineState::All:changes&GuestPipelineState::All)|
                      (!known_prefix && (full || prefix_changed)?1U<<Groups:0U);
        while(remaining) {
            const size_t i=std::countr_zero(remaining);
            remaining&=remaining-1;
            if(storage->groups[i].current.empty())continue;
            key[i==Groups?Groups+2:i]=GroupId(i,&regs,prefix);
        }
        key[Groups]=static_cast<uint32_t>(topology)|(uint64_t{static_cast<uint32_t>(hint)}<<32);
        key[Groups+1]=features;
        if (diagnostic_keys) { diagnostic_key[Groups]=key[Groups]; diagnostic_key[Groups+1]=features; }
        return FindState();
    }
private:
    // Exact id of one group's current words (register values, or the key prefix).
    uint64_t GroupId(size_t i, const Maxwell* regs, const void* prefix) {
        Group& group=storage->groups[i];
        if(i==Groups)std::memcpy(group.current.data(),prefix,104*sizeof(uint32_t));
        else for(size_t word=0;word<group.methods.size();++word)
            group.current[word]=regs->reg_array[group.methods[word]];
        const uint64_t hash=Hash{}(group.current.data(),group.current.size()*sizeof(uint32_t));
        if (diagnostic_keys) diagnostic_key[i==Groups?Groups+2:i]=hash;
        const size_t slots=group.slots.size();
        const size_t set=hash & (group.next.size()-1), begin=set*Ways;
        size_t selected=slots;
        for(size_t way=0;way<Ways;++way) {
            const size_t index=begin+way;
            const RawSlot& slot=group.slots[index];
            if(slot.id && slot.hash==hash && std::equal(group.current.begin(),group.current.end(),
                group.values.begin()+index*group.current.size())) {
                selected=index;break;
            }
        }
        if(selected==slots) {
            selected=begin+group.next[set]++%Ways;
            if(++generation==0)throw std::runtime_error("Guest input cache generation exhausted");
            group.slots[selected]={hash,generation};
            std::copy(group.current.begin(),group.current.end(),group.values.begin()+selected*group.current.size());
        }
        return group.slots[selected].id;
    }
    // mixed: the group words are already 64-bit hashes, so a fold is enough to pick a set.
    Result FindState(bool mixed=false) {
        size_t set;
        if(mixed) {
            uint64_t fold=0;
            for(const uint64_t word:key)fold=std::rotl(fold,23)^word;
            set=((fold*0x9e3779b97f4a7c15ULL)>>32)%Sets;
        } else set=Hash{}(key.data(),sizeof(key))%Sets;
        const size_t begin=set*Ways;
        for(size_t way=0;way<Ways;++way) {
            State& state=storage->states[begin+way];
            if(state.valid && state.entry && state.key==key)return {&state,true};
        }
        State& state=storage->states[begin+storage->next[set]++%Ways];
        // Preserve projected until the caller supplies the replacement. This
        // permits reusing the previous projection for a prefix-only miss, even
        // when the replacement happens to evict that same State slot.
        state.valid=true;state.key=key;state.entry=nullptr;
        return {&state,false};
    }
public:
    // Index of a state returned by Find, below StateSlots.
    size_t SlotOf(const State* state) const noexcept {
        return static_cast<size_t>(state - storage->states.data());
    }
    // Recomputes the incremental group hashes the engine keeps in its dirty state.
    void RefreshHashes(const Maxwell& regs, Tegra::Engines::Maxwell3D::DirtyState& dirty, uint64_t groups) const noexcept {
        groups &= GuestPipelineState::All;
        while(groups) {
            const size_t i=std::countr_zero(groups);
            groups&=groups-1;
            uint64_t hash=0;
            for(const uint16_t method:storage->groups[i].methods)
                hash^=Tegra::Engines::Maxwell3D::DirtyState::ShaderProfileMix(method,regs.reg_array[method]);
            dirty.shader_profile_hashes[i]=hash;
        }
    }
    // Same lookup as Find, with the register groups identified by the engine's
    // incremental hashes instead of reading and hashing their words. Equal hashes
    // are trusted: a 64-bit collision can only skip one recording, never change one.
    Result FindHashed(const std::array<uint64_t,Tegra::Engines::Maxwell3D::DirtyState::ShaderProfileGroups>& hashes,
                      Maxwell::PrimitiveTopology topology,
                      Tegra::Engines::Maxwell3D::EngineHint hint, uint32_t features,
                      const void* prefix, bool prefix_changed, uint64_t known_prefix=0) {
        static_assert(Tegra::Engines::Maxwell3D::DirtyState::ShaderProfileGroups==Groups);
        std::copy(hashes.begin(),hashes.end(),key.begin());
        if(known_prefix)key[Groups+2]=known_prefix;
        else if(prefix_changed)key[Groups+2]=GroupId(Groups,nullptr,prefix);
        key[Groups]=static_cast<uint32_t>(topology)|(uint64_t{static_cast<uint32_t>(hint)}<<32);
        key[Groups+1]=features;
        return FindState(true);
    }
    // Id of the prefix words of the last Find; never zero after the first one.
    uint64_t PrefixId() const noexcept { return key[Groups+2]; }
    size_t StorageBytes() const noexcept {
        size_t bytes=sizeof(Storage);
        for(const Group& group:storage->groups)
            bytes+=group.methods.capacity()*sizeof(uint16_t)+(group.current.capacity()+group.values.capacity())*sizeof(uint32_t)+
                   group.slots.capacity()*sizeof(RawSlot)+group.next.capacity()*sizeof(uint8_t);
        return bytes;
    }
private:
    std::unique_ptr<Storage> storage;
    Key key{};
    Key diagnostic_key{};
    bool diagnostic_keys{};
    uint64_t generation{};
    static inline std::atomic<uint64_t> instances{};
};
} // namespace Vulkan
