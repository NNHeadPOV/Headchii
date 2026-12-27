// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// A request's reply goes where its message was: the thread's own message area, or the buffer that
// the program sent it with.

#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scoped_resource_reservation.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/svc.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/service.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace Kernel;

constexpr u32 Answer = 0x600DF00D;
constexpr u32 Untouched = 0xA5A5A5A5;

class Window final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

/// Command 0 replies at once. Command 1 waits until it's run a second time.
class Replier final : public Service::ServiceFramework<Replier> {
public:
    Replier(Core::System& system_, KEvent*& deferral_)
        : ServiceFramework{system_, "Replier"}, deferral{deferral_} {
        static const FunctionInfo functions[] = {
            {0, &Replier::Reply, "Reply"},
            {1, &Replier::ReplyLater, "ReplyLater"},
        };
        RegisterHandlers(functions);
    }

private:
    void Reply(Service::HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push(Answer);
    }

    void ReplyLater(Service::HLERequestContext& ctx) {
        if (!waited) {
            waited = true;
            ctx.SetIsDeferred();
            deferral->Signal(kernel);
            return;
        }
        Reply(ctx);
    }

    KEvent*& deferral;
    bool waited{};
};

/// A program with a session to a service, and a buffer of its own.
class Program {
public:
    static constexpr u64 BufferSize = 0x1000;
    using Words = std::array<u32, 64>;

    Program() {
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
        REQUIRE(system.Initialize());
        REQUIRE(KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&bootstrap);
        REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
        process = KProcess::Create(kernel);
        REQUIRE(process);
        REQUIRE(
            process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                .IsSuccess());
        KProcess::Register(kernel, process);
        KProcessAddress start{};
        REQUIRE(process->GetPageTable().SetMaxHeapSize(0x200000).IsSuccess());
        REQUIRE(process->GetPageTable().SetHeapSize(&start, 0x200000).IsSuccess());
        buffer = GetInteger(start);
        // Only a thread of the program has a message area. No core runs it: the test makes its
        // system calls, so it can't make one that waits. The dummy thread makes those.
        KScopedResourceReservation reservation{kernel, process, LimitableResource::ThreadCountMax};
        REQUIRE(reservation.Succeeded());
        thread = KThread::Create(kernel);
        REQUIRE(thread);
        REQUIRE(
            KThread::InitializeUserThread(system, thread, {}, 0, {}, 44, 0, process).IsSuccess());
        reservation.Commit();
        KThread::Register(kernel, thread);
        REQUIRE(ThreadArea() != 0);
        kernel.SetCurrentEmuThread(thread);
        thread->EnableDispatch(kernel);
        KAutoObject::Create(&waiting);
        REQUIRE(KThread::InitializeDummyThread(system, &waiting, process).IsSuccess());
        // The kernel only does this once the process runs.
        REQUIRE(process->GetHandleTable().Initialize(kernel, 64).IsSuccess());

        Handle server{};
        REQUIRE(Svc::CreateSession64(system, &server, &client, false, 0).IsSuccess());
        KServerSession* session{};
        {
            KScopedAutoObject object =
                process->GetHandleTable().GetObject<KServerSession>(kernel, server);
            REQUIRE(object.IsNotNull());
            session = object.GetPointerUnsafe();
            session->Open(kernel);
        }
        REQUIRE(Svc::CloseHandle64(system, server).IsSuccess());
        services.emplace(system);
        REQUIRE(services->ManageDeferral(&deferral).IsSuccess());
        auto manager = std::make_shared<Service::SessionRequestManager>(kernel, *services);
        manager->SetSessionHandler(std::make_shared<Replier>(system, deferral));
        REQUIRE(services->RegisterSession(session, std::move(manager)).IsSuccess());
        loop = kernel.RunOnHostCoreThread("Replier", [this] { services->LoopProcess(); });
    }

    ~Program() {
        services.reset();
        loop = {};
        deferral->Close(kernel);
        process->GetHandleTable().Finalize(kernel);
        kernel.SetCurrentEmuThread(&bootstrap);
        kernel.GlobalSchedulerContext().RemoveThread(thread);
        thread->Close(kernel);
        process->UnregisterThread(kernel, &waiting);
        kernel.UnregisterKernelObject(&waiting);
        // One reference is the dummy thread's and the other is from creating the process.
        process->Close(kernel);
        process->Close(kernel);
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
        Settings::values.renderer_backend.SetValue(backend);
    }

    static Words Request(u32 command) {
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(8);
        Words words{};
        std::memcpy(words.data(), &header, sizeof(header));
        words[4] = 0x49434653; // "SFCI"
        words[6] = command;
        return words;
    }

    void Write(u64 address, const Words& words) {
        process->GetMemory().WriteBlock(address, words.data(), sizeof(words));
    }
    Words Read(u64 address) {
        Words words{};
        process->GetMemory().ReadBlock(address, words.data(), sizeof(words));
        return words;
    }
    /// Whether the event of a request is signaled, once the service had time to reply.
    bool Signaled(KReadableEvent& event) {
        const auto signaled = [&] {
            KScopedSchedulerLock lock{kernel};
            return event.IsSignaled(kernel);
        };
        for (u32 i = 0; i < 10'000 && !signaled(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return signaled();
    }
    u64 ThreadArea() const {
        return GetInteger(thread->GetTlsAddress());
    }

    const Settings::RendererBackend backend{Settings::values.renderer_backend.GetValue()};
    ScopedSystemTestContext environment;
    Window window;
    Core::System system;
    KernelCore& kernel{system.Kernel()};
    KThread bootstrap{kernel};
    KThread waiting{kernel};
    KThread* thread{};
    KProcess* process{};
    KEvent* deferral{};
    std::optional<Service::ServerManager> services;
    std::jthread loop;
    Handle client{};
    u64 buffer{};
};

bool HasReply(const Program::Words& words) {
    return words[4] == 0x4F434653 /* "SFCO" */ && words[6] == 0 && words[8] == Answer;
}

} // Anonymous namespace

TEST_CASE("A service's reply goes where the request came from", "[core][kernel][hle_reply]") {
    Program program;
    auto& system = program.system;
    auto& kernel = program.kernel;
    const bool deferred = GENERATE(false, true);
    CAPTURE(deferred);
    const auto request = Program::Request(deferred ? 1 : 0);
    Program::Words other{};
    other.fill(Untouched);

    SECTION("the thread's own area") {
        program.Write(program.ThreadArea(), request);
        program.Write(program.buffer, other);
        // As the synchronous call, but with an event instead of a wait.
        auto* const event = KEvent::Create(kernel);
        REQUIRE(event);
        event->Initialize(kernel, nullptr);
        KEvent::Register(kernel, event);
        {
            KScopedAutoObject session =
                program.process->GetHandleTable().GetObject<KClientSession>(kernel, program.client);
            REQUIRE(session.IsNotNull());
            REQUIRE(session->SendAsyncRequest(kernel, event, 0, 0).IsSuccess());
        }
        CHECK(program.Signaled(event->GetReadableEvent()));
        event->GetReadableEvent().Close(kernel);
        event->Close(kernel);
        CHECK(HasReply(program.Read(program.ThreadArea())));
        CHECK((program.Read(program.buffer) == other));
    }
    SECTION("a buffer") {
        program.Write(program.buffer, request);
        program.Write(program.ThreadArea(), other);
        SECTION("synchronous") {
            kernel.SetCurrentEmuThread(&program.waiting);
            CHECK(Svc::SendSyncRequestWithUserBuffer64(system, program.buffer, Program::BufferSize,
                                                       program.client)
                      .IsSuccess());
            kernel.SetCurrentEmuThread(program.thread);
        }
        SECTION("asynchronous") {
            Handle handle{};
            REQUIRE(Svc::SendAsyncRequestWithUserBuffer64(system, &handle, program.buffer,
                                                          Program::BufferSize, program.client)
                        .IsSuccess());
            KScopedAutoObject event =
                program.process->GetHandleTable().GetObject<KReadableEvent>(kernel, handle);
            REQUIRE(event.IsNotNull());
            CHECK(program.Signaled(*event.GetPointerUnsafe()));
        }
        CHECK(HasReply(program.Read(program.buffer)));
        CHECK((program.Read(program.ThreadArea()) == other));
    }
}
