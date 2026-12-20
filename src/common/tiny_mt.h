// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "common/alignment.h"

namespace Common
{

// Implementation of TinyMT (mersenne twister RNG).
// Like Nintendo, we will use the sample parameters.
class TinyMT
{
public:
    static constexpr std::size_t NumStateWords = 4;

    struct State
    {
        std::array<uint32_t, NumStateWords> data{};
    };

private:
    static constexpr uint32_t ParamMat1 = 0x8F7011EE;
    static constexpr uint32_t ParamMat2 = 0xFC78FF1F;
    static constexpr uint32_t ParamTmat = 0x3793FDFF;

    static constexpr uint32_t ParamMult = 0x6C078965;
    static constexpr uint32_t ParamPlus = 0x0019660D;
    static constexpr uint32_t ParamXor = 0x5D588B65;

    static constexpr uint32_t TopBitmask = 0x7FFFFFFF;

    static constexpr int MinimumInitIterations = 8;
    static constexpr int NumDiscardedInitOutputs = 8;

    static constexpr uint32_t XorByShifted27(uint32_t value)
    {
        return value ^ (value >> 27);
    }

    static constexpr uint32_t XorByShifted30(uint32_t value)
    {
        return value ^ (value >> 30);
    }

private:
    State state{};

private:
    // Internal API.
    void FinalizeInitialization()
    {
        const uint32_t state0 = this->state.data[0] & TopBitmask;
        const uint32_t state1 = this->state.data[1];
        const uint32_t state2 = this->state.data[2];
        const uint32_t state3 = this->state.data[3];

        if (state0 == 0 && state1 == 0 && state2 == 0 && state3 == 0)
        {
            this->state.data[0] = 'T';
            this->state.data[1] = 'I';
            this->state.data[2] = 'N';
            this->state.data[3] = 'Y';
        }

        for (int i = 0; i < NumDiscardedInitOutputs; i++)
        {
            this->GenerateRandomU32();
        }
    }

    uint32_t GenerateRandomU24()
    {
        return (this->GenerateRandomU32() >> 8);
    }

    static void GenerateInitialValuePlus(TinyMT::State * state, int index, uint32_t value)
    {
        uint32_t & state0 = state->data[(index + 0) % NumStateWords];
        uint32_t & state1 = state->data[(index + 1) % NumStateWords];
        uint32_t & state2 = state->data[(index + 2) % NumStateWords];
        uint32_t & state3 = state->data[(index + 3) % NumStateWords];

        const uint32_t x = XorByShifted27(state0 ^ state1 ^ state3) * ParamPlus;
        const uint32_t y = x + index + value;

        state0 = y;
        state1 += x;
        state2 += y;
    }

    static void GenerateInitialValueXor(TinyMT::State * state, int index)
    {
        uint32_t & state0 = state->data[(index + 0) % NumStateWords];
        uint32_t & state1 = state->data[(index + 1) % NumStateWords];
        uint32_t & state2 = state->data[(index + 2) % NumStateWords];
        uint32_t & state3 = state->data[(index + 3) % NumStateWords];

        const uint32_t x = XorByShifted27(state0 + state1 + state3) * ParamXor;
        const uint32_t y = x - index;

        state0 = y;
        state1 ^= x;
        state2 ^= y;
    }

public:
    constexpr TinyMT() = default;

    // Public API.

    // Initialization.
    void Initialize(uint32_t seed)
    {
        this->state.data[0] = seed;
        this->state.data[1] = ParamMat1;
        this->state.data[2] = ParamMat2;
        this->state.data[3] = ParamTmat;

        for (int i = 1; i < MinimumInitIterations; i++)
        {
            const uint32_t mixed = XorByShifted30(this->state.data[(i - 1) % NumStateWords]);
            this->state.data[i % NumStateWords] ^= mixed * ParamMult + i;
        }

        this->FinalizeInitialization();
    }

    void Initialize(const uint32_t * seed, int seed_count)
    {
        this->state.data[0] = 0;
        this->state.data[1] = ParamMat1;
        this->state.data[2] = ParamMat2;
        this->state.data[3] = ParamTmat;

        {
            const int num_init_iterations = std::max(seed_count + 1, MinimumInitIterations) - 1;

            GenerateInitialValuePlus(&this->state, 0, seed_count);

            for (int i = 0; i < num_init_iterations; i++)
            {
                GenerateInitialValuePlus(&this->state, (i + 1) % NumStateWords,
                                         (i < seed_count) ? seed[i] : 0);
            }

            for (int i = 0; i < static_cast<int>(NumStateWords); i++)
            {
                GenerateInitialValueXor(&this->state,
                                        (i + 1 + num_init_iterations) % NumStateWords);
            }
        }

        this->FinalizeInitialization();
    }

    // State management.
    void GetState(TinyMT::State & out) const
    {
        out.data = this->state.data;
    }

    void SetState(const TinyMT::State & state_)
    {
        this->state.data = state_.data;
    }

    // Random generation.
    void GenerateRandomBytes(void * dst, std::size_t size)
    {
        const uintptr_t start = reinterpret_cast<uintptr_t>(dst);
        const uintptr_t end = start + size;
        const uintptr_t aligned_start = Common::AlignUp(start, 4);
        const uintptr_t aligned_end = Common::AlignDown(end, 4);

        // Make sure we're aligned.
        if (start < aligned_start)
        {
            const uint32_t rnd = this->GenerateRandomU32();
            std::memcpy(dst, &rnd, aligned_start - start);
        }

        // Write as many aligned u32s as we can.
        {
            uint32_t * cur_dst = reinterpret_cast<uint32_t *>(aligned_start);
            uint32_t * const end_dst = reinterpret_cast<uint32_t *>(aligned_end);

            while (cur_dst < end_dst)
            {
                *(cur_dst++) = this->GenerateRandomU32();
            }
        }

        // Handle any leftover unaligned data.
        if (aligned_end < end)
        {
            const uint32_t rnd = this->GenerateRandomU32();
            std::memcpy(reinterpret_cast<void *>(aligned_end), &rnd, end - aligned_end);
        }
    }

    uint32_t GenerateRandomU32()
    {
        // Advance state.
        const uint32_t x0 =
            (this->state.data[0] & TopBitmask) ^ this->state.data[1] ^ this->state.data[2];
        const uint32_t y0 = this->state.data[3];
        const uint32_t x1 = x0 ^ (x0 << 1);
        const uint32_t y1 = y0 ^ (y0 >> 1) ^ x1;

        const uint32_t state0 = this->state.data[1];
        uint32_t state1 = this->state.data[2];
        uint32_t state2 = x1 ^ (y1 << 10);
        const uint32_t state3 = y1;

        if ((y1 & 1) != 0)
        {
            state1 ^= ParamMat1;
            state2 ^= ParamMat2;
        }

        this->state.data[0] = state0;
        this->state.data[1] = state1;
        this->state.data[2] = state2;
        this->state.data[3] = state3;

        // Temper.
        const uint32_t t1 = state0 + (state2 >> 8);
        uint32_t t0 = state3 ^ t1;

        if ((t1 & 1) != 0)
        {
            t0 ^= ParamTmat;
        }

        return t0;
    }

    uint64_t GenerateRandomU64()
    {
        const uint32_t lo = this->GenerateRandomU32();
        const uint32_t hi = this->GenerateRandomU32();
        return (uint64_t{hi} << 32) | uint64_t{lo};
    }

    float GenerateRandomF32()
    {
        // Floats have 24 bits of mantissa.
        constexpr uint32_t MantissaBits = 24;
        return static_cast<float>(GenerateRandomU24()) * (1.0f / (1U << MantissaBits));
    }

    double GenerateRandomF64()
    {
        // Doubles have 53 bits of mantissa.
        // The smart way to generate 53 bits of random would be to use 32 bits
        // from the first rnd32() call, and then 21 from the second.
        // Nintendo does not. They use (32 - 5) = 27 bits from the first rnd32()
        // call, and (32 - 6) bits from the second. We'll do what they do, but
        // There's not a clear reason why.
        constexpr uint32_t MantissaBits = 53;
        constexpr uint32_t Shift1st = (64 - MantissaBits) / 2;
        constexpr uint32_t Shift2nd = (64 - MantissaBits) - Shift1st;

        const uint32_t first = (this->GenerateRandomU32() >> Shift1st);
        const uint32_t second = (this->GenerateRandomU32() >> Shift2nd);

        return (1.0 * first * (uint64_t{1} << (32 - Shift2nd)) + second) *
               (1.0 / (uint64_t{1} << MantissaBits));
    }
};

} // namespace Common
