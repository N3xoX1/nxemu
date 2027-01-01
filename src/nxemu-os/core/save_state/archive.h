// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <memory>
#include <string>
#include <type_traits>

#include "common/state_archive.h"
#include "core/hle/kernel/k_auto_object.h"
#include "core/hle/kernel/k_typed_address.h"
#include "core/hle/result.h"
#include "core/save_state/origin.h"

template <>
inline constexpr bool Common::IsStatePlain<Kernel::KProcessAddress> = true;
template <>
inline constexpr bool Common::IsStatePlain<Kernel::KPhysicalAddress> = true;
template <>
inline constexpr bool Common::IsStatePlain<Result> = true;

namespace Kernel
{
class KEvent;
class KReadableEvent;
} // namespace Kernel

namespace Service
{
class Event;
}

namespace SaveState
{

class ObjectGraph;

// The service whose state an archive holds. Which one it is matters only to the graph.
struct Owner
{
    std::uint32_t number = 0;
    std::uint32_t objects = 0;
};

// The archive that the services and the kernel objects are saved with. It knows how to save a pointer:
// it saves the object once, and every pointer to it as a number.
class Archive final : public Common::StateArchive
{
public:
    explicit Archive(ObjectGraph & graph, Owner owner = {});
    Archive(ObjectGraph & graph, std::span<const std::uint8_t> data, Owner owner = {});

    ObjectGraph & Graph() const
    {
        return m_graph;
    }

    // A kernel object. When loading, the pointer gets no reference of its own: a holder that keeps the
    // object alive has to open it.
    template <typename T>
    void Object(T *& object)
    {
        Kernel::KAutoObject * base = object;
        ObjectBase(base);
        if (IsLoading())
        {
            object = base ? base->DynamicCast<T *>() : nullptr;
            CheckType(base, object);
        }
    }

    // An object that a service returned to the game
    template <typename T>
    void Handler(std::shared_ptr<T> & handler)
    {
        std::shared_ptr<Service::SessionRequestHandler> base = handler;
        HandlerBase(base);
        if (IsLoading())
        {
            // The graph has checked that it is the kind of handler that was saved.
            handler = std::static_pointer_cast<T>(base);
        }
    }

    // What several services share. The first of them saves it, the others only point to it. The object
    // itself must already exist when loading: only its content is loaded.
    template <typename T>
    void Shared(T & object)
    {
        SharedContent(&object, [](void * content, Archive & ar) { static_cast<T *>(content)->Serialize(ar); });
    }

    // A kernel object that belongs to a service, so that a handle of the game can point to it. A service
    // has to name all those that it returns, always in the same order.
    void Own(Kernel::KAutoObject & object);

    // The same for an event, with whether it is signaled
    void Own(Service::Event & event);
    void Own(Kernel::KEvent & event);
    void Own(Kernel::KReadableEvent & event);

    // Whether an event is signaled
    void Signal(Kernel::KReadableEvent & event);

    // Refuses to save, for a reason that the user can read.
    [[noreturn]] void Refuse(const std::string & reason);

private:
    using Content = void (*)(void *, Archive &);

    void ObjectBase(Kernel::KAutoObject *& object);
    void HandlerBase(std::shared_ptr<Service::SessionRequestHandler> & handler);
    void SharedContent(void * object, Content content);
    static void CheckType(const void * found, const void * wanted);

    ObjectGraph & m_graph;
    Owner m_owner;
};

} // namespace SaveState
