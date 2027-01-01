// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>

#include "core/hle/ipc.h"
#include "core/hle/kernel/svc_results.h"
#include "core/hle/result.h"
#include "common/scope_exit.h"

static void Require(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        std::exit(1);
    }
}

#undef UNIMPLEMENTED_MSG
#define UNIMPLEMENTED_MSG(...) Require(false, "unexpected command type")

namespace IPC {
constexpr Result ResultSessionClosed{ErrorModule::HIPC, 301};
}

struct ClientRequest {
    std::optional<Result> wait_result;
    bool reply_written{};
};

struct FakeGlobalSchedulerContext {
    int BeginHle() {
        return 0;
    }

    uint64_t EndHle(int) {
        return 0;
    }
};

struct FakeKernel {
    FakeGlobalSchedulerContext scheduler_context;

    FakeGlobalSchedulerContext& GlobalSchedulerContext() {
        return scheduler_context;
    }
};

struct FakeCoreTiming {
    std::chrono::nanoseconds GetGlobalTimeNs() const {
        return {};
    }
};

namespace Service {
class HLERequestContext;
}

namespace Kernel {

class KSynchronizationObject {
public:
    static Result Wait(FakeKernel&, int32_t*, KSynchronizationObject**, int32_t, int64_t) {
        Require(false, "only requests without a completion time are modelled");
        return ResultSuccess;
    }
};

// Follows KServerSession: SendReply ends the client's wait, and Destroy (the last Close) ends a
// request the server has not answered with ResultSessionClosed, as CleanupRequests does.
class KServerSession {
public:
    void Open() {
        ++references;
    }

    void Close() {
        if (--references == 0) {
            destroyed = true;
            EndCurrentRequest(ResultSessionClosed);
        }
    }

    Result SendReplyHLE(Service::HLERequestContext& context);

    ClientRequest* current{};
    bool client_closed{};
    bool destroyed{};

private:
    void EndCurrentRequest(Result result) {
        if (current != nullptr) {
            current->wait_result = result;
            current = nullptr;
        }
    }

    int references{1};
};

} // namespace Kernel

struct FakeEvent {
    Kernel::KSynchronizationObject readable;

    Kernel::KSynchronizationObject& GetReadableEvent() {
        return readable;
    }

    void Signal() {}
};

namespace Service {

class HLERequestContext {
public:
    HLERequestContext(Kernel::KServerSession& session_, IPC::CommandType type_)
        : session{session_}, type{type_} {
        session.Open();
    }

    ~HLERequestContext() {
        session.Close();
    }

    IPC::CommandType GetCommandType() const {
        return type;
    }

    bool IsTipc() const {
        return type >= IPC::CommandType::TIPC_CommandRegion;
    }

    void SetCompletionTime(uint64_t time) {
        completion_time = time;
    }

    uint64_t GetCompletionTime() const {
        return completion_time;
    }

    void SetIsDeferred(bool deferred = true) {
        is_deferred = deferred;
    }

    bool GetIsDeferred() const {
        return is_deferred;
    }

    std::optional<Result> response;

private:
    Kernel::KServerSession& session;
    IPC::CommandType type;
    uint64_t completion_time{};
    bool is_deferred{};
};

} // namespace Service

Result Kernel::KServerSession::SendReplyHLE(Service::HLERequestContext& context) {
    if (client_closed) {
        current = nullptr;
        return ResultSessionClosed;
    }
    current->reply_written = context.response.has_value();
    EndCurrentRequest(ResultSuccess);
    return ResultSuccess;
}

namespace IPC {
class ResponseBuilder {
public:
    ResponseBuilder(Service::HLERequestContext& context_, uint32_t) : context{context_} {}

    void Push(Result result) {
        context.response = result;
    }

private:
    Service::HLERequestContext& context;
};
} // namespace IPC

namespace Service {

struct FakeServiceManager {
    void InvokeControlRequest(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }
};

struct FakeSystem {
    FakeKernel kernel;
    FakeCoreTiming core_timing;
    FakeServiceManager service_manager;

    FakeKernel& Kernel() {
        return kernel;
    }

    FakeCoreTiming& CoreTiming() {
        return core_timing;
    }

    FakeServiceManager& ServiceManager() {
        return service_manager;
    }
};

class ServiceFrameworkBase {
public:
    explicit ServiceFrameworkBase(FakeSystem& system_) : system{system_} {}

    Result HandleSyncRequest(Kernel::KServerSession& session, HLERequestContext& ctx);

    std::unique_lock<std::mutex> LockService() {
        return std::unique_lock{lock};
    }

    void InvokeRequest(HLERequestContext& ctx) {
        if (defer_requests) {
            ctx.SetIsDeferred();
            return;
        }
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void InvokeRequestTipc(HLERequestContext& ctx) {
        InvokeRequest(ctx);
    }

    bool defer_requests{};

private:
    FakeSystem& system;
    std::mutex lock;
};

#include "handle_sync_request.inc"

class SessionRequestManager {
public:
    explicit SessionRequestManager(ServiceFrameworkBase& service_) : service{service_} {}

    Result CompleteSyncRequest(Kernel::KServerSession* server_session, HLERequestContext& context) {
        return service.HandleSyncRequest(*server_session, context);
    }

private:
    ServiceFrameworkBase& service;
};

class Session {
public:
    Session(Kernel::KServerSession& server_session_, SessionRequestManager& manager_)
        : server_session{server_session_}, manager{std::addressof(manager_)} {}

    ~Session() {
        server_session.Close();
    }

    Kernel::KServerSession* GetNativeHandle() {
        return std::addressof(server_session);
    }

    SessionRequestManager*& GetManager() {
        return manager;
    }

    std::shared_ptr<HLERequestContext>& GetContext() {
        return context;
    }

private:
    Kernel::KServerSession& server_session;
    SessionRequestManager* manager;
    std::shared_ptr<HLERequestContext> context;
};

class ServerManager {
public:
    explicit ServerManager(FakeSystem& system) : m_system{system} {}

    Result CompleteSyncRequest(Session* session);

    void DestroySession(Session* session) {
        destroyed_session = true;
        delete session;
    }

    void LinkToDeferredList(Session*) {
        relinked_session = true;
    }

    void SetContext(Session& session, std::shared_ptr<HLERequestContext> context) {
        session.GetContext().swap(context);
    }

    bool destroyed_session{};
    bool relinked_session{};
    std::list<Session*> m_deferred_sessions{};

private:
    FakeSystem& m_system;
    FakeEvent shutdown_event;
    FakeEvent* m_shutdown_event{std::addressof(shutdown_event)};
    FakeEvent* m_deferral_event{};
    std::mutex m_deferred_list_mutex{};
    std::atomic<uint64_t> m_deferral_generation{};
    std::stop_source m_stop_source{};
};

#include "complete_sync_request.inc"

} // namespace Service

namespace {

struct Fixture {
    Service::FakeSystem system;
    Service::ServiceFrameworkBase service{system};
    Service::SessionRequestManager manager{service};
    Service::ServerManager server_manager{system};
    Kernel::KServerSession server_session;
    Service::Session* session{new Service::Session(server_session, manager)};
    ClientRequest client;

    ~Fixture() {
        if (!server_manager.destroyed_session) {
            delete session;
        }
    }

    Result Send(IPC::CommandType type) {
        client = {};
        server_session.current = std::addressof(client);
        session->GetContext() = std::make_shared<Service::HLERequestContext>(server_session, type);
        return server_manager.CompleteSyncRequest(session);
    }
};

void TestCloseEndsRequestWithSessionClosed(IPC::CommandType type) {
    Fixture f;
    Require(R_SUCCEEDED(f.Send(type)), "the server handles a close request");
    Require(f.client.wait_result == Kernel::ResultSessionClosed,
            "the client's close request ends with the kernel's session closed result");
    Require(!f.client.reply_written, "a close request is not replied to");
    Require(f.server_manager.destroyed_session && f.server_session.destroyed,
            "a close request destroys the server session");
    Require(!f.server_manager.relinked_session, "a closed session receives no more requests");
}

void TestRequestIsAnswered(IPC::CommandType type) {
    Fixture f;
    Require(R_SUCCEEDED(f.Send(type)), "the server handles a request");
    Require(f.client.wait_result == ResultSuccess, "the client's request succeeds");
    Require(f.client.reply_written, "the request is replied to");
    Require(f.server_manager.relinked_session && !f.server_manager.destroyed_session,
            "the session keeps receiving requests");
    Require(!f.server_session.destroyed, "the server session stays open");
}

void TestDeferredRequestIsAnsweredLater() {
    Fixture f;
    f.service.defer_requests = true;
    Require(R_SUCCEEDED(f.Send(IPC::CommandType::Request)), "the server defers a request");
    Require(!f.client.wait_result, "a deferred request is not answered yet");
    Require(f.server_manager.m_deferred_sessions.size() == 1, "the session waits for its deferral");

    f.service.defer_requests = false;
    f.server_manager.m_deferred_sessions.clear();
    Require(R_SUCCEEDED(f.server_manager.CompleteSyncRequest(f.session)),
            "the server completes the deferred request");
    Require(f.client.wait_result == ResultSuccess && f.client.reply_written,
            "the deferred request is answered with success");
    Require(f.server_manager.relinked_session && !f.server_session.destroyed,
            "the session stays open after a deferred request");
}

void TestReplyAfterClientClosedDestroysSession() {
    Fixture f;
    f.server_session.client_closed = true;
    Require(R_SUCCEEDED(f.Send(IPC::CommandType::Request)),
            "the server handles a request whose client has gone");
    Require(f.server_manager.destroyed_session && f.server_session.destroyed,
            "a session closed by its client is destroyed");
    Require(!f.server_manager.relinked_session, "a session closed by its client is not relinked");
}

} // namespace

int main() {
    TestCloseEndsRequestWithSessionClosed(IPC::CommandType::Close);
    TestCloseEndsRequestWithSessionClosed(IPC::CommandType::TIPC_Close);
    TestRequestIsAnswered(IPC::CommandType::Request);
    TestRequestIsAnswered(IPC::CommandType::Control);
    TestRequestIsAnswered(static_cast<IPC::CommandType>(
        static_cast<uint32_t>(IPC::CommandType::TIPC_CommandRegion) + 1));
    TestDeferredRequestIsAnsweredLater();
    TestReplyAfterClientClosedDestroysSession();
    std::puts("close request tests passed");
    return 0;
}
