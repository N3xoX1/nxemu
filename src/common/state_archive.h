// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace Common
{

// The reason why a state cannot be saved or loaded, in words for the user.
class StateError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

class StateArchive;

// A type is saved by one function that also loads it, so that the two cannot drift apart:
//     void Serialize(Common::StateArchive & ar) { ar(m_first, m_second); }
template <typename T>
concept StateSerializable = requires(T & value, StateArchive & ar) { value.Serialize(ar); };

// Opt in for a struct that is only made of values and has no Serialize: it is copied as it is.
// Specialize it next to the struct. A change of its size is then refused at load.
template <typename T>
inline constexpr bool IsStatePlain = false;

template <typename T>
concept StatePlain = std::is_trivially_copyable_v<T> && !std::is_pointer_v<T> && !std::is_member_pointer_v<T> &&
                     (std::is_arithmetic_v<T> || std::is_enum_v<T> || IsStatePlain<T>);

// Reads or writes a list of values. The same calls run in both directions: when saving they append the
// values to the archive, when loading they replace the values.
class StateArchive
{
public:
    // Saves
    StateArchive() = default;
    // Loads. The data must outlive the archive.
    explicit StateArchive(std::span<const std::uint8_t> data) :
        m_input(data),
        m_end(data.size()),
        m_loading(true)
    {
    }

    StateArchive(const StateArchive &) = delete;
    StateArchive & operator=(const StateArchive &) = delete;

    bool IsSaving() const
    {
        return !m_loading;
    }

    bool IsLoading() const
    {
        return m_loading;
    }

    // Whether everything was read. Data that is left says that the code does not match the state.
    bool IsAtEnd() const
    {
        return m_position == m_end;
    }

    std::vector<std::uint8_t> TakeData()
    {
        return std::move(m_output);
    }

    template <typename... Ts>
    StateArchive & operator()(Ts &... values)
    {
        (Value(values), ...);
        return *this;
    }

    // A named part with its own version and size. The body gets the version that was saved, so that a
    // newer build can still load an older part:
    //     ar.Section("hid", 2, [&](std::uint32_t version) { ar(m_a); if (version >= 2) ar(m_b); });
    template <typename Body>
    void Section(std::string_view name, std::uint32_t version, Body && body)
    {
        const SectionScope scope = BeginSection(name, version);
        body(scope.version);
        EndSection(name, scope);
    }

    // Stops the load when a value differs from the one of the running game.
    template <typename T>
    void Expect(const T & current, std::string_view what)
    {
        T saved = current;
        Value(saved);
        if (!(saved == current))
        {
            throw StateError("The state does not match the running game: " + std::string(what));
        }
    }

    // The number of elements of a container that the caller reads itself. Each element takes at least
    // element_size bytes, so a damaged count cannot allocate more than the file holds.
    std::size_t Count(std::size_t count, std::size_t element_size = 1);

    void Bytes(void * data, std::size_t size);

private:
    struct SectionScope
    {
        std::size_t start;
        std::size_t outer_end;
        std::uint32_t version;
    };

    SectionScope BeginSection(std::string_view name, std::uint32_t version);
    void EndSection(std::string_view name, const SectionScope & scope);

    template <typename T>
    void Value(T & value)
    {
        static_assert(!std::is_pointer_v<T>, "a pointer means nothing in another process");
        if constexpr (StateSerializable<T>)
        {
            value.Serialize(*this);
        }
        else
        {
            static_assert(StatePlain<T>, "give this type a Serialize function, or declare it with IsStatePlain");
            Bytes(&value, sizeof(T));
        }
    }

    void Value(bool & value)
    {
        std::uint8_t byte = value ? 1 : 0;
        Bytes(&byte, 1);
        value = byte != 0;
    }

    template <typename T>
    void Value(std::atomic<T> & value)
    {
        T copy = value.load(std::memory_order_relaxed);
        Value(copy);
        value.store(copy, std::memory_order_relaxed);
    }

    template <typename Rep, typename Period>
    void Value(std::chrono::duration<Rep, Period> & value)
    {
        Rep count = value.count();
        Value(count);
        value = std::chrono::duration<Rep, Period>(count);
    }

    template <typename A, typename B>
    void Value(std::pair<A, B> & value)
    {
        Value(value.first);
        Value(value.second);
    }

    template <typename T>
    void Value(std::optional<T> & value)
    {
        bool has_value = value.has_value();
        Value(has_value);
        if (!has_value)
        {
            value.reset();
            return;
        }
        if (m_loading)
        {
            value.emplace();
        }
        Value(*value);
    }

    template <typename... Ts>
    void Value(std::variant<Ts...> & value)
    {
        std::uint32_t index = static_cast<std::uint32_t>(value.index());
        Value(index);
        if (m_loading)
        {
            Alternative<0>(value, index);
        }
        std::visit([this](auto & held) {
            if constexpr (!std::is_same_v<std::remove_cvref_t<decltype(held)>, std::monostate>)
            {
                Value(held);
            }
        },
                   value);
    }

    template <std::size_t Index, typename... Ts>
    static void Alternative(std::variant<Ts...> & value, std::size_t index)
    {
        if constexpr (Index < sizeof...(Ts))
        {
            if (Index == index)
            {
                value.template emplace<Index>();
                return;
            }
            Alternative<Index + 1>(value, index);
        }
        else
        {
            throw StateError("The state is damaged");
        }
    }

    void Value(std::string & value)
    {
        value.resize(Count(value.size()));
        Bytes(value.data(), value.size());
    }

    void Value(std::u16string & value)
    {
        value.resize(Count(value.size(), sizeof(char16_t)));
        Bytes(value.data(), value.size() * sizeof(char16_t));
    }

    template <typename T, std::size_t N>
    void Value(std::array<T, N> & value)
    {
        Elements(value.data(), N);
    }

    template <typename T, std::size_t N>
    void Value(T (&value)[N])
    {
        Elements(value, N);
    }

    template <typename T, typename A>
    void Value(std::vector<T, A> & value)
    {
        value.resize(Count(value.size(), StatePlain<T> ? sizeof(T) : 1));
        Elements(value.data(), value.size());
    }

    template <typename A>
    void Value(std::vector<bool, A> & value)
    {
        value.resize(Count(value.size()));
        for (std::size_t i = 0; i < value.size(); ++i)
        {
            bool element = value[i];
            Value(element);
            value[i] = element;
        }
    }

    template <typename T, typename A>
    void Value(std::deque<T, A> & value)
    {
        Sequence(value);
    }

    template <typename T, typename A>
    void Value(std::list<T, A> & value)
    {
        Sequence(value);
    }

    template <typename T, typename C>
    void Value(std::queue<T, C> & value)
    {
        // The standard gives a derived class the elements
        struct Access : std::queue<T, C>
        {
            static C & Elements(std::queue<T, C> & queue)
            {
                return queue.*&Access::c;
            }
        };
        Value(Access::Elements(value));
    }

    template <typename K, typename V, typename C, typename A>
    void Value(std::map<K, V, C, A> & value)
    {
        Map(value);
    }

    template <typename K, typename V, typename H, typename E, typename A>
    void Value(std::unordered_map<K, V, H, E, A> & value)
    {
        Map(value);
    }

    template <typename K, typename C, typename A>
    void Value(std::set<K, C, A> & value)
    {
        Set(value);
    }

    template <typename K, typename H, typename E, typename A>
    void Value(std::unordered_set<K, H, E, A> & value)
    {
        Set(value);
    }

    template <typename T>
    void Elements(T * values, std::size_t count)
    {
        if constexpr (StatePlain<T> && !StateSerializable<T> && !std::is_same_v<T, bool>)
        {
            Bytes(values, count * sizeof(T));
        }
        else
        {
            for (std::size_t i = 0; i < count; ++i)
            {
                Value(values[i]);
            }
        }
    }

    template <typename T>
    void Sequence(T & value)
    {
        value.resize(Count(value.size()));
        for (typename T::value_type & element : value)
        {
            Value(element);
        }
    }

    template <typename T>
    void Map(T & value)
    {
        const std::size_t count = Count(value.size());
        if (!m_loading)
        {
            for (auto & [key, mapped] : value)
            {
                typename T::key_type key_copy = key;
                Value(key_copy);
                Value(mapped);
            }
            return;
        }
        value.clear();
        for (std::size_t i = 0; i < count; ++i)
        {
            typename T::key_type key{};
            Value(key);
            Value(value[key]);
        }
    }

    template <typename T>
    void Set(T & value)
    {
        const std::size_t count = Count(value.size());
        if (!m_loading)
        {
            for (const typename T::key_type & key : value)
            {
                typename T::key_type key_copy = key;
                Value(key_copy);
            }
            return;
        }
        value.clear();
        for (std::size_t i = 0; i < count; ++i)
        {
            typename T::key_type key{};
            Value(key);
            value.insert(std::move(key));
        }
    }

    std::vector<std::uint8_t> m_output;
    std::span<const std::uint8_t> m_input;
    std::size_t m_position = 0;
    std::size_t m_end = 0;
    bool m_loading = false;
};

} // namespace Common
