// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/save_state/archive.h"
#include "core/save_state/origin.h"

namespace Common
{
class StateArchive;
}

namespace Core
{
class System;
}

namespace Kernel
{
class KProcess;
class KServerSession;
class KSession;
} // namespace Kernel

namespace Service
{
class SessionRequestManager;
}

namespace SaveState
{

struct ObjectKind;

// The kernel objects and the service handlers that a game can reach. In a state each of them has a
// number. When loading, an object is made when the first pointer to it is read, and gets its content
// after all the objects are made.
class ObjectGraph
{
public:
    // A pointer that can be null has the number 0.
    using Number = std::uint32_t;

    explicit ObjectGraph(Core::System & system, Kernel::KProcess & process);
    ~ObjectGraph();
    ObjectGraph(const ObjectGraph &) = delete;
    ObjectGraph & operator=(const ObjectGraph &) = delete;

    Core::System & System() const
    {
        return m_system;
    }

    Kernel::KProcess & Process() const
    {
        return m_process;
    }

    Number NumberOf(Kernel::KAutoObject * object);
    Number NumberOf(const std::shared_ptr<Service::SessionRequestHandler> & handler);
    Kernel::KAutoObject * ObjectAt(Number number);
    std::shared_ptr<Service::SessionRequestHandler> HandlerAt(Number number);
    void Shared(Archive & ar, void * object, void (*content)(void *, Archive &));
    void Own(Kernel::KAutoObject & object, const Owner & owner);
    // For what has to change while a state is saved: the action puts it back, just before the game goes on.
    void RunAtEnd(std::function<void()> action);

    // Saves every object that has a number, and those that they point to.
    void Save(Common::StateArchive & ar);
    // Makes the handlers again, by the requests that the game got them with. Such a request can write to the
    // memory of the game. The other objects are made when they are asked for.
    void MakeHandlers(Common::StateArchive & ar);
    // Loads the content of the services.
    void LoadHandlers();
    // Loads the content of the objects that were made.
    void LoadObjects();

    // For the kinds of objects (see object_kinds.cpp)
    Number ManagerNumberOf(const Kernel::KServerSession & session);
    Kernel::KSession & MakeSession(Number manager);

private:
    using Blob = std::vector<std::uint8_t>;

    struct ObjectEntry
    {
        Kernel::KAutoObject * object = nullptr;
        const ObjectKind * kind = nullptr;
        std::string kind_name;
        Blob description;
        Blob content;
        // Of an object that belongs to a service
        Owner owner;
        bool is_being_made = false;
        bool has_content = false;

        void Serialize(Common::StateArchive & ar);
    };

    struct HandlerEntry
    {
        std::shared_ptr<Service::SessionRequestHandler> handler;
        Number request = 0;
        std::uint32_t output = 0;
        std::string name;
        Blob content;
        bool has_content = false;

        void Serialize(Common::StateArchive & ar);
    };

    struct RequestEntry
    {
        std::shared_ptr<const Request> request;
        Number target_request = 0;
        std::uint32_t target_output = 0;
        std::vector<Number> objects;

        bool is_made = false;
        bool is_being_made = false;
        std::vector<std::shared_ptr<Service::SessionRequestHandler>> handlers;

        void Serialize(Common::StateArchive & ar);
    };

    // The state of a connection, which clones of the connection share
    struct ManagerEntry
    {
        std::shared_ptr<Service::SessionRequestManager> manager;
        std::string service;
        Blob content;

        void Serialize(Common::StateArchive & ar);
    };

    struct SharedEntry
    {
        Blob content;
        bool has_content = false;

        void Serialize(Common::StateArchive & ar);
    };

    Number NumberOf(const std::shared_ptr<const Request> & request);
    RequestEntry & MakeRequest(Number number);
    void SendAgain(RequestEntry & entry);
    const OriginLog::Server & ServerOf(const std::string & service) const;
    // The owners number the handlers first, then the shared contents.
    Owner OwnerOfHandler(Number number) const;
    Owner OwnerOfShared(Number number) const;
    void FindManagers();
    void FindObjects();
    bool IsAlive(const WeakObject & object) const;
    void SaveObject(Number number);
    void SaveOwners();
    void SaveHandler(Number number);
    void SaveManager(Number number);
    template <typename T>
    static T & At(std::deque<T> & entries, Number number);

    Core::System & m_system;
    Kernel::KProcess & m_process;
    std::vector<std::function<void()>> m_end_actions;

    // A deque keeps the entries in place while making one of them adds others.
    std::deque<ObjectEntry> m_objects;
    std::deque<HandlerEntry> m_handlers;
    std::deque<RequestEntry> m_requests;
    std::deque<ManagerEntry> m_managers;
    std::deque<SharedEntry> m_shared;

    // The objects of the services
    std::map<std::pair<Number, std::uint32_t>, Kernel::KAutoObject *> m_owned;

    // When saving
    std::unordered_map<Kernel::KAutoObject *, Owner> m_owners;
    std::unordered_map<Kernel::KAutoObject *, Number> m_object_numbers;
    std::unordered_map<const Service::SessionRequestHandler *, Number> m_handler_numbers;
    std::unordered_map<const Request *, Number> m_request_numbers;
    std::unordered_map<const Service::SessionRequestManager *, Number> m_manager_numbers;
    std::unordered_map<void *, Number> m_shared_numbers;
    std::unordered_map<const Kernel::KServerSession *, std::shared_ptr<Service::SessionRequestManager>> m_sessions;
    std::unordered_set<const Kernel::KAutoObject *> m_alive;
};

} // namespace SaveState
