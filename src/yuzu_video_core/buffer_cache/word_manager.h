// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <span>
#include <utility>

#include "common/alignment.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_video_core/address_types.h"
#include <array>
#include <cstdint>
#include "common/div_ceil.h"

namespace VideoCommon {

constexpr uint64_t PAGES_PER_WORD = 64;
constexpr uint64_t BYTES_PER_PAGE = 4096;
constexpr uint64_t BYTES_PER_WORD = PAGES_PER_WORD * BYTES_PER_PAGE;

enum class Type {
    CPU,
    Untracked,
    Preflushable,
};

/// Vector tracking modified pages tightly packed with small vector optimization
template <size_t stack_words = 1>
struct WordsArray {
    /// Returns the pointer to the words state
    [[nodiscard]] const uint64_t* Pointer(bool is_short) const noexcept {
        return is_short ? stack.data() : heap;
    }

    /// Returns the pointer to the words state
    [[nodiscard]] uint64_t* Pointer(bool is_short) noexcept {
        return is_short ? stack.data() : heap;
    }

    std::array<uint64_t, stack_words> stack{}; ///< Small buffers storage
    uint64_t* heap;                            ///< Not-small buffers pointer to the storage
};

template <size_t stack_words = 1>
struct Words {
    explicit Words() = default;
    explicit Words(uint64_t size_bytes_) : size_bytes{size_bytes_} {
        num_words = Common::DivCeil(size_bytes, BYTES_PER_WORD);
        if (IsShort()) {
            cpu.stack.fill(~uint64_t{0});
            untracked.stack.fill(~uint64_t{0});
            preflushable.stack.fill(0);
        } else {
            // Share one allocation between the states and set their default values
            uint64_t* const alloc = new uint64_t[num_words * 3];
            cpu.heap = alloc;
            untracked.heap = alloc + num_words;
            preflushable.heap = alloc + num_words * 2;
            std::fill_n(cpu.heap, num_words, ~uint64_t{0});
            std::fill_n(untracked.heap, num_words, ~uint64_t{0});
            std::fill_n(preflushable.heap, num_words, 0);
        }
        // Clean up tailing bits
        const uint64_t last_word_size = size_bytes % BYTES_PER_WORD;
        const uint64_t last_local_page = Common::DivCeil(last_word_size, BYTES_PER_PAGE);
        const uint64_t shift = (PAGES_PER_WORD - last_local_page) % PAGES_PER_WORD;
        const uint64_t last_word = (~uint64_t{0} << shift) >> shift;
        cpu.Pointer(IsShort())[NumWords() - 1] = last_word;
        untracked.Pointer(IsShort())[NumWords() - 1] = last_word;
    }

    ~Words() {
        Release();
    }

    Words& operator=(Words&& rhs) noexcept {
        Release();
        size_bytes = rhs.size_bytes;
        num_words = rhs.num_words;
        cpu = rhs.cpu;
        untracked = rhs.untracked;
        preflushable = rhs.preflushable;
        rhs.cpu.heap = nullptr;
        return *this;
    }

    Words(Words&& rhs) noexcept
        : size_bytes{rhs.size_bytes}, num_words{rhs.num_words}, cpu{rhs.cpu},
          untracked{rhs.untracked}, preflushable{rhs.preflushable} {
        rhs.cpu.heap = nullptr;
    }

    Words& operator=(const Words&) = delete;
    Words(const Words&) = delete;

    /// Returns true when the buffer fits in the small vector optimization
    [[nodiscard]] bool IsShort() const noexcept {
        return num_words <= stack_words;
    }

    /// Returns the number of words of the buffer
    [[nodiscard]] size_t NumWords() const noexcept {
        return num_words;
    }

    /// Release buffer resources
    void Release() {
        if (!IsShort()) {
            // CPU written words is the base for the heap allocation
            delete[] cpu.heap;
        }
    }

    template <Type type>
    std::span<uint64_t> Span() noexcept {
        if constexpr (type == Type::CPU) {
            return std::span<uint64_t>(cpu.Pointer(IsShort()), num_words);
        } else if constexpr (type == Type::Untracked) {
            return std::span<uint64_t>(untracked.Pointer(IsShort()), num_words);
        } else if constexpr (type == Type::Preflushable) {
            return std::span<uint64_t>(preflushable.Pointer(IsShort()), num_words);
        }
    }

    template <Type type>
    std::span<const uint64_t> Span() const noexcept {
        if constexpr (type == Type::CPU) {
            return std::span<const uint64_t>(cpu.Pointer(IsShort()), num_words);
        } else if constexpr (type == Type::Untracked) {
            return std::span<const uint64_t>(untracked.Pointer(IsShort()), num_words);
        } else if constexpr (type == Type::Preflushable) {
            return std::span<const uint64_t>(preflushable.Pointer(IsShort()), num_words);
        }
    }

    uint64_t size_bytes = 0;
    size_t num_words = 0;
    WordsArray<stack_words> cpu;
    WordsArray<stack_words> untracked;
    WordsArray<stack_words> preflushable;
};

template <class DeviceTracker, size_t stack_words = 1>
class WordManager {
public:
    explicit WordManager(DAddr cpu_addr_, DeviceTracker& tracker_, uint64_t size_bytes)
        : cpu_addr{cpu_addr_}, tracker{&tracker_}, words{size_bytes} {
        const size_t count = NumWords();
        if (count && count <= 64) {
            cpu_work_words = count == 64 ? ~uint64_t{0} : (uint64_t{1} << count) - 1;
        }
    }

    explicit WordManager() = default;

    void SetCpuAddress(DAddr new_cpu_addr) {
        cpu_addr = new_cpu_addr;
    }

    DAddr GetCpuAddr() const {
        return cpu_addr;
    }

    static uint64_t ExtractBits(uint64_t word, size_t page_start, size_t page_end) {
        constexpr size_t number_bits = sizeof(uint64_t) * 8;
        const size_t limit_page_end = number_bits - std::min(page_end, number_bits);
        uint64_t bits = (word >> page_start) << page_start;
        bits = (bits << limit_page_end) >> limit_page_end;
        return bits;
    }

    static std::pair<size_t, size_t> GetWordPage(DAddr address) {
        const size_t converted_address = static_cast<size_t>(address);
        const size_t word_number = converted_address / BYTES_PER_WORD;
        const size_t amount_pages = converted_address % BYTES_PER_WORD;
        return std::make_pair(word_number, amount_pages / BYTES_PER_PAGE);
    }

    template <typename Func>
    void IterateWords(size_t offset, size_t size, Func&& func) const {
        using FuncReturn = std::invoke_result_t<Func, std::size_t, uint64_t>;
        static constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
        const size_t start = static_cast<size_t>(std::max<int64_t>(static_cast<int64_t>(offset), 0LL));
        const size_t end = static_cast<size_t>(std::max<int64_t>(static_cast<int64_t>(offset + size), 0LL));
        if (start >= SizeBytes() || end <= start) {
            return;
        }
        auto [start_word, start_page] = GetWordPage(start);
        auto [end_word, end_page] = GetWordPage(end + BYTES_PER_PAGE - 1ULL);
        const size_t num_words = NumWords();
        start_word = std::min(start_word, num_words);
        end_word = std::min(end_word, num_words);
        const size_t diff = end_word - start_word;
        end_word += (end_page + PAGES_PER_WORD - 1ULL) / PAGES_PER_WORD;
        end_word = std::min(end_word, num_words);
        end_page += diff * PAGES_PER_WORD;
        constexpr uint64_t base_mask{~0ULL};
        for (size_t word_index = start_word; word_index < end_word; word_index++) {
            const uint64_t mask = ExtractBits(base_mask, start_page, end_page);
            start_page = 0;
            end_page -= PAGES_PER_WORD;
            if constexpr (BOOL_BREAK) {
                if (func(word_index, mask)) {
                    return;
                }
            } else {
                func(word_index, mask);
            }
        }
    }

    template <typename Func>
    void IteratePages(uint64_t mask, Func&& func) const {
        size_t offset = 0;
        while (mask != 0) {
            const size_t empty_bits = std::countr_zero(mask);
            offset += empty_bits;
            mask = mask >> empty_bits;

            const size_t continuous_bits = std::countr_one(mask);
            func(offset, continuous_bits);
            mask = continuous_bits < PAGES_PER_WORD ? (mask >> continuous_bits) : 0;
            offset += continuous_bits;
        }
    }

    /**
     * Change the state of a range of pages
     *
     * @param dirty_addr    Base address to mark or unmark as modified
     * @param size          Size in bytes to mark or unmark as modified
     */
    template <Type type, bool enable>
    void ChangeRegionState(uint64_t dirty_addr, uint64_t size) noexcept(type == Type::Preflushable) {
        static_assert(type != Type::Untracked);
        std::span<uint64_t> state_words = words.template Span<type>();
        [[maybe_unused]] std::span<uint64_t> untracked_words = words.template Span<Type::Untracked>();
        IterateWords(dirty_addr - cpu_addr, size, [&](size_t index, uint64_t mask) {
            if constexpr (type == Type::CPU) {
                NotifyRasterizer<!enable>(index, untracked_words[index], mask);
            }
            if constexpr (enable) {
                state_words[index] |= mask;
                if constexpr (type == Type::CPU) {
                    untracked_words[index] |= mask;
                }
            } else {
                state_words[index] &= ~mask;
                if constexpr (type == Type::CPU) {
                    untracked_words[index] &= ~mask;
                }
            }
            if constexpr (type == Type::CPU) {
                UpdateCpuWorkWord(index);
            }
        });
    }

    void MarkCpuModifiedKeepTracking(uint64_t dirty_addr, uint64_t size) noexcept {
        std::span<uint64_t> state_words = words.template Span<Type::CPU>();
        IterateWords(dirty_addr - cpu_addr, size, [&](size_t index, uint64_t mask) {
            state_words[index] |= mask;
            UpdateCpuWorkWord(index);
        });
    }

    /// Calls func(address, size) for each run of CPU modified pages in the range, marks them as clean
    /// and has the tracker follow every page of the range.
    template <typename Func>
    void ForEachUploadRange(DAddr query_cpu_range, uint64_t size, Func&& func) {
        // A clean CPU word can still need protection updates.
        // Summarize CPU | Untracked, rather than only the CPU dirty bits.
        if (NumWords() <= 64 && cpu_work_words == 0) {
            return;
        }
        std::span<uint64_t> state_words = words.template Span<Type::CPU>();
        std::span<uint64_t> untracked_words = words.template Span<Type::Untracked>();
        ForEachRun(query_cpu_range - cpu_addr, size, func, [&](size_t index, uint64_t mask) {
            const uint64_t word = state_words[index] & mask;
            // A clean, tracked word needs neither protection updates nor stores.
            if (word == 0 && (untracked_words[index] & mask) == 0) {
                return word;
            }
            NotifyRasterizer<true>(index, untracked_words[index], mask);
            state_words[index] &= ~mask;
            untracked_words[index] &= ~mask;
            UpdateCpuWorkWord(index);
            return word;
        });
    }

    /// Calls func(address, size) for each run of pages of the range that the tracker follows: the guest
    /// has not written them since their last upload.
    template <typename Func>
    void ForEachTrackedRange(DAddr query_cpu_range, uint64_t size, Func&& func) const {
        const std::span<const uint64_t> untracked_words = words.template Span<Type::Untracked>();
        ForEachRun(query_cpu_range - cpu_addr, size, func, [&](size_t index, uint64_t mask) {
            return ~untracked_words[index] & mask;
        });
    }

    /**
     * Returns true when a region has been modified
     *
     * @param offset Offset in bytes from the start of the buffer
     * @param size   Size in bytes of the region to query for modifications
     */
    template <Type type>
    [[nodiscard]] bool IsRegionModified(uint64_t offset, uint64_t size) const noexcept {
        static_assert(type != Type::Untracked);

        const std::span<const uint64_t> state_words = words.template Span<type>();
        bool result = false;
        IterateWords(offset, size, [&](size_t index, uint64_t mask) {
            result = (state_words[index] & mask) != 0;
            return result;
        });
        return result;
    }

    /// Returns the number of words of the manager
    [[nodiscard]] size_t NumWords() const noexcept {
        return words.NumWords();
    }

    /// Returns the size in bytes of the manager
    [[nodiscard]] uint64_t SizeBytes() const noexcept {
        return words.size_bytes;
    }

    /// Returns true when the buffer fits in the small vector optimization
    [[nodiscard]] bool IsShort() const noexcept {
        return words.IsShort();
    }

    [[nodiscard]] bool HasCpuWork(uint64_t offset, uint64_t size) const noexcept {
        if (NumWords() <= 64 && cpu_work_words == 0) {
            return false;
        }
        const uint64_t* const cpu_words = Array<Type::CPU>();
        const uint64_t* const untracked_words = Array<Type::Untracked>();
        bool has_work = false;
        IterateWords(offset, size, [&](size_t index, uint64_t mask) {
            if (((cpu_words[index] | untracked_words[index]) & mask) != 0) {
                has_work = true;
            }
        });
        return has_work;
    }

private:
    /// Joins the pages that select(word index, mask) returns into runs, and calls func(address, size)
    /// for each.
    template <typename Func, typename Select>
    void ForEachRun(size_t offset, uint64_t size, Func&& func, Select&& select) const {
        size_t run_begin{};
        size_t run_end{};
        const auto release = [&]() {
            func(cpu_addr + run_begin * BYTES_PER_PAGE, (run_end - run_begin) * BYTES_PER_PAGE);
        };
        IterateWords(offset, size, [&](size_t index, uint64_t mask) {
            const size_t base = index * PAGES_PER_WORD;
            IteratePages(select(index, mask), [&](size_t pages_offset, size_t pages_size) {
                const size_t begin = base + pages_offset;
                if (run_begin != run_end) {
                    if (run_end == begin) {
                        run_end += pages_size;
                        return;
                    }
                    release();
                }
                run_begin = begin;
                run_end = begin + pages_size;
            });
        });
        if (run_begin != run_end) {
            release();
        }
    }

    void UpdateCpuWorkWord(size_t index) noexcept {
        if (NumWords() > 64) {
            return;
        }
        const uint64_t bit = uint64_t{1} << index;
        const bool work = (Array<Type::CPU>()[index] | Array<Type::Untracked>()[index]) != 0;
        cpu_work_words = (cpu_work_words & ~bit) | (work ? bit : 0);
    }
    template <Type type>
    uint64_t* Array() noexcept {
        if constexpr (type == Type::CPU) {
            return words.cpu.Pointer(IsShort());
        } else if constexpr (type == Type::Untracked) {
            return words.untracked.Pointer(IsShort());
        }
    }

    template <Type type>
    const uint64_t* Array() const noexcept {
        if constexpr (type == Type::CPU) {
            return words.cpu.Pointer(IsShort());
        } else if constexpr (type == Type::Untracked) {
            return words.untracked.Pointer(IsShort());
        }
    }

    /**
     * Notify tracker about changes in the CPU tracking state of a word in the buffer
     *
     * @param word_index   Index to the word to notify to the tracker
     * @param current_bits Current state of the word
     * @param new_bits     New state of the word
     *
     * @tparam add_to_tracker True when the tracker should start tracking the new pages
     */
    template <bool add_to_tracker>
    void NotifyRasterizer(uint64_t word_index, uint64_t current_bits, uint64_t new_bits) const {
        uint64_t changed_bits = (add_to_tracker ? current_bits : ~current_bits) & new_bits;
        DAddr addr = cpu_addr + word_index * BYTES_PER_WORD;
        IteratePages(changed_bits, [&](size_t offset, size_t size) {
            tracker->UpdatePagesCachedCount(addr + offset * BYTES_PER_PAGE, size * BYTES_PER_PAGE,
                                            add_to_tracker ? 1 : -1);
        });
    }

    DAddr cpu_addr = 0;
    DeviceTracker* tracker = nullptr;
    Words<stack_words> words;
    /// Exact word summary for managers up to 16 MiB; larger managers use the original scan.
    uint64_t cpu_work_words{};
};

} // namespace VideoCommon
