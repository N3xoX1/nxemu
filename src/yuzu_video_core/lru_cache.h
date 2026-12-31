// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <deque>
#include <memory>
#include <type_traits>

#include <cstdint>

namespace Common {

template <class Traits, size_t ScanCount = 0>
class LeastRecentlyUsedCache {
    using ObjectType = typename Traits::ObjectType;
    using TickType = typename Traits::TickType;

    struct Item {
        ObjectType obj;
        TickType tick;
        Item* next{};
        Item* prev{};
    };

public:
    LeastRecentlyUsedCache() : first_item{}, last_item{} {}
    ~LeastRecentlyUsedCache() = default;

    size_t Insert(ObjectType obj, TickType tick) {
        const auto new_id = Build();
        auto& item = item_pool[new_id];
        item.obj = obj;
        item.tick = tick;
        Attach(item);
        return new_id;
    }

    [[nodiscard]] TickType GetTick(size_t id) const {
        return item_pool[id].tick;
    }

    void Touch(size_t id, TickType tick) {
        auto& item = item_pool[id];
        if (item.tick >= tick) {
            return;
        }
        item.tick = tick;
        if (&item == last_item) {
            return;
        }
        Detach(item);
        Attach(item);
    }

    void Free(size_t id) {
        auto& item = item_pool[id];
        Detach(item);
        item.prev = nullptr;
        item.next = nullptr;
        free_items.push_back(id);
    }

    template <typename Func>
    void ForEachItemBelow(TickType tick, Func&& func) {
        VisitBelow(first_item, tick, func);
    }

    // The visitor returns true *before* processing an entry it has no
    // budget for. That entry starts the next pass. Processed entries may
    // be freed in the visitor. Exhausting the eligible list resets the scan.
    template <size_t Pass, typename Func>
    void ScanBelow(TickType tick, Func&& func) {
        static_assert(Pass < ScanCount);
        static_assert(std::is_same_v<std::invoke_result_t<Func&, ObjectType>, bool>);
        Item*& cursor = cursors[Pass];
        Item* start = cursor && cursor->tick <= tick ? cursor : first_item;
        cursor = VisitBelow(start, tick, func);
    }

private:
    template <typename Func>
    static Item* VisitBelow(Item* iterator, TickType tick, Func& func) {
        static constexpr bool RETURNS_BOOL =
            std::is_same_v<std::invoke_result_t<Func&, ObjectType>, bool>;
        while (iterator) {
            if (static_cast<int64_t>(tick) - static_cast<int64_t>(iterator->tick) < 0) {
                break;
            }
            Item* next = iterator->next;
            if constexpr (RETURNS_BOOL) {
                if (func(iterator->obj)) {
                    return iterator;
                }
            } else {
                func(iterator->obj);
            }
            iterator = next;
        }
        return nullptr;
    }

    size_t Build() {
        if (free_items.empty()) {
            const size_t item_id = item_pool.size();
            auto& item = item_pool.emplace_back();
            item.next = nullptr;
            item.prev = nullptr;
            return item_id;
        }
        const size_t item_id = free_items.front();
        free_items.pop_front();
        auto& item = item_pool[item_id];
        item.next = nullptr;
        item.prev = nullptr;
        return item_id;
    }

    void Attach(Item& item) {
        if (!first_item) {
            first_item = &item;
        }
        if (!last_item) {
            last_item = &item;
        } else {
            item.prev = last_item;
            last_item->next = &item;
            item.next = nullptr;
            last_item = &item;
        }
    }

    void Detach(Item& item) {
        // A touched entry moves to the tail. A freed slot may be reused
        // immediately. In either case continue at its original successor.
        for (Item*& cursor : cursors) {
            if (cursor == &item) {
                cursor = item.next;
            }
        }
        if (item.prev) {
            item.prev->next = item.next;
        }
        if (item.next) {
            item.next->prev = item.prev;
        }
        if (&item == first_item) {
            first_item = item.next;
            if (first_item) {
                first_item->prev = nullptr;
            }
        }
        if (&item == last_item) {
            last_item = item.prev;
            if (last_item) {
                last_item->next = nullptr;
            }
        }
    }

    std::deque<Item> item_pool;
    std::deque<size_t> free_items;
    std::array<Item*, ScanCount> cursors{};
    Item* first_item{};
    Item* last_item{};
};

} // namespace Common
