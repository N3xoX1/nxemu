/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <vector>

#include <boost/icl/interval_set.hpp>
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>

#include "dynarmic/ir/location_descriptor.h"

namespace Dynarmic::Backend {

/// Guest code ranges of the compiled blocks, bucketed by 4 KiB page so that adding a block and
/// invalidating a small range (IC IVAU, a patched page) cost only the pages they touch.
template<typename ProgramCounterType>
class BlockRangeInformation {
public:
    void AddRange(boost::icl::discrete_interval<ProgramCounterType> range, IR::LocationDescriptor location);
    void ClearCache();
    tsl::robin_set<IR::LocationDescriptor> InvalidateRanges(const boost::icl::interval_set<ProgramCounterType>& ranges);

private:
    using P = ProgramCounterType;
    static constexpr unsigned PageBits = 12;
    /// Ranges over more pages than this are kept in one list instead of in every page
    static constexpr P MaxPagesPerRange = 16;

    struct Range {
        P first;
        P last;
        IR::LocationDescriptor location;
    };

    /// Removes from the pages of [first, last] the ranges of a location that was invalidated
    void ErasePages(P first, P last, IR::LocationDescriptor location, P skip_page);

    tsl::robin_map<P, std::vector<Range>> page_buckets;
    std::vector<Range> large_ranges;
};

}  // namespace Dynarmic::Backend
