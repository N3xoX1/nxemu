// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cassert>
#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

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
};

template <class Encoder>
struct CommandArguments<void(Encoder&)> {
    Encoder& encoder;

    template <class T>
    void Invoke(T& command) const {
        command(encoder);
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
        if (context) {
            context->Invoke(*command);
        }
        if constexpr (!std::is_trivially_destructible_v<T>) {
            std::destroy_at(command);
        }
        return Next<T>(operand);
    }
    void Drain(const Context* context) {
        size_t position{};
        while (position < used) {
            const Opcode invoke = *std::launder(reinterpret_cast<Opcode*>(data + position));
            position = invoke(data, position, context);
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

    bool Empty() const noexcept {
        return used == 0;
    }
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

} // namespace VideoCommon
