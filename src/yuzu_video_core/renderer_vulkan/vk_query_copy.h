// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <map>
#include <span>
#include <utility>
#include <vector>
#include <vulkan/vulkan_core.h>

namespace Vulkan {

/// Group of device pages a query write goes to. A group that already contains the page wins over
/// one that the page would extend, even when it comes later: extending the first adjacent group
/// could make it overlap a later group and split writes to one page across two copy lists.
/// A write that crosses a page boundary can reach two groups: they are merged into one, and the
/// group indices already handed out in redirect follow.
template <typename Address>
size_t FindOrExtendQueryPageGroup(std::vector<std::pair<Address, Address>>& groups, Address base,
                                  Address base_end, std::vector<size_t>& redirect) {
    for (size_t i = 0; i < groups.size(); ++i) {
        if (base < groups[i].second && groups[i].first < base_end) {
            if (groups[i].first <= base && base_end <= groups[i].second) {
                return i;
            }
            groups[i].first = (std::min)(groups[i].first, base);
            groups[i].second = (std::max)(groups[i].second, base_end);
            for (size_t j = 0; j < groups.size();) {
                if (j == i || groups[j].second <= groups[i].first ||
                    groups[i].second <= groups[j].first) {
                    ++j;
                    continue;
                }
                groups[i].first = (std::min)(groups[i].first, groups[j].first);
                groups[i].second = (std::max)(groups[i].second, groups[j].second);
                groups.erase(groups.begin() + static_cast<std::ptrdiff_t>(j));
                for (size_t& index : redirect) {
                    index = index == j ? i : (index > j ? index - 1 : index);
                }
                i = i > j ? i - 1 : i;
                j = 0;
            }
            return i;
        }
    }
    for (size_t i = 0; i < groups.size(); ++i) {
        std::pair<Address, Address>& range = groups[i];
        if (range.first == base_end) {
            range.first = base;
            return i;
        }
        if (range.second == base) {
            range.second = base_end;
            return i;
        }
    }
    groups.emplace_back(base, base_end);
    return groups.size() - 1;
}

/// Pending query writes are ordered. Keeps the last writer of each byte, since the regions of a
/// single vkCmdCopyBuffer must not overlap.
inline std::vector<VkBufferCopy> NonOverlappingQueryCopies(std::span<const VkBufferCopy> copies) {
    std::map<VkDeviceSize, VkDeviceSize> covered;
    std::vector<VkBufferCopy> result;
    result.reserve(copies.size());
    for (std::span<const VkBufferCopy>::reverse_iterator copy = copies.rbegin(); copy != copies.rend(); ++copy) {
        const VkDeviceSize end = copy->dstOffset + copy->size;
        VkDeviceSize cursor = copy->dstOffset;
        std::map<VkDeviceSize, VkDeviceSize>::iterator next = covered.lower_bound(cursor);
        if (next != covered.begin() && std::prev(next)->second > cursor) {
            --next;
        }
        const auto append = [&](VkDeviceSize begin, VkDeviceSize finish) {
            if (begin < finish) {
                result.push_back({copy->srcOffset + begin - copy->dstOffset, begin, finish - begin});
            }
        };
        for (; next != covered.end() && next->first < end; ++next) {
            append(cursor, std::min(end, next->first));
            cursor = std::max(cursor, next->second);
        }
        append(cursor, end);

        VkDeviceSize begin = copy->dstOffset;
        VkDeviceSize finish = end;
        next = covered.lower_bound(begin);
        if (next != covered.begin() && std::prev(next)->second >= begin) {
            --next;
        }
        while (next != covered.end() && next->first <= finish) {
            begin = std::min(begin, next->first);
            finish = std::max(finish, next->second);
            next = covered.erase(next);
        }
        covered.emplace_hint(next, begin, finish);
    }
    return result;
}

} // namespace Vulkan
