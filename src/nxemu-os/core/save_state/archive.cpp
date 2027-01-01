// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/save_state/archive.h"

#include "core/core.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/os/event.h"
#include "core/hle/service/service.h"
#include "core/save_state/object_graph.h"

namespace SaveState
{

Archive::Archive(ObjectGraph & graph, Owner owner) :
    m_graph(graph),
    m_owner(owner)
{
}

Archive::Archive(ObjectGraph & graph, std::span<const std::uint8_t> data, Owner owner) :
    StateArchive(data),
    m_graph(graph),
    m_owner(owner)
{
}

void Archive::ObjectBase(Kernel::KAutoObject *& object)
{
    ObjectGraph::Number number = IsSaving() ? m_graph.NumberOf(object) : 0;
    (*this)(number);
    if (IsLoading())
    {
        object = m_graph.ObjectAt(number);
    }
}

void Archive::HandlerBase(std::shared_ptr<Service::SessionRequestHandler> & handler)
{
    ObjectGraph::Number number = IsSaving() ? m_graph.NumberOf(handler) : 0;
    (*this)(number);
    if (IsLoading())
    {
        handler = m_graph.HandlerAt(number);
    }
}

void Archive::SharedContent(void * object, Content content)
{
    m_graph.Shared(*this, object, content);
}

void Archive::Own(Kernel::KAutoObject & object)
{
    m_graph.Own(object, m_owner);
    ++m_owner.objects;
}

void Archive::Own(Kernel::KReadableEvent & event)
{
    Own(static_cast<Kernel::KAutoObject &>(event));
    Signal(event);
}

void Archive::Own(Kernel::KEvent & event)
{
    Own(event.GetReadableEvent());
}

void Archive::Own(Service::Event & event)
{
    Own(*event.GetHandle());
}

void Archive::Signal(Kernel::KReadableEvent & event)
{
    Kernel::KScopedSchedulerLock lock{m_graph.System().Kernel()};
    bool is_signaled = event.IsSignaled();
    (*this)(is_signaled);
    if (IsLoading())
    {
        is_signaled ? event.Signal() : event.Clear();
    }
}

void Archive::Refuse(const std::string & reason)
{
    throw Common::StateError(reason);
}

void Archive::CheckType(const void * found, const void * wanted)
{
    if (found && !wanted)
    {
        throw Common::StateError("The state is damaged: an object has the wrong type");
    }
}

void Undeclared(Archive & ar, const std::string & name)
{
    ar.Refuse("The game uses a service that cannot be saved yet: " + name);
}

} // namespace SaveState
