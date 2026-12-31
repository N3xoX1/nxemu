// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cassert>
#include <cstddef>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#include "yuzu_video_core/lock_order.h"

namespace VideoCommon {

// Vulkan records against two command buffers. Metal uses one mutable encoder.
// Keep these calls direct, with no argument conversions in the command loop.
template <class Signature>
struct CommandArguments;

template <class Buffer>
struct CommandArguments<void(Buffer, Buffer)> {
    Buffer commands;
    Buffer uploads;

    template <class T>
    void Invoke(T& command) const {
        command(commands, uploads);
    }

    template <class Header, class Item>
    void InvokeBatch(const Header& header, const Item* items, size_t count) const {
        header(commands, uploads, items, count);
    }
};

template <class Encoder>
struct CommandArguments<void(Encoder&)> {
    Encoder& encoder;

    template <class T>
    void Invoke(T& command) const {
        command(encoder);
    }

    template <class Header, class Item>
    void InvokeBatch(const Header& header, const Item* items, size_t count) const {
        header(encoder, items, count);
    }
};

// A direct-threaded opcode is one function pointer followed by its typed operands.
// The handler knows their size and alignment. No next pointer or virtual destructor.
// Pages move between threads by ownership transfer, never by relocating captures.
template <class Signature, size_t Capacity = 0x8000>
class CommandPage {
    using Context = CommandArguments<Signature>;
    using Opcode = size_t (*)(std::byte*, size_t, const Context*);
    static constexpr size_t Alignment = 64;
    static constexpr size_t Align(size_t value, size_t alignment) {
        return (value + alignment - 1) & ~(alignment - 1);
    }
    template <class T>
    static constexpr size_t Operand(size_t position) {
        return Align(position + sizeof(Opcode), alignof(T));
    }
    template <class T>
    static constexpr size_t Next(size_t operand) {
        return Align(operand + sizeof(T), alignof(Opcode));
    }
    template <class T>
    static size_t Invoke(std::byte* base, size_t position, const Context* context) {
        const size_t operand = Operand<T>(position);
        T* const command = std::launder(reinterpret_cast<T*>(base + operand));
        if (context) [[likely]] {
            context->Invoke(*command);
        }
        if constexpr (!std::is_trivially_destructible_v<T>) {
            std::destroy_at(command);
        }
        return Next<T>(operand);
    }
    template <class Header, class Item>
    static size_t InvokeVariable(std::byte* base, size_t position, const Context* context) {
        const size_t operand = Operand<Header>(position);
        const Header* const header = std::launder(reinterpret_cast<const Header*>(base + operand));
        const size_t count = header->count;
        const Item* const items =
            std::launder(reinterpret_cast<const Item*>(base + operand + sizeof(Header)));
        if (context) [[likely]] {
            context->InvokeBatch(*header, items, count);
        }
        return Align(operand + sizeof(Header) + count * sizeof(Item), alignof(Opcode));
    }
    void Drain(const Context* context) {
        std::byte* const base = data;
        const size_t end = used;
        size_t position{};
        const auto drain = [base, end, &position](const Context* args) {
            while (position < end) {
                const Opcode invoke = *std::launder(reinterpret_cast<Opcode*>(base + position));
                position = invoke(base, position, args);
            }
        };
        try {
            drain(context);
        } catch (...) {
            // The throwing command still owns its captures. Destroy it and the
            // remaining operands without replaying the already executed prefix.
            drain(nullptr);
            used = batch_end = 0;
            throw;
        }
        used = 0;
        batch_end = 0;
    }

public:
    CommandPage() noexcept {}
    CommandPage(const CommandPage&) = delete;
    CommandPage& operator=(const CommandPage&) = delete;
    ~CommandPage() {
        // Shutdown can abandon queued work. Release owning captures without submitting it.
        Drain(nullptr);
    }

    template <class F>
    bool Record(F& command) {
        using T = std::remove_cv_t<F>;
        static_assert(alignof(T) <= Alignment);
        static_assert(Next<T>(Operand<T>(0)) <= Capacity);
        const size_t operand = Operand<T>(used);
        const size_t end = Next<T>(operand);
        if (end > Capacity) [[unlikely]] {
            return false;
        }
        std::construct_at(reinterpret_cast<T*>(data + operand), std::move(command));
        std::construct_at(reinterpret_cast<Opcode*>(data + used), &Invoke<T>);
        used = end;
        return true;
    }

    // Only the producer can extend the final command on its current page. An
    // intervening opcode changes used, and draining resets the batch marker.
    template <class T>
    bool RecordBatch(T& command) {
        static char type_tag;
        if (batch_end == used && used != 0 && batch_type == &type_tag) {
            T* const tail = std::launder(reinterpret_cast<T*>(data + batch_operand));
            if (tail->TryAppend(command)) {
                return true;
            }
        }
        const size_t operand = Operand<T>(used);
        if (!Record(command)) {
            return false;
        }
        batch_type = &type_tag;
        batch_operand = operand;
        batch_end = used;
        return true;
    }

    // Variable-length inline batch: stores one Header followed by `count` Items.
    // Single items pay only Header + 1 Item, and compatible tails grow in place.
    template <class Header, class Item>
        requires(std::is_trivially_destructible_v<Header> &&
                 std::is_trivially_copyable_v<Item> &&
                 alignof(Header) <= Alignment && alignof(Item) <= alignof(Header) &&
                 sizeof(Header) % alignof(Item) == 0)
    bool RecordVariableBatch(const Header& header, const Item& item, size_t max_items) {
        static char type_tag;
        if (batch_end == used && used != 0 && batch_type == &type_tag) {
            Header* const tail = std::launder(reinterpret_cast<Header*>(data + batch_operand));
            const Item* const existing_items =
                std::launder(reinterpret_cast<const Item*>(data + batch_operand + sizeof(Header)));
            bool can_append = false;
            if (size_t{tail->count} < max_items) {
                if constexpr (requires { tail->CanAppend(header, existing_items, item); }) {
                    can_append = tail->CanAppend(header, existing_items, item);
                } else {
                    can_append = tail->CanAppend(header);
                }
            }
            if (can_append) {
                const size_t item_pos =
                    batch_operand + sizeof(Header) + size_t{tail->count} * sizeof(Item);
                const size_t new_end = Align(item_pos + sizeof(Item), alignof(Opcode));
                if (new_end <= Capacity) [[likely]] {
                    std::construct_at(reinterpret_cast<Item*>(data + item_pos), item);
                    ++tail->count;
                    used = new_end;
                    batch_end = new_end;
                    return true;
                }
            }
        }
        const size_t operand = Operand<Header>(used);
        const size_t item_pos = operand + sizeof(Header);
        const size_t end = Align(item_pos + sizeof(Item), alignof(Opcode));
        if (end > Capacity) [[unlikely]] {
            return false;
        }
        std::construct_at(reinterpret_cast<Header*>(data + operand), header);
        std::construct_at(reinterpret_cast<Item*>(data + item_pos), item);
        std::construct_at(reinterpret_cast<Opcode*>(data + used),
                          &InvokeVariable<Header, Item>);
        used = end;
        batch_type = &type_tag;
        batch_operand = operand;
        batch_end = end;
        return true;
    }

    bool Empty() const noexcept {
        return used == 0;
    }
    [[nodiscard]] size_t UsedBytes() const noexcept {
        return used;
    }
    static constexpr size_t CapacityBytes = Capacity;
    void Execute(const Context& context) {
        Drain(&context);
    }

private:
    size_t used{};
    size_t batch_operand{};
    size_t batch_end{};
    const void* batch_type{};
    alignas(Alignment) std::byte data[Capacity];
};

// The scheduler holds queue_mutex while exchanging pages. Grow only when the worker
// falls behind. Blocking the producer here can deadlock a pending pipeline build.
template <class Page>
class CommandRing {
public:
    bool Empty() const noexcept {
        return count == 0;
    }
    void Push(std::unique_ptr<Page>&& page) {
        if (count == slots.size()) [[unlikely]] {
            const size_t old_size = slots.size();
            slots.resize(old_size * 2);
            for (size_t i = 0; i < head; ++i) {
                slots[old_size + i] = std::move(slots[i]);
            }
        }
        slots[(head + count) & (slots.size() - 1)] = std::move(page);
        ++count;
    }
    std::unique_ptr<Page> Pop() {
        assert(count != 0);
        std::unique_ptr<Page> page = std::move(slots[head]);
        head = (head + 1) & (slots.size() - 1);
        --count;
        return page;
    }

private:
    std::vector<std::unique_ptr<Page>> slots{32};
    size_t head{};
    size_t count{};
};

/// Chunks to record again, given back by the worker. Past the limit they are freed: a burst of
/// recording must not hold its memory for the rest of the session.
template <class Chunk>
class ChunkReserve {
public:
    [[nodiscard]] std::unique_ptr<Chunk> Take() {
        {
            std::scoped_lock lock{mutex};
            if (!chunks.empty()) {
                std::unique_ptr<Chunk> chunk = std::move(chunks.back());
                chunks.pop_back();
                return chunk;
            }
        }
        return std::make_unique<Chunk>();
    }

    void Give(std::unique_ptr<Chunk> chunk) {
        std::scoped_lock lock{mutex};
        if (chunks.size() < MAX_CHUNKS) {
            chunks.push_back(std::move(chunk));
        }
    }

private:
    static constexpr size_t MAX_CHUNKS = 64;

    Common::NamedMutex mutex{"recorder reserve"};
    std::vector<std::unique_ptr<Chunk>> chunks;
};

} // namespace VideoCommon
