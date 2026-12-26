// SPDX-License-Identifier: GPL-2.0-or-later
// Written from the LZMA specification, which Igor Pavlov placed in the public domain. The output is
// the dictionary: all of it stays in memory.
#include "yuzu_video_core/shader_profile_lzma.h"
#include "yuzu_video_core/shader_profile_bytes.h"
#include "yuzu_video_core/shader_profile_resources.h"
#include <algorithm>
#include <array>
#include <vector>

namespace VideoCommon::ShaderProfile
{
namespace
{
constexpr uint32_t ProbabilityBits = 11, AdaptShift = 5, Top = 1U << 24;
constexpr size_t MinMatch = 2, PositionStates = 16;
using Probability = uint16_t;
constexpr Probability Even = 1U << (ProbabilityBits - 1);

template <size_t Bits>
struct Tree
{
    std::array<Probability, size_t{1} << Bits> nodes;
    Tree() { nodes.fill(Even); }
};

class RangeDecoder
{
public:
    explicit RangeDecoder(std::string_view data) :
        at(reinterpret_cast<const uint8_t *>(data.data())), end(at + data.size())
    {
        if (Next() != 0) throw BadData("bad LZMA stream");
        for (int i = 0; i < 4; ++i) code = code << 8 | Next();
    }
    uint32_t Bit(Probability & probability)
    {
        const uint32_t bound = (range >> ProbabilityBits) * probability;
        uint32_t bit;
        if (code < bound)
        {
            range = bound;
            probability = static_cast<Probability>(probability + (((1U << ProbabilityBits) - probability) >> AdaptShift));
            bit = 0;
        }
        else
        {
            range -= bound;
            code -= bound;
            probability = static_cast<Probability>(probability - (probability >> AdaptShift));
            bit = 1;
        }
        Normalize();
        return bit;
    }
    uint32_t Direct(uint32_t count)
    {
        uint32_t value{};
        for (; count; --count)
        {
            range >>= 1;
            const uint32_t bit = code >= range;
            if (bit) code -= range;
            value = value << 1 | bit;
            Normalize();
        }
        return value;
    }
    template <size_t Bits>
    uint32_t Read(Tree<Bits> & tree)
    {
        uint32_t node = 1;
        for (size_t i = 0; i < Bits; ++i) node = node << 1 | Bit(tree.nodes[node]);
        return node - (1U << Bits);
    }
    // Lowest bit first; the nodes start at nodes[1].
    uint32_t ReadReverse(Probability * nodes, uint32_t bits)
    {
        uint32_t node = 1, value{};
        for (uint32_t i = 0; i < bits; ++i)
        {
            const uint32_t bit = Bit(nodes[node]);
            node = node << 1 | bit;
            value |= bit << i;
        }
        return value;
    }

private:
    uint32_t Next()
    {
        if (at == end) throw BadData("truncated LZMA stream");
        return *at++;
    }
    void Normalize()
    {
        if (range >= Top) return;
        range <<= 8;
        code = code << 8 | Next();
    }
    const uint8_t * at;
    const uint8_t * end;
    uint32_t range = 0xffffffff, code{};
};

struct LengthDecoder
{
    std::array<Probability, 2> choice{Even, Even};
    std::array<Tree<3>, PositionStates> low, middle;
    Tree<8> high;
    size_t Read(RangeDecoder & in, size_t position)
    {
        if (!in.Bit(choice[0])) return in.Read(low[position]);
        if (!in.Bit(choice[1])) return size_t{8} + in.Read(middle[position]);
        return size_t{16} + in.Read(high);
    }
};
} // namespace

std::string DecodeLzma(std::string_view data, size_t size)
{
    constexpr size_t States = 12, FirstMatchState = 7;
    constexpr uint32_t DistanceSlots = 64, FirstModelSlot = 4, EndModelSlot = 14, AlignBits = 4;
    if (size > MaxDecodedResource) throw BadData("LZMA output too large");
    const uint32_t properties = Load<uint8_t>(data, 0);
    if (properties >= 9 * 5 * 5) throw BadData("bad LZMA properties");
    const uint32_t context_bits = properties % 9, literal_position_bits = properties / 9 % 5, position_bits = properties / 45;
    const size_t position_mask = (size_t{1} << position_bits) - 1, literal_mask = (size_t{1} << literal_position_bits) - 1;
    const uint32_t dictionary = std::max<uint32_t>(Load<uint32_t>(data, 1), 4096);
    RangeDecoder in(data.substr(5));

    std::vector<Probability> literals(size_t{0x300} << (context_bits + literal_position_bits), Even);
    std::array<std::array<Probability, PositionStates>, States> is_match, is_repeat0_long;
    for (std::array<Probability, PositionStates> & row : is_match) row.fill(Even);
    for (std::array<Probability, PositionStates> & row : is_repeat0_long) row.fill(Even);
    std::array<Probability, States> is_repeat, is_repeat0, is_repeat1, is_repeat2;
    for (std::array<Probability, States> * row : {&is_repeat, &is_repeat0, &is_repeat1, &is_repeat2}) row->fill(Even);
    std::array<Tree<6>, 4> slots;
    std::array<Probability, 1 + (1 << (EndModelSlot / 2)) - EndModelSlot> middle_bits;
    middle_bits.fill(Even);
    Tree<AlignBits> align;
    LengthDecoder match_length, repeat_length;
    static_assert(DistanceSlots == 1U << 6);

    std::string out(size, '\0');
    size_t done{}, state{};
    std::array<uint32_t, 4> distances{}; // of the last matches, less one
    while (done < size)
    {
        const size_t position = done & position_mask;
        if (!in.Bit(is_match[state][position]))
        {
            const uint32_t previous = done ? static_cast<uint8_t>(out[done - 1]) : 0;
            Probability * const nodes = literals.data() + size_t{0x300} * (((done & literal_mask) << context_bits) + (previous >> (8 - context_bits)));
            uint32_t symbol = 1;
            if (state >= FirstMatchState)
            {
                // The byte the last match would have given next guides the first bits.
                uint32_t guide = static_cast<uint8_t>(out[done - distances[0] - 1]);
                while (symbol < 0x100)
                {
                    const uint32_t expected = guide >> 7 & 1;
                    guide <<= 1;
                    const uint32_t bit = in.Bit(nodes[((1 + expected) << 8) + symbol]);
                    symbol = symbol << 1 | bit;
                    if (bit != expected) break;
                }
            }
            while (symbol < 0x100) symbol = symbol << 1 | in.Bit(nodes[symbol]);
            out[done++] = static_cast<char>(symbol);
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            continue;
        }
        size_t length;
        if (in.Bit(is_repeat[state]))
        {
            if (done == 0) throw BadData("bad LZMA match");
            if (!in.Bit(is_repeat0[state]))
            {
                if (!in.Bit(is_repeat0_long[state][position]))
                {
                    if (distances[0] >= done) throw BadData("bad LZMA match");
                    out[done] = out[done - distances[0] - 1];
                    ++done;
                    state = state < FirstMatchState ? 9 : 11;
                    continue;
                }
            }
            else
            {
                const size_t which = !in.Bit(is_repeat1[state]) ? 1 : !in.Bit(is_repeat2[state]) ? 2 : 3;
                std::rotate(distances.begin(), distances.begin() + which, distances.begin() + which + 1);
            }
            length = repeat_length.Read(in, position);
            state = state < FirstMatchState ? 8 : 11;
        }
        else
        {
            length = match_length.Read(in, position);
            state = state < FirstMatchState ? 7 : 10;
            const uint32_t slot = in.Read(slots[std::min<size_t>(length, 3)]);
            uint32_t distance = slot;
            if (slot >= FirstModelSlot)
            {
                const uint32_t bits = (slot >> 1) - 1;
                distance = (2 | (slot & 1)) << bits;
                if (slot < EndModelSlot)
                    distance += in.ReadReverse(middle_bits.data() + distance - slot, bits);
                else
                {
                    distance += in.Direct(bits - AlignBits) << AlignBits;
                    distance += in.ReadReverse(align.nodes.data(), AlignBits);
                }
            }
            if (distance == 0xffffffff) throw BadData("LZMA stream ends early");
            distances = {distance, distances[0], distances[1], distances[2]};
        }
        if (distances[0] >= done || distances[0] >= dictionary) throw BadData("bad LZMA match");
        // The size is the caller's: a longer last match is cut.
        length = std::min(length + MinMatch, size - done);
        CopyMatch(out, done, size_t{distances[0]} + 1, length);
    }
    return out;
}
} // namespace VideoCommon::ShaderProfile
