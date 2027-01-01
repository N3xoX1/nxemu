// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <future>
#include <list>
#include <mutex>
#include <optional>
#include <vector>

#include "common/polyfill_thread.h"
#include "common/thread.h"
#include <cstdint>
#include "core/hle/result.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/os/multi_wait.h"
#include "core/hle/service/os/mutex.h"

namespace Core {
class System;
}

namespace Kernel {
class KEvent;
class KServerPort;
class KServerSession;
} // namespace Kernel

namespace Service {

class Port;
class Session;

class ServerManager {
public:
    explicit ServerManager(Core::System& system);
    ~ServerManager();

    Result RegisterSession(Kernel::KServerSession* session,
                           std::shared_ptr<SessionRequestManager> manager);
    Result RegisterNamedService(const std::string& service_name,
                                SessionRequestHandlerFactory&& handler_factory,
                                uint32_t max_sessions = 64);
    Result RegisterNamedService(const std::string& service_name,
                                std::shared_ptr<SessionRequestHandler>&& handler,
                                uint32_t max_sessions = 64);
    Result ManageNamedPort(const std::string& service_name,
                           SessionRequestHandlerFactory&& handler_factory, uint32_t max_sessions = 64);
    Result ManageDeferral(Kernel::KEvent** out_event);

    Result LoopProcess();
    void StartAdditionalHostThreads(const char* name, size_t num_threads);

    static void RunServer(std::unique_ptr<ServerManager>&& server);

    /// No request waits or runs, except those that the service put off. The caller holds the
    /// scheduler lock and stopped the threads that send requests.
    bool IsIdle();
    void LogRequests();
    /// Leaves the requests that a service put off as they are, until the end of the hold. Some of
    /// them end with the clock of the host, which goes on while the console is at rest.
    void HoldDeferrals(bool is_held);
    /// Drops the requests that a service put off, of sessions that the game has closed.
    void DropClosedRequests();
    /// Runs the task on a thread of this server, between two requests, and waits for its end.
    /// Exceptions of the task reach the caller.
    void Run(const std::function<void()>& task);
    void VisitSessions(
        const std::function<void(Kernel::KServerSession&,
                                 const std::shared_ptr<SessionRequestManager>&)>& visit);

private:
    void LinkToDeferredList(MultiWaitHolder* holder);
    void LinkDeferred();
    MultiWaitHolder* WaitSignaled();
    Result Process(MultiWaitHolder* holder);
    bool WaitAndProcessImpl();
    Result LoopProcessImpl();

    Result OnPortEvent(Port* port);
    Result OnSessionEvent(Session* session);
    Result OnDeferralEvent();
    void RunTasks();
    Result CompleteSyncRequest(Session* session);
    void SetContext(Session& session, std::shared_ptr<HLERequestContext> context);

private:
    void DestroySession(Session* session);

private:
    Core::System& m_system;
    Mutex m_selection_mutex;

    // Events
    Kernel::KEvent* m_wakeup_event{};
    // Manual-reset, signaled only at shutdown. Completion waits must never
    // consume or clear the selection queue's notification.
    Kernel::KEvent* m_shutdown_event{};
    Kernel::KEvent* m_deferral_event{};

    // Deferred wait list
    std::mutex m_deferred_list_mutex{};
    MultiWait m_deferred_list{};

    // Guest state tracking
    MultiWait m_multi_wait{};
    Common::IntrusiveListBaseTraits<Port>::ListType m_servers{};
    Common::IntrusiveListBaseTraits<Session>::ListType m_sessions{};
    std::list<Session*> m_deferred_sessions{};
    std::vector<std::packaged_task<void()>> m_tasks{};
    std::atomic<uint64_t> m_deferral_generation{};
    bool m_deferrals_held{};
    bool m_deferral_missed{};
    // Threads that handle an event, from its selection to the end of its reply
    std::atomic<int32_t> m_busy_threads{};
    std::optional<MultiWaitHolder> m_wakeup_holder{};
    std::optional<MultiWaitHolder> m_deferral_holder{};

    // Host state tracking
    Common::Event m_stopped{};
    std::vector<std::jthread> m_threads{};
    std::stop_source m_stop_source{};
};

} // namespace Service
