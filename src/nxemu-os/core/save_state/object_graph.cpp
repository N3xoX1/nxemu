// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/save_state/object_graph.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "core/core.h"
#include "core/hle/kernel/k_auto_object_container.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/server_manager.h"
#include "core/save_state/archive.h"
#include "core/save_state/object_kinds.h"
#include "module_common/log.h"

namespace SaveState
{

namespace
{
[[noreturn]] void ThrowDamaged(const std::string & what)
{
    throw Common::StateError("The state is damaged: " + what);
}

// The game that ran is gone by now, so this only tells who changed the content to raise StateFormat.
void CheckAllRead(const Common::StateArchive & ar, const std::string & name)
{
    if (!ar.IsAtEnd())
    {
        LOG_ERROR(Core, "The state has more about {} than this build reads: raise StateFormat", name);
    }
}
} // namespace

ObjectGraph::ObjectGraph(Core::System & system, Kernel::KProcess & process) :
    m_system(system),
    m_process(process)
{
}

ObjectGraph::~ObjectGraph()
{
    for (const std::function<void()> & action : m_end_actions)
    {
        action();
    }
    // The holders of the objects have opened their own references by now.
    for (ObjectEntry & entry : m_objects)
    {
        if (entry.object && entry.kind && entry.kind->release)
        {
            entry.kind->release(*entry.object);
        }
    }
}

template <typename T>
T & ObjectGraph::At(std::deque<T> & entries, Number number)
{
    if (number == 0 || number > entries.size())
    {
        ThrowDamaged("a pointer leads nowhere");
    }
    return entries[number - 1];
}

void ObjectGraph::RunAtEnd(std::function<void()> action)
{
    m_end_actions.push_back(std::move(action));
}

ObjectGraph::Number ObjectGraph::NumberOf(Kernel::KAutoObject * object)
{
    if (!object)
    {
        return 0;
    }
    const auto [entry, is_new] = m_object_numbers.try_emplace(object, static_cast<Number>(m_objects.size() + 1));
    if (is_new)
    {
        m_objects.emplace_back().object = object;
    }
    return entry->second;
}

ObjectGraph::Number ObjectGraph::NumberOf(const std::shared_ptr<Service::SessionRequestHandler> & handler)
{
    if (!handler)
    {
        return 0;
    }
    const auto [entry, is_new] = m_handler_numbers.try_emplace(handler.get(), static_cast<Number>(m_handlers.size() + 1));
    if (is_new)
    {
        m_handlers.emplace_back().handler = handler;
    }
    return entry->second;
}

ObjectGraph::Number ObjectGraph::NumberOf(const std::shared_ptr<const Request> & request)
{
    if (!request)
    {
        return 0;
    }
    if (const std::unordered_map<const Request *, Number>::const_iterator found = m_request_numbers.find(request.get()); found != m_request_numbers.end())
    {
        return found->second;
    }
    RequestEntry entry;
    entry.request = request;
    entry.target_request = NumberOf(request->target.request);
    entry.target_output = request->target.output;
    for (const WeakObject & object : request->objects)
    {
        if (IsAlive(object))
        {
            entry.objects.push_back(NumberOf(object.Address()));
        }
        else
        {
            entry.objects.push_back(0);
        }
    }
    m_requests.push_back(std::move(entry));
    const Number number = static_cast<Number>(m_requests.size());
    m_request_numbers.emplace(request.get(), number);
    return number;
}

ObjectGraph::Number ObjectGraph::ManagerNumberOf(const Kernel::KServerSession & session)
{
    const std::unordered_map<const Kernel::KServerSession *, std::shared_ptr<Service::SessionRequestManager>>::const_iterator found = m_sessions.find(&session);
    if (found == m_sessions.end())
    {
        return 0;
    }
    const std::shared_ptr<Service::SessionRequestManager> & manager = found->second;
    const auto [entry, is_new] = m_manager_numbers.try_emplace(manager.get(), static_cast<Number>(m_managers.size() + 1));
    if (is_new)
    {
        m_managers.emplace_back().manager = manager;
    }
    return entry->second;
}

void ObjectGraph::Shared(Archive & ar, void * object, void (*content)(void *, Archive &))
{
    Number number = 0;
    if (ar.IsSaving())
    {
        const auto [entry, is_new] = m_shared_numbers.try_emplace(object, static_cast<Number>(m_shared.size() + 1));
        number = entry->second;
        if (is_new)
        {
            m_shared.emplace_back();
            Archive shared{*this, OwnerOfShared(number)};
            content(object, shared);
            At(m_shared, number).content = shared.TakeData();
        }
        ar(number);
        return;
    }
    ar(number);
    SharedEntry & entry = At(m_shared, number);
    if (!std::exchange(entry.has_content, true))
    {
        Archive shared{*this, entry.content, OwnerOfShared(number)};
        content(object, shared);
    }
}

// Odd numbers are handlers, even ones are shared contents.
Owner ObjectGraph::OwnerOfHandler(Number number) const
{
    return {.number = number * 2 + 1};
}

Owner ObjectGraph::OwnerOfShared(Number number) const
{
    return {.number = number * 2};
}

void ObjectGraph::Own(Kernel::KAutoObject & object, const Owner & owner)
{
    if (owner.number == 0)
    {
        throw std::logic_error("Only a service can own a kernel object in a state");
    }
    m_owners.emplace(&object, owner);
    m_owned.emplace(std::pair{owner.number, owner.objects}, &object);
}

void ObjectGraph::FindManagers()
{
    for (Service::ServerManager * server : m_system.Origins().Servers())
    {
        server->VisitSessions([this](Kernel::KServerSession & session, const std::shared_ptr<Service::SessionRequestManager> & manager) {
            m_sessions.emplace(&session, manager);
        });
    }
}

void ObjectGraph::FindObjects()
{
    m_system.Kernel().ObjectListContainer().Visit([this](Kernel::KAutoObject & object) {
        m_alive.insert(&object);
        if (Kernel::KEvent * const event = object.DynamicCast<Kernel::KEvent *>())
        {
            m_alive.insert(&event->GetReadableEvent());
        }
        else if (Kernel::KSession * const session = object.DynamicCast<Kernel::KSession *>())
        {
            m_alive.insert(&session->GetClientSession());
        }
    });
}

bool ObjectGraph::IsAlive(const WeakObject & object) const
{
    return m_alive.contains(object.Address()) && object.Is(object.Address());
}

void ObjectGraph::SaveObject(Number number)
{
    Kernel::KAutoObject & object = *At(m_objects, number).object;
    const ObjectKind * const kind = FindKind(*this, object);
    if (!kind)
    {
        return; // SaveOwners looks for the service that it belongs to.
    }
    Archive description{*this};
    kind->describe(description, object);
    Archive content{*this};
    if (kind->content)
    {
        kind->content(content, object);
    }
    ObjectEntry & entry = At(m_objects, number);
    entry.kind_name = kind->name;
    entry.description = description.TakeData();
    entry.content = content.TakeData();
}

void ObjectGraph::SaveOwners()
{
    for (ObjectEntry & entry : m_objects)
    {
        if (!entry.kind_name.empty())
        {
            continue;
        }
        if (const std::unordered_map<Kernel::KAutoObject *, Owner>::const_iterator owner = m_owners.find(entry.object); owner != m_owners.end())
        {
            entry.owner = owner->second;
        }
        else
        {
            throw Common::StateError(std::string("The game uses a kernel object that cannot be saved: ") + entry.object->GetTypeName());
        }
    }
}

void ObjectGraph::SaveHandler(Number number)
{
    const std::shared_ptr<Service::SessionRequestHandler> handler = At(m_handlers, number).handler;
    const Origin & origin = handler->GetOrigin();
    if (!origin)
    {
        throw Common::StateError("The game uses a service that nobody returned to it");
    }
    const Number request = NumberOf(origin.request);
    Archive content{*this, OwnerOfHandler(number)};
    handler->SerializeState(content);
    HandlerEntry & entry = At(m_handlers, number);
    entry.request = request;
    entry.output = origin.output;
    entry.name = handler->StateName();
    entry.content = content.TakeData();
}

void ObjectGraph::SaveManager(Number number)
{
    const std::shared_ptr<Service::SessionRequestManager> manager = At(m_managers, number).manager;
    if (!manager->HasSessionHandler() || !manager->SessionHandler().GetOrigin())
    {
        throw Common::StateError("The game uses a service that nobody returned to it");
    }
    Archive content{*this};
    manager->Serialize(content);
    ManagerEntry & entry = At(m_managers, number);
    entry.service = manager->SessionHandler().GetOrigin().request->ServiceName();
    entry.content = content.TakeData();
}

void ObjectGraph::Save(Common::StateArchive & ar)
{
    FindManagers();
    FindObjects();
    // Saving an object can add others. The services go first, because they tell which objects are theirs.
    for (std::size_t objects = 0, handlers = 0, managers = 0;;)
    {
        if (handlers < m_handlers.size())
        {
            SaveHandler(static_cast<Number>(++handlers));
        }
        else if (managers < m_managers.size())
        {
            SaveManager(static_cast<Number>(++managers));
        }
        else if (objects < m_objects.size())
        {
            SaveObject(static_cast<Number>(++objects));
        }
        else
        {
            break;
        }
    }
    SaveOwners();
    ar(m_objects, m_handlers, m_requests, m_managers, m_shared);
}

void ObjectGraph::MakeHandlers(Common::StateArchive & ar)
{
    ar(m_objects, m_handlers, m_requests, m_managers, m_shared);
    // A request that is sent again can change what services share. So no content is loaded before the
    // last of them.
    for (std::size_t i = 0; i < m_handlers.size(); ++i)
    {
        HandlerAt(static_cast<Number>(i + 1));
    }
}

void ObjectGraph::LoadHandlers()
{
    for (std::size_t i = 0; i < m_handlers.size(); ++i)
    {
        HandlerEntry & entry = m_handlers[i];
        if (!std::exchange(entry.has_content, true))
        {
            Archive content{*this, entry.content, OwnerOfHandler(static_cast<Number>(i + 1))};
            entry.handler->SerializeState(content);
            CheckAllRead(content, entry.name);
        }
    }
}

Kernel::KAutoObject * ObjectGraph::ObjectAt(Number number)
{
    if (number == 0)
    {
        return nullptr;
    }
    ObjectEntry & entry = At(m_objects, number);
    if (entry.object)
    {
        return entry.object;
    }
    if (entry.owner.number != 0)
    {
        const std::map<std::pair<Number, std::uint32_t>, Kernel::KAutoObject *>::const_iterator owned = m_owned.find({entry.owner.number, entry.owner.objects});
        if (owned == m_owned.end())
        {
            ThrowDamaged("a service does not have an object that the game uses");
        }
        entry.object = owned->second;
        return entry.object;
    }
    entry.kind = KindNamed(entry.kind_name);
    if (!entry.kind || std::exchange(entry.is_being_made, true))
    {
        ThrowDamaged("the object " + entry.kind_name + " cannot be made");
    }
    Archive description{*this, entry.description};
    entry.object = entry.kind->make(description);
    if (!entry.object)
    {
        ThrowDamaged("the object " + entry.kind_name + " was not made");
    }
    return entry.object;
}

std::shared_ptr<Service::SessionRequestHandler> ObjectGraph::HandlerAt(Number number)
{
    if (number == 0)
    {
        return nullptr;
    }
    HandlerEntry & entry = At(m_handlers, number);
    if (!entry.handler)
    {
        const RequestEntry & request = MakeRequest(entry.request);
        if (entry.output >= request.handlers.size() || !request.handlers[entry.output] ||
            request.handlers[entry.output]->StateName() != entry.name)
        {
            LOG_ERROR(Core, "A request of {} did not return its {} again", request.request->ServiceName(), entry.name);
            throw Common::StateError("The service " + request.request->ServiceName() + " did not return an object that it returned when the state was saved");
        }
        entry.handler = request.handlers[entry.output];
    }
    return entry.handler;
}

ObjectGraph::RequestEntry & ObjectGraph::MakeRequest(Number number)
{
    RequestEntry & entry = At(m_requests, number);
    if (!entry.is_made)
    {
        if (std::exchange(entry.is_being_made, true))
        {
            ThrowDamaged("a request needs its own answer");
        }
        SendAgain(entry);
        entry.is_made = true;
    }
    return entry;
}

void ObjectGraph::SendAgain(RequestEntry & entry)
{
    const std::shared_ptr<Request> request = std::make_shared<Request>(*entry.request);
    entry.request = request;

    if (entry.target_request == 0)
    {
        const OriginLog::Server & server = ServerOf(request->service);
        server.manager->Run([&] { entry.handlers = {server.connect()}; });
        if (entry.handlers.front())
        {
            entry.handlers.front()->SetOrigin({request, 0});
        }
        return;
    }

    const RequestEntry & target_request = MakeRequest(entry.target_request);
    if (entry.target_output >= target_request.handlers.size() || !target_request.handlers[entry.target_output])
    {
        ThrowDamaged("a request has no target");
    }
    const std::shared_ptr<Service::SessionRequestHandler> target = target_request.handlers[entry.target_output];
    request->target = {target_request.request, entry.target_output};

    Replay replay;
    replay.request = request;
    replay.process_id = m_process.GetProcessId();
    request->objects.clear();
    for (const Number object : entry.objects)
    {
        replay.objects.push_back(ObjectAt(object));
        request->objects.emplace_back(replay.objects.back());
    }

    ServerOf(request->ServiceName()).manager->Run([&] { SendRequest(m_system, m_process, *target, replay); });

    for (std::uint32_t i = 0; i < replay.handlers.size(); ++i)
    {
        if (replay.handlers[i] && !replay.handlers[i]->GetOrigin())
        {
            replay.handlers[i]->SetOrigin({request, i});
        }
    }
    entry.handlers = std::move(replay.handlers);
}

const OriginLog::Server & ObjectGraph::ServerOf(const std::string & service) const
{
    const OriginLog::Server * const server = m_system.Origins().FindServer(service);
    if (!server)
    {
        throw Common::StateError("The state needs a service that does not run: " + service);
    }
    return *server;
}

Kernel::KSession & ObjectGraph::MakeSession(Number number)
{
    Kernel::KSession * session = nullptr;
    if (number == 0)
    {
        // The service closed its end, but the game still has a handle.
        ServerOf("sm:").manager->Run([&] {
            session = CreateSession(m_system.Kernel());
            session->GetServerSession().Close();
        });
        return *session;
    }

    ManagerEntry & entry = At(m_managers, number);
    if (!entry.manager)
    {
        entry.manager = std::make_shared<Service::SessionRequestManager>(m_system.Kernel(), *ServerOf(entry.service).manager);
        Archive content{*this, entry.content};
        entry.manager->Serialize(content);
    }
    Service::ServerManager & server = entry.manager->GetServerManager();
    server.Run([&] {
        session = CreateSession(m_system.Kernel());
        server.RegisterSession(&session->GetServerSession(), entry.manager);
    });
    return *session;
}

void ObjectGraph::LoadObjects()
{
    // The content of an object can make others.
    for (bool has_new = true; std::exchange(has_new, false);)
    {
        for (std::size_t i = 0; i < m_objects.size(); ++i)
        {
            ObjectEntry & entry = m_objects[i];
            if (entry.object && !std::exchange(entry.has_content, true))
            {
                if (entry.kind && entry.kind->content)
                {
                    Archive content{*this, entry.content};
                    entry.kind->content(content, *entry.object);
                    CheckAllRead(content, entry.kind_name);
                }
                has_new = true;
            }
        }
    }
}

void ObjectGraph::ObjectEntry::Serialize(Common::StateArchive & ar)
{
    ar(kind_name, description, content, owner.number, owner.objects);
}

void ObjectGraph::HandlerEntry::Serialize(Common::StateArchive & ar)
{
    ar(request, output, name, content);
}

void ObjectGraph::RequestEntry::Serialize(Common::StateArchive & ar)
{
    Request values = request ? *request : Request{};
    ar(target_request, target_output, objects, values.service, values.command, values.is_domain, values.buffers_a, values.buffers_x);
    if (ar.IsLoading())
    {
        request = std::make_shared<Request>(std::move(values));
    }
}

void ObjectGraph::ManagerEntry::Serialize(Common::StateArchive & ar)
{
    ar(service, content);
}

void ObjectGraph::SharedEntry::Serialize(Common::StateArchive & ar)
{
    ar(content);
}

} // namespace SaveState
