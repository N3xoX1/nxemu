// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/save_state/object_kinds.h"

#include <algorithm>
#include <array>

#include "core/core.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/k_shared_memory.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/server_manager.h"
#include "core/save_state/archive.h"
#include "core/save_state/object_graph.h"

namespace SaveState
{

using namespace Kernel;

namespace
{

template <typename T>
T & As(KAutoObject & object)
{
    return *object.DynamicCast<T *>();
}

void DescribeNothing(Archive &, KAutoObject &)
{
}

// The game's own process and its resource limit are there before a state is loaded.
constexpr ObjectKind process_kind{
    .name = "process",
    .matches = [](ObjectGraph & graph, KAutoObject & object) { return &object == &graph.Process(); },
    .describe = DescribeNothing,
    .make = [](Archive & ar) -> KAutoObject * { return &ar.Graph().Process(); },
};

// An object gives its place in the limit of its process back when it goes, also after a load that failed. A
// load that works ends with the counts of the state.
void CountObject(const KProcess & process, LimitableResource resource)
{
    if (!process.GetResourceLimit()->Reserve(resource, 1))
    {
        throw Common::StateError("The system has no room left for the objects of the game");
    }
}

constexpr ObjectKind thread_kind{
    .name = "thread",
    .matches = [](ObjectGraph & graph, KAutoObject & object) {
        const KThread * const thread = object.DynamicCast<KThread *>();
        return thread && thread->GetOwnerKProcess() == &graph.Process();
    },
    .describe = DescribeNothing,
    .make = [](Archive & ar) -> KAutoObject * {
        CountObject(ar.Graph().Process(), LimitableResource::ThreadCountMax);
        return KThread::CreateToLoad(ar.Graph().System(), ar.Graph().Process());
    },
    .content = [](Archive & ar, KAutoObject & object) { As<KThread>(object).Serialize(ar); },
    .release = [](KAutoObject & object) { object.Close(); },
};

constexpr ObjectKind event_kind{
    .name = "event",
    .matches = [](ObjectGraph & graph, KAutoObject & object) {
        const KEvent * const event = object.DynamicCast<KEvent *>();
        return event && event->GetOwner() == &graph.Process();
    },
    .describe = DescribeNothing,
    .make = [](Archive & ar) -> KAutoObject * {
        KernelCore & kernel = ar.Graph().System().Kernel();
        CountObject(ar.Graph().Process(), LimitableResource::EventCountMax);
        KEvent * const event = KEvent::Create(kernel);
        event->Initialize(&ar.Graph().Process());
        KEvent::Register(kernel, event);
        return event;
    },
    .content = [](Archive & ar, KAutoObject & object) { ar.Signal(As<KEvent>(object).GetReadableEvent()); },
    .release = [](KAutoObject & object) {
        As<KEvent>(object).GetReadableEvent().Close();
        object.Close();
    },
};

// The other end of an event above, which it is a part of
constexpr ObjectKind readable_event_kind{
    .name = "readable event",
    .matches = [](ObjectGraph & graph, KAutoObject & object) {
        const KReadableEvent * const event = object.DynamicCast<KReadableEvent *>();
        return event && event->GetParent() && event->GetParent()->GetOwner() == &graph.Process();
    },
    .describe = [](Archive & ar, KAutoObject & object) {
        KEvent * parent = As<KReadableEvent>(object).GetParent();
        ar.Object(parent);
    },
    .make = [](Archive & ar) -> KAutoObject * {
        KEvent * parent = nullptr;
        ar.Object(parent);
        return parent ? &parent->GetReadableEvent() : nullptr;
    },
};

// An event of a service that the game has left: only the game still holds it, and nothing signals it.
constexpr ObjectKind left_event_kind{
    .name = "event of a closed service",
    .matches = [](ObjectGraph &, KAutoObject & object) {
        const KReadableEvent * const event = object.DynamicCast<KReadableEvent *>();
        return event && event->GetParent() && event->GetParent()->GetReferenceCount() == 1;
    },
    .describe = DescribeNothing,
    .make = [](Archive & ar) -> KAutoObject * {
        KernelCore & kernel = ar.Graph().System().Kernel();
        KEvent * const event = KEvent::Create(kernel);
        event->Initialize(nullptr);
        KEvent::Register(kernel, event);
        event->Close();
        return &event->GetReadableEvent();
    },
    .content = [](Archive & ar, KAutoObject & object) { ar.Signal(As<KReadableEvent>(object)); },
    .release = [](KAutoObject & object) { object.Close(); },
};

// The shared memories that the kernel makes for the services when it starts
std::array<KSharedMemory *, 4> SystemMemories(KernelCore & kernel)
{
    return {&kernel.GetFontSharedMem(), &kernel.GetIrsSharedMem(), &kernel.GetTimeSharedMem(), &kernel.GetHidBusSharedMem()};
}

constexpr ObjectKind system_memory_kind{
    .name = "system memory",
    .matches = [](ObjectGraph & graph, KAutoObject & object) {
        return std::ranges::any_of(SystemMemories(graph.System().Kernel()), [&](const KSharedMemory * memory) { return memory == &object; });
    },
    .describe = [](Archive & ar, KAutoObject & object) {
        const std::array<KSharedMemory *, 4> memories = SystemMemories(ar.Graph().System().Kernel());
        std::uint32_t index = static_cast<std::uint32_t>(std::ranges::find(memories, &As<KSharedMemory>(object)) - memories.begin());
        ar(index);
    },
    .make = [](Archive & ar) -> KAutoObject * {
        std::uint32_t index = 0;
        ar(index);
        const std::array<KSharedMemory *, 4> memories = SystemMemories(ar.Graph().System().Kernel());
        return index < memories.size() ? memories[index] : nullptr;
    },
};

constexpr ObjectKind session_kind{
    .name = "session",
    .matches = [](ObjectGraph &, KAutoObject & object) { return object.DynamicCast<KClientSession *>() != nullptr; },
    .describe = [](Archive & ar, KAutoObject & object) {
        const KServerSession & server = As<KClientSession>(object).GetParent()->GetServerSession();
        if (server.HasAsyncRequest())
        {
            ar.Refuse("The game waits for an answer from the system. Try again.");
        }
        ObjectGraph::Number connection = ar.Graph().ManagerNumberOf(server);
        ar(connection);
    },
    .make = [](Archive & ar) -> KAutoObject * {
        ObjectGraph::Number connection = 0;
        ar(connection);
        return &ar.Graph().MakeSession(connection).GetClientSession();
    },
    .release = [](KAutoObject & object) { object.Close(); },
};

constexpr ObjectKind transfer_memory_kind{
    .name = "transfer memory",
    .matches = [](ObjectGraph & graph, KAutoObject & object) {
        const KTransferMemory * const memory = object.DynamicCast<KTransferMemory *>();
        return memory && memory->GetOwner() == &graph.Process();
    },
    .describe = [](Archive & ar, KAutoObject & object) { As<KTransferMemory>(object).Serialize(ar); },
    .make = [](Archive & ar) -> KAutoObject * {
        KernelCore & kernel = ar.Graph().System().Kernel();
        CountObject(ar.Graph().Process(), LimitableResource::TransferMemoryCountMax);
        KTransferMemory * const memory = KTransferMemory::Create(kernel);
        memory->Serialize(ar);
        KTransferMemory::Register(kernel, memory);
        return memory;
    },
    .release = [](KAutoObject & object) { object.Close(); },
};

constexpr std::array kinds{&process_kind, &thread_kind, &session_kind, &event_kind, &readable_event_kind, &left_event_kind, &system_memory_kind, &transfer_memory_kind};

} // namespace

const ObjectKind * FindKind(ObjectGraph & graph, KAutoObject & object)
{
    const decltype(kinds)::const_iterator kind = std::ranges::find_if(kinds, [&](const ObjectKind * candidate) { return candidate->matches(graph, object); });
    return kind == kinds.end() ? nullptr : *kind;
}

const ObjectKind * KindNamed(const std::string & name)
{
    const decltype(kinds)::const_iterator kind = std::ranges::find_if(kinds, [&](const ObjectKind * candidate) { return candidate->name == name; });
    return kind == kinds.end() ? nullptr : *kind;
}

KSession * CreateSession(KernelCore & kernel)
{
    CountObject(GetCurrentProcess(kernel), LimitableResource::SessionCountMax);
    KSession * const session = KSession::Create(kernel);
    session->Initialize(nullptr, 0);
    KSession::Register(kernel, session);
    return session;
}

void SendRequest(Core::System & system, KProcess & process, Service::SessionRequestHandler & target, Replay & replay)
{
    KernelCore & kernel = system.Kernel();
    Service::ServerManager & server = *system.Origins().FindServer(replay.request->ServiceName())->manager;
    const std::shared_ptr<Service::SessionRequestManager> manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    manager->SetSessionHandler(target.shared_from_this());
    if (replay.request->is_domain)
    {
        manager->ConvertToDomain();
    }

    // The request needs a session, but nothing is sent through it.
    KSession * const session = CreateSession(kernel);
    std::vector<std::shared_ptr<Service::SessionRequestHandler>> handlers;
    {
        std::array<std::uint32_t, Request::CommandWords> command = replay.request->command;
        Service::HLERequestContext context{kernel, process.GetCoreMemory(), &session->GetServerSession(), replay};
        context.SetSessionRequestManager(manager);
        context.PopulateFromIncomingCommandBuffer(command.data());
        target.HandleSyncRequest(session->GetServerSession(), context);
        // The context drops what it returns when it goes.
        handlers = replay.handlers;
    }
    replay.handlers = std::move(handlers);
    session->GetClientSession().Close();
    session->GetServerSession().Close();
}

} // namespace SaveState
