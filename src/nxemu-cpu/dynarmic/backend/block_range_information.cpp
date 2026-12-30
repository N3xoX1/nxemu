/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/block_range_information.h"

#include <algorithm>

#include <mcl/stdint.hpp>

namespace Dynarmic::Backend {

template<typename ProgramCounterType>
void BlockRangeInformation<ProgramCounterType>::AddRange(boost::icl::discrete_interval<ProgramCounterType> range, IR::LocationDescriptor location) {
    if (boost::icl::is_empty(range)) {
        return;
    }
    const P first = boost::icl::first(range);
    const P last = boost::icl::last(range);
    const P first_page = first >> PageBits;
    const P last_page = last >> PageBits;
    const Range entry{first, last, location};
    if (last_page - first_page >= MaxPagesPerRange) {
        large_ranges.push_back(entry);
        return;
    }
    for (P page = first_page;; ++page) {
        page_buckets[page].push_back(entry);
        if (page == last_page) {
            break;
        }
    }
}

template<typename ProgramCounterType>
void BlockRangeInformation<ProgramCounterType>::ClearCache() {
    tsl::robin_map<P, std::vector<Range>>{}.swap(page_buckets);
    std::vector<Range>{}.swap(large_ranges);
}

template<typename ProgramCounterType>
void BlockRangeInformation<ProgramCounterType>::ErasePages(P first, P last, IR::LocationDescriptor location, P skip_page) {
    const P last_page = last >> PageBits;
    for (P page = first >> PageBits;; ++page) {
        if (page != skip_page) {
            if (const typename tsl::robin_map<P, std::vector<Range>>::iterator it = page_buckets.find(page); it != page_buckets.end()) {
                std::vector<Range>& bucket = it.value();
                // A descriptor may also have an independent registration in this bucket.
                std::erase_if(bucket, [&](const Range& entry) {
                    return entry.location == location && entry.first == first && entry.last == last;
                });
                if (bucket.empty()) {
                    page_buckets.erase(it);
                }
            }
        }
        if (page == last_page) {
            break;
        }
    }
}

template<typename ProgramCounterType>
tsl::robin_set<IR::LocationDescriptor> BlockRangeInformation<ProgramCounterType>::InvalidateRanges(const boost::icl::interval_set<ProgramCounterType>& ranges) {
    tsl::robin_set<IR::LocationDescriptor> erase_locations;
    // Ranges found in one page that also sit in other pages
    std::vector<std::pair<Range, P>> spanning;
    for (const typename boost::icl::interval_set<P>::interval_type& interval : ranges) {
        if (boost::icl::is_empty(interval)) {
            continue;
        }
        const P first = boost::icl::first(interval);
        const P last = boost::icl::last(interval);
        const auto hits = [&](const Range& entry) {
            if (entry.first <= last && first <= entry.last) {
                erase_locations.insert(entry.location);
                return true;
            }
            return false;
        };
        const P first_page = first >> PageBits;
        const P last_page = last >> PageBits;
        const auto scan_bucket = [&](P page, std::vector<Range>& bucket) {
            std::erase_if(bucket, [&](const Range& entry) {
                if (!hits(entry)) {
                    return false;
                }
                if ((entry.first >> PageBits) != (entry.last >> PageBits)) {
                    spanning.emplace_back(entry, page);
                }
                return true;
            });
        };
        if (last_page - first_page < page_buckets.size()) {
            for (P page = first_page;; ++page) {
                if (const typename tsl::robin_map<P, std::vector<Range>>::iterator it = page_buckets.find(page); it != page_buckets.end()) {
                    scan_bucket(page, it.value());
                    if (it->second.empty()) {
                        page_buckets.erase(it);
                    }
                }
                if (page == last_page) {
                    break;
                }
            }
        } else {
            // A range wider than the number of pages in use: walk the buckets instead
            for (typename tsl::robin_map<P, std::vector<Range>>::iterator it = page_buckets.begin(); it != page_buckets.end();) {
                if (it->first >= first_page && it->first <= last_page) {
                    scan_bucket(it->first, it.value());
                }
                if (it->second.empty()) {
                    it = page_buckets.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (!large_ranges.empty()) {
            std::erase_if(large_ranges, hits);
        }
    }
    for (const auto& [entry, page] : spanning) {
        ErasePages(entry.first, entry.last, entry.location, page);
    }
    return erase_locations;
}

template class BlockRangeInformation<u32>;
template class BlockRangeInformation<u64>;

}  // namespace Dynarmic::Backend
