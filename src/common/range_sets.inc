// SPDX-FileCopyrightText: 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include <boost/icl/interval.hpp>
#include <boost/icl/interval_base_set.hpp>
#include <boost/icl/interval_map.hpp>
#include <boost/icl/split_interval_map.hpp>
#include <boost/pool/pool.hpp>
#include <boost/pool/pool_alloc.hpp>
#include <boost/pool/poolfwd.hpp>

#include "common/range_sets.h"

namespace Common
{

namespace
{
template <class T>
using RangeSetsAllocator =
    boost::fast_pool_allocator<T, boost::default_user_allocator_new_delete,
                               boost::details::pool::default_mutex, 1024, 2048>;
}

// Sorted ranges that neither overlap nor touch, in small arrays: lookups are far more frequent
// than changes, and a change only moves the ranges of one array.
template <typename AddressType>
struct RangeSet<AddressType>::RangeSetImpl
{
    struct Range
    {
        AddressType lower;
        AddressType upper;
    };

    struct Chunk
    {
        // Never empty while it is in the list
        size_t count = 0;
        std::array<Range, 32> ranges;
    };

    struct Position
    {
        size_t chunk;
        size_t index;
    };

    bool IsEnd(Position position) const
    {
        return position.chunk == m_chunks.size();
    }

    Range & At(Position position)
    {
        return m_chunks[position.chunk]->ranges[position.index];
    }

    // The first range that ends at or after the address
    Position FirstEndingFrom(AddressType address) const
    {
        const auto chunk = std::partition_point(
            m_chunks.begin(), m_chunks.end(), [address](const std::unique_ptr<Chunk> & it) {
                return it->ranges[it->count - 1].upper < address;
            });
        if (chunk == m_chunks.end())
        {
            return {m_chunks.size(), 0};
        }
        const Range * const ranges = (*chunk)->ranges.data();
        const Range * const range =
            std::partition_point(ranges, ranges + (*chunk)->count,
                                 [address](const Range & it) { return it.upper < address; });
        return {static_cast<size_t>(chunk - m_chunks.begin()), static_cast<size_t>(range - ranges)};
    }

    void Insert(Position position, Range range)
    {
        if (IsEnd(position) && !m_chunks.empty())
        {
            position = {m_chunks.size() - 1, m_chunks.back()->count};
        }
        if (m_chunks.empty() || m_chunks[position.chunk]->count == m_chunks[position.chunk]->ranges.size())
        {
            std::unique_ptr<Chunk> added = m_spare ? std::move(m_spare) : std::make_unique<Chunk>();
            if (m_chunks.empty())
            {
                m_chunks.push_back(std::move(added));
            }
            else
            {
                // Move the second half to a new chunk, or nothing when adding at the end of this one
                Chunk & full = *m_chunks[position.chunk];
                const size_t kept = position.index == full.count ? full.count : full.count / 2;
                std::copy(full.ranges.begin() + kept, full.ranges.begin() + full.count,
                          added->ranges.begin());
                added->count = full.count - kept;
                full.count = kept;
                m_chunks.insert(m_chunks.begin() + position.chunk + 1, std::move(added));
                if (position.index > kept || kept == full.ranges.size())
                {
                    position = {position.chunk + 1, position.index - kept};
                }
            }
        }
        Chunk & chunk = *m_chunks[position.chunk];
        std::copy_backward(chunk.ranges.begin() + position.index, chunk.ranges.begin() + chunk.count,
                           chunk.ranges.begin() + chunk.count + 1);
        chunk.ranges[position.index] = range;
        ++chunk.count;
    }

    // Returns the position of the next range
    Position Erase(Position position)
    {
        Chunk & chunk = *m_chunks[position.chunk];
        std::copy(chunk.ranges.begin() + position.index + 1, chunk.ranges.begin() + chunk.count,
                  chunk.ranges.begin() + position.index);
        --chunk.count;
        if (chunk.count == 0)
        {
            m_spare = std::move(m_chunks[position.chunk]);
            m_chunks.erase(m_chunks.begin() + position.chunk);
            return {position.chunk, 0};
        }
        return position.index == chunk.count ? Position{position.chunk + 1, 0} : position;
    }

    void Add(AddressType base_address, size_t size)
    {
        const AddressType end_address = base_address + static_cast<AddressType>(size);
        if (end_address <= base_address)
        {
            return;
        }
        // Every range that overlaps or touches the new one joins it
        Position position = FirstEndingFrom(base_address);
        if (IsEnd(position) || At(position).lower > end_address)
        {
            Insert(position, {base_address, end_address});
            return;
        }
        const AddressType lower = std::min(At(position).lower, base_address);
        AddressType upper = std::max(At(position).upper, end_address);
        while (true)
        {
            const bool last = position.index + 1 == m_chunks[position.chunk]->count;
            const Position next = last ? Position{position.chunk + 1, 0}
                                       : Position{position.chunk, position.index + 1};
            if (IsEnd(next) || At(next).lower > end_address)
            {
                break;
            }
            upper = std::max(At(next).upper, end_address);
            position = Erase(position);
        }
        At(position) = {lower, upper};
    }

    void Subtract(AddressType base_address, size_t size)
    {
        const AddressType end_address = base_address + static_cast<AddressType>(size);
        if (end_address <= base_address)
        {
            return;
        }
        Position position = FirstEndingFrom(base_address + 1);
        while (!IsEnd(position) && At(position).lower < end_address)
        {
            Range & range = At(position);
            const AddressType upper = range.upper;
            if (range.lower < base_address)
            {
                range.upper = base_address;
                if (upper > end_address)
                {
                    // Cut in the middle of one range
                    Insert({position.chunk, position.index + 1}, {end_address, upper});
                    return;
                }
                position = FirstEndingFrom(base_address + 1);
            }
            else if (upper > end_address)
            {
                range.lower = end_address;
                return;
            }
            else
            {
                position = Erase(position);
            }
        }
    }

    void Clear()
    {
        if (!m_chunks.empty())
        {
            m_spare = std::move(m_chunks.front());
            m_spare->count = 0;
            m_chunks.clear();
        }
    }

    // The function must not change this set
    template <typename Func>
    void ForEach(Func && func) const
    {
        for (const std::unique_ptr<Chunk> & chunk : m_chunks)
        {
            for (size_t i = 0; i < chunk->count; ++i)
            {
                func(chunk->ranges[i].lower, chunk->ranges[i].upper);
            }
        }
    }

    // The function must not change this set
    template <typename Func>
    void ForEachInRange(AddressType base_addr, size_t size, Func && func) const
    {
        const AddressType end_address = base_addr + static_cast<AddressType>(size);
        if (end_address <= base_addr)
        {
            return;
        }
        Position position = FirstEndingFrom(base_addr + 1);
        for (; !IsEnd(position); position = {position.chunk + 1, 0})
        {
            const Chunk & chunk = *m_chunks[position.chunk];
            for (size_t i = position.index; i < chunk.count; ++i)
            {
                const Range & range = chunk.ranges[i];
                if (range.lower >= end_address)
                {
                    return;
                }
                func(std::max(range.lower, base_addr), std::min(range.upper, end_address));
            }
        }
    }

    std::vector<std::unique_ptr<Chunk>> m_chunks;
    // The last chunk removed: sets are often cleared and filled again
    std::unique_ptr<Chunk> m_spare;
};

template <typename AddressType>
struct OverlapRangeSet<AddressType>::OverlapRangeSetImpl
{
    using IntervalSet = boost::icl::split_interval_map<
        AddressType, int32_t, boost::icl::partial_enricher, std::less, boost::icl::inplace_plus,
        boost::icl::inter_section,
        ICL_INTERVAL_INSTANCE(ICL_INTERVAL_DEFAULT, AddressType, std::less), RangeSetsAllocator>;
    using IntervalType = typename IntervalSet::interval_type;

    OverlapRangeSetImpl() = default;
    ~OverlapRangeSetImpl() = default;

    void Add(AddressType base_address, size_t size)
    {
        AddressType end_address = base_address + static_cast<AddressType>(size);
        IntervalType interval{base_address, end_address};
        m_split_ranges_set += std::make_pair(interval, 1);
    }

    template <bool has_on_delete, typename Func>
    void Subtract(AddressType base_address, size_t size, int32_t amount,
                  [[maybe_unused]] Func && on_delete)
    {
        if (m_split_ranges_set.empty())
        {
            return;
        }
        AddressType end_address = base_address + static_cast<AddressType>(size);
        IntervalType interval{base_address, end_address};
        bool any_removals = false;
        m_split_ranges_set += std::make_pair(interval, -amount);
        do
        {
            any_removals = false;
            auto it = m_split_ranges_set.lower_bound(interval);
            if (it == m_split_ranges_set.end())
            {
                return;
            }
            auto end_it = m_split_ranges_set.upper_bound(interval);
            for (; it != end_it; it++)
            {
                if (it->second <= 0)
                {
                    if constexpr (has_on_delete)
                    {
                        if (it->second == 0)
                        {
                            on_delete(it->first.lower(), it->first.upper());
                        }
                    }
                    any_removals = true;
                    m_split_ranges_set.erase(it);
                    break;
                }
            }
        } while (any_removals);
    }

    template <typename Func>
    void ForEach(Func && func) const
    {
        if (m_split_ranges_set.empty())
        {
            return;
        }
        auto it = m_split_ranges_set.begin();
        auto end_it = m_split_ranges_set.end();
        for (; it != end_it; it++)
        {
            const AddressType inter_addr_end = it->first.upper();
            const AddressType inter_addr = it->first.lower();
            func(inter_addr, inter_addr_end, it->second);
        }
    }

    template <typename Func>
    void ForEachInRange(AddressType base_address, size_t size, Func && func) const
    {
        if (m_split_ranges_set.empty())
        {
            return;
        }
        const AddressType start_address = base_address;
        const AddressType end_address = start_address + size;
        const OverlapRangeSetImpl::IntervalType search_interval{start_address, end_address};
        auto it = m_split_ranges_set.lower_bound(search_interval);
        if (it == m_split_ranges_set.end())
        {
            return;
        }
        auto end_it = m_split_ranges_set.upper_bound(search_interval);
        for (; it != end_it; it++)
        {
            const IntervalType & inter = it->first;
            AddressType inter_addr_end = inter.upper();
            AddressType inter_addr = inter.lower();
            if (inter_addr_end > end_address)
            {
                inter_addr_end = end_address;
            }
            if (inter_addr < start_address)
            {
                inter_addr = start_address;
            }
            func(inter_addr, inter_addr_end, it->second);
        }
    }

    IntervalSet m_split_ranges_set;
};

template <typename AddressType>
RangeSet<AddressType>::RangeSet()
{
    m_impl = std::make_unique<RangeSet<AddressType>::RangeSetImpl>();
}

template <typename AddressType>
RangeSet<AddressType>::~RangeSet() = default;

template <typename AddressType>
RangeSet<AddressType>::RangeSet(RangeSet && other)
{
    m_impl = std::make_unique<RangeSet<AddressType>::RangeSetImpl>();
    // Callers keep adding to a set after moving it
    m_impl->m_chunks = std::exchange(other.m_impl->m_chunks, {});
}

template <typename AddressType>
RangeSet<AddressType> & RangeSet<AddressType>::operator=(RangeSet && other)
{
    if (this != &other)
    {
        m_impl->m_chunks = std::exchange(other.m_impl->m_chunks, {});
    }
    return *this;
}

template <typename AddressType>
void RangeSet<AddressType>::Add(AddressType base_address, size_t size)
{
    m_impl->Add(base_address, size);
}

template <typename AddressType>
void RangeSet<AddressType>::Subtract(AddressType base_address, size_t size)
{
    m_impl->Subtract(base_address, size);
}

template <typename AddressType>
void RangeSet<AddressType>::Clear()
{
    m_impl->Clear();
}

template <typename AddressType>
bool RangeSet<AddressType>::Empty() const
{
    return m_impl->m_chunks.empty();
}

template <typename AddressType>
template <typename Func>
void RangeSet<AddressType>::ForEach(Func && func) const
{
    m_impl->ForEach(std::move(func));
}

template <typename AddressType>
template <typename Func>
void RangeSet<AddressType>::ForEachInRange(AddressType base_address, size_t size,
                                           Func && func) const
{
    m_impl->ForEachInRange(base_address, size, std::move(func));
}

template <typename AddressType>
OverlapRangeSet<AddressType>::OverlapRangeSet()
{
    m_impl = std::make_unique<OverlapRangeSet<AddressType>::OverlapRangeSetImpl>();
}

template <typename AddressType>
OverlapRangeSet<AddressType>::~OverlapRangeSet() = default;

template <typename AddressType>
OverlapRangeSet<AddressType>::OverlapRangeSet(OverlapRangeSet && other)
{
    m_impl = std::make_unique<OverlapRangeSet<AddressType>::OverlapRangeSetImpl>();
    m_impl->m_split_ranges_set = std::move(other.m_impl->m_split_ranges_set);
}

template <typename AddressType>
OverlapRangeSet<AddressType> & OverlapRangeSet<AddressType>::operator=(OverlapRangeSet && other)
{
    m_impl->m_split_ranges_set = std::move(other.m_impl->m_split_ranges_set);
    return *this;
}

template <typename AddressType>
void OverlapRangeSet<AddressType>::Add(AddressType base_address, size_t size)
{
    m_impl->Add(base_address, size);
}

template <typename AddressType>
void OverlapRangeSet<AddressType>::Subtract(AddressType base_address, size_t size)
{
    m_impl->template Subtract<false>(base_address, size, 1, [](AddressType, AddressType) {});
}

template <typename AddressType>
template <typename Func>
void OverlapRangeSet<AddressType>::Subtract(AddressType base_address, size_t size,
                                            Func && on_delete)
{
    m_impl->template Subtract<true, Func>(base_address, size, 1, std::move(on_delete));
}

template <typename AddressType>
void OverlapRangeSet<AddressType>::DeleteAll(AddressType base_address, size_t size)
{
    m_impl->template Subtract<false>(base_address, size, std::numeric_limits<int32_t>::max(),
                                     [](AddressType, AddressType) {});
}

template <typename AddressType>
void OverlapRangeSet<AddressType>::Clear()
{
    m_impl->m_split_ranges_set.clear();
}

template <typename AddressType>
bool OverlapRangeSet<AddressType>::Empty() const
{
    return m_impl->m_split_ranges_set.empty();
}

template <typename AddressType>
template <typename Func>
void OverlapRangeSet<AddressType>::ForEach(Func && func) const
{
    m_impl->ForEach(func);
}

template <typename AddressType>
template <typename Func>
void OverlapRangeSet<AddressType>::ForEachInRange(AddressType base_address, size_t size,
                                                  Func && func) const
{
    m_impl->ForEachInRange(base_address, size, std::move(func));
}

} // namespace Common
