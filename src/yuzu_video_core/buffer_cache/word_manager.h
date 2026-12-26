// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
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
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"

namespace VideoCommon {

constexpr uint64_t PAGES_PER_WORD = 64;
constexpr uint64_t BYTES_PER_PAGE = Core::DEVICE_PAGESIZE;
constexpr uint64_t BYTES_PER_WORD = PAGES_PER_WORD * BYTES_PER_PAGE;

enum class Type {
    CPU,
    GPU,
    CachedCPU,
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
            gpu.stack.fill(0);
            cached_cpu.stack.fill(0);
            untracked.stack.fill(~uint64_t{0});
            preflushable.stack.fill(0);
        } else {
            // Share allocation between CPU and GPU pages and set their default values
            uint64_t* const alloc = new uint64_t[num_words * 5];
            cpu.heap = alloc;
            gpu.heap = alloc + num_words;
            cached_cpu.heap = alloc + num_words * 2;
            untracked.heap = alloc + num_words * 3;
            preflushable.heap = alloc + num_words * 4;
            std::fill_n(cpu.heap, num_words, ~uint64_t{0});
            std::fill_n(gpu.heap, num_words, 0);
            std::fill_n(cached_cpu.heap, num_words, 0);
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
        gpu = rhs.gpu;
        cached_cpu = rhs.cached_cpu;
        untracked = rhs.untracked;
        preflushable = rhs.preflushable;
        rhs.cpu.heap = nullptr;
        return *this;
    }

    Words(Words&& rhs) noexcept
        : size_bytes{rhs.size_bytes}, num_words{rhs.num_words}, cpu{rhs.cpu}, gpu{rhs.gpu},
          cached_cpu{rhs.cached_cpu}, untracked{rhs.untracked}, preflushable{rhs.preflushable} {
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
        } else if constexpr (type == Type::GPU) {
            return std::span<uint64_t>(gpu.Pointer(IsShort()), num_words);
        } else if constexpr (type == Type::CachedCPU) {
            return std::span<uint64_t>(cached_cpu.Pointer(IsShort()), num_words);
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
        } else if constexpr (type == Type::GPU) {
            return std::span<const uint64_t>(gpu.Pointer(IsShort()), num_words);
        } else if constexpr (type == Type::CachedCPU) {
            return std::span<const uint64_t>(cached_cpu.Pointer(IsShort()), num_words);
        } else if constexpr (type == Type::Untracked) {
            return std::span<const uint64_t>(untracked.Pointer(IsShort()), num_words);
        } else if constexpr (type == Type::Preflushable) {
            return std::span<const uint64_t>(preflushable.Pointer(IsShort()), num_words);
        }
    }

    uint64_t size_bytes = 0;
    size_t num_words = 0;
    WordsArray<stack_words> cpu;
    WordsArray<stack_words> gpu;
    WordsArray<stack_words> cached_cpu;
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
    void ChangeRegionState(uint64_t dirty_addr, uint64_t size) noexcept(type == Type::GPU) {
        std::span<uint64_t> state_words = words.template Span<type>();
        [[maybe_unused]] std::span<uint64_t> untracked_words = words.template Span<Type::Untracked>();
        [[maybe_unused]] std::span<uint64_t> cached_words = words.template Span<Type::CachedCPU>();
        IterateWords(dirty_addr - cpu_addr, size, [&](size_t index, uint64_t mask) {
            if constexpr (type == Type::CPU || type == Type::CachedCPU) {
                NotifyRasterizer<!enable>(index, untracked_words[index], mask);
            }
            if constexpr (enable) {
                state_words[index] |= mask;
                if constexpr (type == Type::CPU || type == Type::CachedCPU) {
                    untracked_words[index] |= mask;
                }
                if constexpr (type == Type::CPU) {
                    cached_words[index] &= ~mask;
                }
            } else {
                if constexpr (type == Type::CPU) {
                    const uint64_t word = state_words[index] & mask;
                    cached_words[index] &= ~word;
                }
                state_words[index] &= ~mask;
                if constexpr (type == Type::CPU || type == Type::CachedCPU) {
                    untracked_words[index] &= ~mask;
                }
            }
            if constexpr (type == Type::CPU || type == Type::CachedCPU || type == Type::Untracked) {
                UpdateCpuWorkWord(index);
            }
        });
    }

    void MarkCpuModifiedKeepTracking(uint64_t dirty_addr, uint64_t size) noexcept {
        std::span<uint64_t> state_words = words.template Span<Type::CPU>();
        std::span<uint64_t> cached_words = words.template Span<Type::CachedCPU>();
        IterateWords(dirty_addr - cpu_addr, size, [&](size_t index, uint64_t mask) {
            state_words[index] |= mask;
            cached_words[index] &= ~mask;
            UpdateCpuWorkWord(index);
        });
    }

    /**
     * Loop over each page in the given range, turn off those bits and notify the tracker if
     * needed. Call the given function on each turned off range.
     *
     * @param query_cpu_range Base CPU address to loop over
     * @param size            Size in bytes of the CPU range to loop over
     * @param func            Function to call for each turned off region
     */
    template <Type type, bool clear, typename Func>
    void ForEachModifiedRange(DAddr query_cpu_range, int64_t size, Func&& func) {
        static_assert(type != Type::Untracked);
        // A clean CPU word can still need protection updates for cached writes.
        // Summarize CPU | Untracked, rather than only the CPU dirty bits.
        if constexpr (type == Type::CPU && clear) {
            if (NumWords() <= 64 && cpu_work_words == 0) {
                return;
            }
        }

        std::span<uint64_t> state_words = words.template Span<type>();
        [[maybe_unused]] std::span<uint64_t> untracked_words = words.template Span<Type::Untracked>();
        [[maybe_unused]] std::span<uint64_t> cached_words = words.template Span<Type::CachedCPU>();
        const size_t offset = query_cpu_range - cpu_addr;
        bool pending = false;
        size_t pending_offset{};
        size_t pending_pointer{};
        const auto release = [&]() {
            func(cpu_addr + pending_offset * BYTES_PER_PAGE,
                 (pending_pointer - pending_offset) * BYTES_PER_PAGE);
        };
        IterateWords(offset, size, [&](size_t index, uint64_t mask) {
            if constexpr (type == Type::GPU) {
                mask &= ~untracked_words[index];
            }
            const uint64_t word = state_words[index] & mask;
            if constexpr (clear && (type == Type::CPU || type == Type::CachedCPU)) {
                // A clean, tracked word needs neither protection updates nor stores.
                // Cached CPU writes can leave untracked bits even when word is zero.
                if (word == 0 && (untracked_words[index] & mask) == 0) {
                    return;
                }
            }
            if constexpr (clear) {
                if constexpr (type == Type::CPU || type == Type::CachedCPU) {
                    NotifyRasterizer<true>(index, untracked_words[index], mask);
                }
                state_words[index] &= ~mask;
                if constexpr (type == Type::CPU || type == Type::CachedCPU) {
                    untracked_words[index] &= ~mask;
                }
                if constexpr (type == Type::CPU) {
                    cached_words[index] &= ~word;
                }
                if constexpr (type == Type::CPU || type == Type::CachedCPU) {
                    UpdateCpuWorkWord(index);
                }
            }
            const size_t base_offset = index * PAGES_PER_WORD;
            IteratePages(word, [&](size_t pages_offset, size_t pages_size) {
                const auto reset = [&]() {
                    pending_offset = base_offset + pages_offset;
                    pending_pointer = base_offset + pages_offset + pages_size;
                };
                if (!pending) {
                    reset();
                    pending = true;
                    return;
                }
                if (pending_pointer == base_offset + pages_offset) {
                    pending_pointer += pages_size;
                    return;
                }
                release();
                reset();
            });
        });
        if (pending) {
            release();
        }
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
        [[maybe_unused]] const std::span<const uint64_t> untracked_words =
            words.template Span<Type::Untracked>();
        bool result = false;
        IterateWords(offset, size, [&](size_t index, uint64_t mask) {
            if constexpr (type == Type::GPU) {
                mask &= ~untracked_words[index];
            }
            const uint64_t word = state_words[index] & mask;
            if (word != 0) {
                result = true;
                return true;
            }
            return false;
        });
        return result;
    }

    /**
     * Returns a begin end pair with the inclusive modified region
     *
     * @param offset Offset in bytes from the start of the buffer
     * @param size   Size in bytes of the region to query for modifications
     */
    template <Type type>
    [[nodiscard]] std::pair<uint64_t, uint64_t> ModifiedRegion(uint64_t offset, uint64_t size) const noexcept {
        static_assert(type != Type::Untracked);
        const std::span<const uint64_t> state_words = words.template Span<type>();
        [[maybe_unused]] const std::span<const uint64_t> untracked_words =
            words.template Span<Type::Untracked>();
        uint64_t begin = std::numeric_limits<uint64_t>::max();
        uint64_t end = 0;
        IterateWords(offset, size, [&](size_t index, uint64_t mask) {
            if constexpr (type == Type::GPU) {
                mask &= ~untracked_words[index];
            }
            const uint64_t word = state_words[index] & mask;
            if (word == 0) {
                return;
            }
            const uint64_t local_page_begin = std::countr_zero(word);
            const uint64_t local_page_end = PAGES_PER_WORD - std::countl_zero(word);
            const uint64_t page_index = index * PAGES_PER_WORD;
            begin = std::min(begin, page_index + local_page_begin);
            end = page_index + local_page_end;
        });
        static constexpr std::pair<uint64_t, uint64_t> EMPTY{0, 0};
        return begin < end ? std::make_pair(begin * BYTES_PER_PAGE, end * BYTES_PER_PAGE) : EMPTY;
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

    void FlushCachedWrites() noexcept {
        const uint64_t num_words = NumWords();
        uint64_t* const cached_words = Array<Type::CachedCPU>();
        uint64_t* const untracked_words = Array<Type::Untracked>();
        uint64_t* const cpu_words = Array<Type::CPU>();
        for (uint64_t word_index = 0; word_index < num_words; ++word_index) {
            const uint64_t cached_bits = cached_words[word_index];
            if (cached_bits == 0) {
                continue;
            }
            NotifyRasterizer<false>(word_index, untracked_words[word_index], cached_bits);
            untracked_words[word_index] |= cached_bits;
            cpu_words[word_index] |= cached_bits;
            cached_words[word_index] = 0;
            UpdateCpuWorkWord(word_index);
        }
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
        } else if constexpr (type == Type::GPU) {
            return words.gpu.Pointer(IsShort());
        } else if constexpr (type == Type::CachedCPU) {
            return words.cached_cpu.Pointer(IsShort());
        } else if constexpr (type == Type::Untracked) {
            return words.untracked.Pointer(IsShort());
        }
    }

    template <Type type>
    const uint64_t* Array() const noexcept {
        if constexpr (type == Type::CPU) {
            return words.cpu.Pointer(IsShort());
        } else if constexpr (type == Type::GPU) {
            return words.gpu.Pointer(IsShort());
        } else if constexpr (type == Type::CachedCPU) {
            return words.cached_cpu.Pointer(IsShort());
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
