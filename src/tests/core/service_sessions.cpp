// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-FileCopyrightText: Copyright 2026 the ScarletNX contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/scope_exit.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_server_port.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/svc_results.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/nx2_gsv.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/service.h"
#include "core/hle/service/sm/sm.h"
#include "tests/audio_core/sysmix_test_context.h"

namespace {

constexpr Result TestError{ErrorModule::Kernel, 1};

class Child final : public Service::ServiceFramework<Child> {
public:
    explicit Child(Core::System& system_) : ServiceFramework{system_, "test:child"} {}
};

class ChildWithEvent final : public Service::ServiceFramework<ChildWithEvent> {
public:
    explicit ChildWithEvent(Core::System& system_)
        : ServiceFramework{system_, "test:child_with_event"}, service_context{system_, "test"},
          event{service_context.CreateEvent("test:event")} {}
    ~ChildWithEvent() override {
        service_context.CloseEvent(event);
    }

    Service::KernelHelpers::ServiceContext service_context;
    Kernel::KEvent* event;
};

class Parent final : public Service::ServiceFramework<Parent> {
public:
    explicit Parent(Core::System& system_) : ServiceFramework{system_, "test:parent"} {
        static const FunctionInfo functions[] = {
            {0, D<&Parent::Open>, "Open"},
            {1, D<&Parent::Fail>, "Fail"},
            {2, &Parent::OpenWithEvent, "OpenWithEvent"},
            {3, D<&Parent::OpenTwo>, "OpenTwo"},
            {4, &Parent::OpenPastTheEnd, "OpenPastTheEnd"},
            {5, &Parent::OpenRawPastTheEnd, "OpenRawPastTheEnd"},
            {6, &Parent::OpenTwoPastTheEnd, "OpenTwoPastTheEnd"},
        };
        RegisterHandlers(functions);
    }

private:
    Result Open(Service::Out<Service::SharedPointer<Child>> out) {
        *out = std::make_shared<Child>(system);
        R_SUCCEED();
    }
    Result Fail(Service::Out<Service::SharedPointer<Child>>) {
        R_THROW(TestError);
    }
    void OpenWithEvent(Service::HLERequestContext& ctx) {
        auto child = std::make_shared<ChildWithEvent>(system);
        IPC::ResponseBuilder rb{ctx, 2, 1, 1};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, child->event->GetReadableEvent());
        rb.PushIpcInterface(ctx, std::move(child));
    }
    Result OpenTwo(Service::Out<Service::SharedPointer<Child>> out,
                   Service::Out<Service::SharedPointer<Child>> out_second) {
        *out = std::make_shared<Child>(system);
        *out_second = std::make_shared<Child>(system);
        R_SUCCEED();
    }
    static void ReadPastTheEnd(Service::HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        rp.Skip(IPC::COMMAND_BUFFER_LENGTH, false);
        CHECK(rp.Pop<u32>() == 0);
    }
    void OpenPastTheEnd(Service::HLERequestContext& ctx) {
        ReadPastTheEnd(ctx);
        IPC::ResponseBuilder rb{ctx, 2, 0, 1};
        rb.Push(ResultSuccess);
        rb.PushIpcInterface(ctx, std::make_shared<Child>(system));
    }
    void OpenRawPastTheEnd(Service::HLERequestContext& ctx) {
        ReadPastTheEnd(ctx);
        Service::ReturnRawSession(system, ctx, std::make_shared<Child>(system));
    }
    void OpenTwoPastTheEnd(Service::HLERequestContext& ctx) {
        ReadPastTheEnd(ctx);
        IPC::ResponseBuilder rb{ctx, 2, 0, 2};
        rb.Push(ResultSuccess);
        rb.PushIpcInterface(ctx, std::make_shared<Child>(system));
        rb.PushIpcInterface(ctx, std::make_shared<Child>(system));
    }
};

/// Writes its replies although the test's system isn't powered on.
class AnsweringParent final : public Service::SessionRequestHandler {
public:
    explicit AnsweringParent(Core::System& system)
        : SessionRequestHandler{system.Kernel(), "test:answering"}, parent{system} {}

    Result HandleSyncRequest(Kernel::KServerSession&, Service::HLERequestContext& ctx) override {
        parent.InvokeRequest(ctx);
        (void)ctx.WriteToOutgoingCommandBuffer();
        return ResultSuccess;
    }

private:
    Parent parent;
};

struct Reply {
    Result result;
    Kernel::Handle handle;
    Kernel::Handle second{};
};

/// A game process whose requests go to services run by `server`.
class Client {
public:
    Client() {
        auto& process = *context.process;
        process.GetPageTable().GetImpl().entries.GetAndFault(0).Store(
            false, Common::PageType::Memory, 1, reinterpret_cast<uintptr_t>(tls.data()));
        REQUIRE(process
                    .Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                                kernel.GetSystemResourceLimit(), false)
                    .IsSuccess());
        REQUIRE(process.GetHandleTable().Initialize(kernel, 32).IsSuccess());
        Kernel::KAutoObject::Create(&thread);
        REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &thread, &process)
                    .IsSuccess());
        previous_thread = Kernel::GetCurrentThreadPointer(kernel);
        kernel.SetCurrentEmuThread(&thread);
        server.emplace(context.system);
        server_thread =
            kernel.RunOnHostCoreProcess("sessions-test", [this] { server->LoopProcess(); });
        manager = std::make_shared<Service::SessionRequestManager>(kernel, *server);
        sessions_before = Sessions();
    }

    ~Client() {
        auto& process = *context.process;
        process.GetHandleTable().Finalize(kernel);
        server.reset();
        server_thread.join();
        process.UnregisterThread(kernel, &thread);
        process.Close(kernel);
        kernel.SetCurrentEmuThread(previous_thread);
        kernel.UnregisterKernelObject(&thread);
        process.GetResourceLimit()->Close(kernel);
    }

    Reply CallTipc(Service::ServiceFrameworkBase& service, u32 command,
                   std::array<char, 8> name = {}) {
        IPC::CommandHeader header{};
        header.raw_low = static_cast<u32>(IPC::CommandType::TIPC_CommandRegion) + command;
        header.data_size.Assign(8);
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        std::memcpy(words.data(), &header, sizeof(header));
        std::memcpy(words.data() + 2, name.data(), name.size());
        Send(words, [&](auto& request) { service.InvokeRequestTipc(request); });
        return {Result{tls[4]}, tls[3]};
    }

    Reply CallCmif(Service::ServiceFrameworkBase& service, u32 command) {
        SendCmif(service, command);
        REQUIRE(tls[4] == 0x4f434653); // "SFCO"
        return {Result{tls[6]}, tls[3]};
    }

    /// A command that replies with two handles.
    Reply CallCmifPair(Service::ServiceFrameworkBase& service, u32 command) {
        SendCmif(service, command);
        REQUIRE(tls[8] == 0x4f434653); // "SFCO"
        return {Result{tls[10]}, tls[3], tls[4]};
    }

    /// Leaves room for this many more handles.
    void FillHandles(size_t left) {
        auto& handles = context.process->GetHandleTable();
        while (handles.GetCount() + left < handles.GetTableSize()) {
            REQUIRE(handles.Add(kernel, &filling.emplace_back(), &thread).IsSuccess());
        }
    }

    void DropFilling() {
        for (const Kernel::Handle handle : filling) {
            REQUIRE(Close(handle));
        }
        filling.clear();
    }

    size_t Handles() const {
        return context.process->GetHandleTable().GetCount();
    }

    /// A session whose requests go through the kernel to the server.
    Kernel::KClientSession& Connect(Service::SessionRequestHandlerPtr handler) {
        auto session_manager = std::make_shared<Service::SessionRequestManager>(kernel, *server);
        session_manager->SetSessionHandler(std::move(handler));
        Kernel::KClientSession* session{};
        REQUIRE(Service::CreateSession(&session, kernel, *server, std::move(session_manager))
                    .IsSuccess());
        return *session;
    }

    static std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> CmifRequest(u32 command) {
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(8);
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        std::memcpy(words.data(), &header, sizeof(header));
        words[4] = 0x49434653; // "SFCI"
        words[6] = command;
        return words;
    }

    /// Sends a request as a guest thread does. The reply is in Message().
    Result Send(Kernel::KClientSession& session, u32 command) {
        const auto words = CmifRequest(command);
        tls.fill(0xa5a5a5a5);
        std::memcpy(tls.data(), words.data(), sizeof(words));
        return session.SendSyncRequest(kernel, 0, 0);
    }

    std::span<const u32, IPC::COMMAND_BUFFER_LENGTH> Message() const {
        return std::span{tls}.first<IPC::COMMAND_BUFFER_LENGTH>();
    }

    bool Close(Kernel::Handle handle) {
        return context.process->GetHandleTable().Remove(kernel, handle);
    }

    s64 Sessions() const {
        return kernel.GetSystemResourceLimit()->GetCurrentValue(
            Kernel::LimitableResource::SessionCountMax);
    }

    /// The server drops its end of a closed session on its own thread.
    bool SessionsReturn() const {
        return SessionsReturn(sessions_before);
    }
    bool SessionsReturn(s64 expected) const {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (Sessions() != expected) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::yield();
        }
        return true;
    }

    SysmixTests::Context context;
    Kernel::KernelCore& kernel{context.system.Kernel()};

private:
    void SendCmif(Service::ServiceFrameworkBase& service, u32 command) {
        auto words = CmifRequest(command);
        Send(words, [&](auto& request) { service.InvokeRequest(request); });
    }

    template <typename Func>
    void Send(std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH>& words, Func&& invoke) {
        tls.fill(0xa5a5a5a5);
        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &thread};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        invoke(request);
        REQUIRE(request.WriteToOutgoingCommandBuffer().IsSuccess());
    }

    alignas(0x1000) std::array<u32, 0x400> tls{};
    Kernel::KThread thread{kernel};
    Kernel::KThread* previous_thread{};
    std::optional<Service::ServerManager> server;
    std::jthread server_thread;
    std::shared_ptr<Service::SessionRequestManager> manager;
    s64 sessions_before{};
    std::vector<Kernel::Handle> filling;
};

constexpr u32 OpenVideoDecoderSession = 902;

} // Anonymous namespace

// Adapted from ScarletNX tests/sm_service.c at e1ceb819bd2b48d11322bafc7852584c6c0a5c84.
TEST_CASE("SM rejects nonzero padding without opening a service session", "[core][service][sm]") {
    Client client;
    Service::SM::ServiceManager services{client.kernel};
    Service::SM::SM sm{services, client.context.system};
    REQUIRE(client.CallCmif(sm, 0).result == ResultSuccess);
    Kernel::KServerPort* short_port{};
    Kernel::KServerPort* full_port{};
    REQUIRE(services.RegisterService(&short_port, "set", 4, {}).IsSuccess());
    SCOPE_EXIT { short_port->Close(client.kernel); };
    REQUIRE(services.RegisterService(&full_port, "appletOE", 1, {}).IsSuccess());
    SCOPE_EXIT { full_port->Close(client.kernel); };

    constexpr Result invalid_name{ErrorModule::SM, 6};
    const auto before = client.Handles();
    for (const auto name : {std::array<char, 8>{}, std::array<char, 8>{'s', 'e', 0, 't'},
                            std::array<char, 8>{'s', 'e', 't', 0, 0, 0, 0, 1}}) {
        const auto reply = client.CallTipc(sm, 1, name);
        CHECK(reply.result == invalid_name);
        CHECK(reply.handle == 0);
        CHECK(client.Handles() == before);
    }
    for (const auto name : {std::array<char, 8>{'s', 'e', 't'},
                            std::array<char, 8>{'a', 'p', 'p', 'l', 'e', 't', 'O', 'E'}}) {
        const auto reply = client.CallTipc(sm, 1, name);
        REQUIRE(reply.result == ResultSuccess);
        REQUIRE(client.Close(reply.handle));
    }
}

TEST_CASE("A closed Switch 2 graphics session returns to the kernel", "[core][service][sessions]") {
    Client client;
    Service::INx2GraphicsSystemSession gsv{client.context.system};
    // More than the kernel has.
    for (u32 i = 0; i < 1200; ++i) {
        const Reply reply = client.CallTipc(gsv, OpenVideoDecoderSession);
        REQUIRE(reply.result == ResultSuccess);
        REQUIRE(client.Close(reply.handle));
        REQUIRE(client.SessionsReturn());
    }
}

TEST_CASE("A failed service command leaves no session behind", "[core][service][sessions]") {
    Client client;
    Parent parent{client.context.system};
    const Reply failed = client.CallCmif(parent, 1);
    CHECK(failed.result == TestError);
    CHECK(failed.handle == 0);
    CHECK(client.SessionsReturn());

    const Reply opened = client.CallCmif(parent, 0);
    CHECK(opened.result == ResultSuccess);
    CHECK(client.Close(opened.handle));
    CHECK(client.SessionsReturn());
}

TEST_CASE("A refused request gives back the session that its command opened",
          "[core][service][sessions]") {
    Client client;
    Parent parent{client.context.system};
    auto& kernel = client.kernel;
    auto& handles = client.context.process->GetHandleTable();
    const u32 command = GENERATE(4u, 5u, 6u);
    CAPTURE(command);
    const auto check = [&] {
        const size_t handles_before = handles.GetCount();
        const Reply reply = client.CallCmif(parent, command);
        CHECK(reply.result == IPC::ResultInvalidCmifRequest);
        CHECK(reply.handle == 0);
        CHECK(handles.GetCount() == handles_before);
    };

    SECTION("with sessions left") {
        check();
    }
    SECTION("with no room for a handle") {
        Service::KernelHelpers::ServiceContext service_context{client.context.system, "test"};
        Kernel::KEvent* const event = service_context.CreateEvent("test:event");
        std::vector<Kernel::Handle> added;
        while (handles.GetCount() < handles.GetTableSize()) {
            REQUIRE(
                handles.Add(kernel, &added.emplace_back(), &event->GetReadableEvent()).IsSuccess());
        }
        check();
        for (const Kernel::Handle handle : added) {
            CHECK(client.Close(handle));
        }
        service_context.CloseEvent(event);
    }
    SECTION("with one session left or none") {
        // The reply is still the one for the request. With one left, a command that opens two gets
        // only the first.
        auto& limit = *kernel.GetSystemResourceLimit();
        const s64 left = GENERATE(0, 1);
        CAPTURE(left);
        const s64 taken = limit.GetFreeValue(Kernel::LimitableResource::SessionCountMax) - left;
        REQUIRE(limit.Reserve(kernel, Kernel::LimitableResource::SessionCountMax, taken));
        check();
        limit.Release(kernel, Kernel::LimitableResource::SessionCountMax, taken);
    }
    CHECK(client.SessionsReturn());
}

TEST_CASE("A service without a session left replies with the kernel's error",
          "[core][service][sessions]") {
    Client client;
    auto& kernel = client.kernel;
    Service::INx2GraphicsSystemSession gsv{client.context.system};
    Parent parent{client.context.system};
    const auto check = [&](Result expected) {
        for (const Reply& reply :
             {client.CallTipc(gsv, OpenVideoDecoderSession), client.CallCmif(parent, 0)}) {
            CHECK(reply.result == expected);
            CHECK(reply.handle == 0);
        }
        CHECK(client.SessionsReturn());
    };

    SECTION("no session object") {
        std::vector<Kernel::KSession*> sessions;
        while (auto* const session = Kernel::KSession::Create(kernel)) {
            sessions.push_back(session);
        }
        SCOPE_EXIT {
            for (auto* const session : sessions) {
                session->Close(kernel);
            }
        };
        check(Kernel::ResultOutOfResource);

        const Reply with_event = client.CallCmifPair(parent, 2);
        CHECK(with_event.result == Kernel::ResultOutOfResource);
        CHECK(with_event.handle == 0);
        CHECK(with_event.second == 0);

        // One left: the first interface gets it, and gives it back when the second gets none.
        sessions.back()->Close(kernel);
        sessions.pop_back();
        const Reply two = client.CallCmifPair(parent, 3);
        CHECK(two.result == Kernel::ResultOutOfResource);
        CHECK(two.handle == 0);
        CHECK(two.second == 0);
        CHECK(client.SessionsReturn());
    }
    SECTION("the process has reached its limit") {
        auto& limit = *kernel.GetSystemResourceLimit();
        const s64 left = limit.GetFreeValue(Kernel::LimitableResource::SessionCountMax);
        REQUIRE(limit.Reserve(kernel, Kernel::LimitableResource::SessionCountMax, left));
        const auto release = [&] {
            limit.Release(kernel, Kernel::LimitableResource::SessionCountMax, left);
        };
        const Reply raw = client.CallTipc(gsv, OpenVideoDecoderSession);
        const Reply child = client.CallCmif(parent, 0);
        release();
        CHECK(raw.result == Kernel::ResultLimitReached);
        CHECK(raw.handle == 0);
        CHECK(child.result == Kernel::ResultLimitReached);
        CHECK(child.handle == 0);
        CHECK(client.SessionsReturn());
    }
}

TEST_CASE("A reply whose handles the caller has no room for leaves nothing behind",
          "[core][service][sessions]") {
    Client client;
    auto& session = client.Connect(std::make_shared<AnsweringParent>(client.context.system));
    const s64 connected = client.Sessions();
    struct Case {
        u32 command;
        size_t handles; ///< In the reply
    };
    // One session; an event to copy and a session; two sessions.
    const Case tried = GENERATE(Case{0, 1}, Case{2, 2}, Case{3, 2});
    CAPTURE(tried.command);

    for (size_t left = 0; left < tried.handles; ++left) {
        CAPTURE(left);
        client.FillHandles(left);
        const size_t handles = client.Handles();
        // As from the kernel's own replies: the request itself fails. No reply is written.
        CHECK(client.Send(session, tried.command) == Kernel::ResultOutOfHandles);
        CHECK(std::ranges::equal(client.Message(), Client::CmifRequest(tried.command)));
        CHECK(client.Handles() == handles);
        CHECK(client.SessionsReturn(connected));
        client.DropFilling();
    }

    // The session goes on, and the same command works once there is room.
    client.FillHandles(tried.handles);
    const size_t handles = client.Handles();
    REQUIRE(client.Send(session, tried.command) == ResultSuccess);
    CHECK(client.Handles() == handles + tried.handles);
    for (size_t i = 0; i < tried.handles; ++i) {
        CHECK(client.Close(client.Message()[3 + i]));
    }
    CHECK(client.SessionsReturn(connected));
    client.DropFilling();

    session.Close(client.kernel);
    CHECK(client.SessionsReturn());
}
