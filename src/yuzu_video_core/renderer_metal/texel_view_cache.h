// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <utility>
#include <vector>

#include "yuzu_video_core/texel_view_key.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__)
#include <emmintrin.h>
#endif

namespace Metal {

// Keep resident texture objects in stable slots on hits. A nonzero byte
// filters candidates, never decides equality. Zero denotes an unused slot.
template <class Texture>
class TexelViewCache {
    using Key = VideoCommon::TexelViewKey;
    struct Entry : Key {
        Texture texture;
        uint64_t last_use;
    };
    static constexpr size_t Limit = 64;

    static uint8_t Tag(const Key& key) noexcept { return static_cast<uint8_t>(key.Hash() | 1); }

public:
    Texture* Find(const Key& key) noexcept {
        if (entries.empty()) return nullptr;
        if (entries[recent] == key) return &entries[recent].texture;
        const uint8_t tag = Tag(key);
        for (size_t i = 0; i < entries.size(); i += 16) {
#if defined(__aarch64__)
            const uint8x16_t eq = vceqq_u8(vld1q_u8(tags.data() + i), vdupq_n_u8(tag));
            // Narrow adjacent comparisons to two nibbles per byte.
            uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
            constexpr size_t bits = 4;
#elif defined(__x86_64__)
            const __m128i group = _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags.data() + i));
            uint64_t mask = _mm_movemask_epi8(_mm_cmpeq_epi8(group, _mm_set1_epi8(static_cast<char>(tag))));
            constexpr size_t bits = 1;
#else
            uint64_t mask = 0;
            for (size_t j = 0; j < 16; ++j) mask |= uint64_t{tags[i + j] == tag} << j;
            constexpr size_t bits = 1;
#endif
            while (mask) {
                const size_t j = std::countr_zero(mask) / bits;
                Entry& candidate = entries[i + j];
                if (candidate == key) {
                    recent = i + j;
                    candidate.last_use = ++clock;
                    return &candidate.texture;
                }
                mask &= ~(((uint64_t{1} << bits) - 1) << (j * bits));
            }
        }
        return nullptr;
    }

    template <class Retire>
    Texture& Insert(const Key& key, Texture texture, Retire retire) {
        if (entries.size() == Limit) {
            const typename std::vector<Entry>::iterator oldest = std::min_element(entries.begin(), entries.end(),
                [](const Entry& a, const Entry& b) { return a.last_use < b.last_use; });
            retire(oldest->texture);
            recent = oldest - entries.begin();
            *oldest = Entry{key, std::move(texture), ++clock};
        } else {
            entries.push_back(Entry{key, std::move(texture), ++clock});
            recent = entries.size() - 1;
        }
        tags[recent] = Tag(key);
        return entries[recent].texture;
    }

    template <class Retire>
    void RetireAll(Retire retire) {
        for (Entry& entry : entries) retire(entry.texture);
        entries.clear();
        tags.fill(0);
    }

private:
    std::array<uint8_t, Limit> tags{};
    std::vector<Entry> entries;
    uint64_t clock{};
    size_t recent{};
};

} // namespace Metal
