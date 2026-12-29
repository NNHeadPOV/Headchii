// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The message of an asynchronous request stays in the caller's buffer until the request ends. The
// kernel checks the buffer and locks it for that time, so that it can't go away.

#include <array>
#include <cstring>
#include <memory>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/svc.h"
#include "core/hle/kernel/svc_results.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/server_manager.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace Kernel;

class Window final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

/// A process that holds both ends of a session, and a heap with a buffer for each.
class Caller {
public:
    static constexpr u64 BufferSize = 0x2000;
    static constexpr u64 HeapSize = 0x200000;

    Caller() {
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
        REQUIRE(process->GetPageTable().SetMaxHeapSize(HeapSize).IsSuccess());
        REQUIRE(process->GetPageTable().SetHeapSize(&start, HeapSize).IsSuccess());
        message = GetInteger(start);
        server_message = message + BufferSize;
        KAutoObject::Create(&thread);
        REQUIRE(KThread::InitializeDummyThread(system, &thread, process).IsSuccess());
        kernel.SetCurrentEmuThread(&thread);
        // The kernel only does this once the process runs.
        REQUIRE(process->GetHandleTable().Initialize(kernel, 64).IsSuccess());
        REQUIRE(Svc::CreateSession64(system, &server, &client, false, 0).IsSuccess());
        handles = Handles();
        events = Events();
    }

    ~Caller() {
        process->GetHandleTable().Finalize(kernel);
        process->UnregisterThread(kernel, &thread);
        kernel.SetCurrentEmuThread(&bootstrap);
        kernel.UnregisterKernelObject(&thread);
        // One reference is the thread's and the other is from creating the process.
        process->Close(kernel);
        process->Close(kernel);
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
        Settings::values.renderer_backend.SetValue(backend);
    }

    Result Send(u64 address, u64 size) {
        return Svc::SendAsyncRequestWithUserBuffer64(system, &event, address, size, client);
    }

    /// A request for command 0; `words` is how much data its header says there is.
    void WriteRequest(u32 words = 8) {
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(words);
        std::array<u32, 16> data{};
        std::memcpy(data.data(), &header, sizeof(header));
        data[4] = 0x49434653; // "SFCI"
        process->GetMemory().WriteBlock(message, data.data(), sizeof(data));
    }

    bool Locked() const {
        KMemoryInfo info;
        Svc::PageInfo page;
        REQUIRE(process->GetPageTable().QueryInfo(&info, &page, message).IsSuccess());
        return True(info.m_attribute & KMemoryAttribute::Locked);
    }

    bool Ended() {
        s32 index{};
        process->GetMemory().WriteBlock(server_message + BufferSize, &event, sizeof(event));
        return Svc::WaitSynchronization64(system, &index, server_message + BufferSize, 1, 0)
            .IsSuccess();
    }

    /// What a server in the game does: replies to `target`, if it is one, and takes a request.
    Result ReplyAndReceive(Handle target) {
        s32 index{};
        process->GetMemory().WriteBlock(server_message + BufferSize, &server, sizeof(server));
        return Svc::ReplyAndReceiveWithUserBuffer64(system, &index, server_message, BufferSize,
                                                    server_message + BufferSize, 1, target, 0);
    }

    KServerSession& Server() {
        KScopedAutoObject session =
            process->GetHandleTable().GetObject<KServerSession>(kernel, server);
        REQUIRE(session.IsNotNull());
        return *session.GetPointerUnsafe();
    }

    bool Close(Handle handle) {
        return Svc::CloseHandle64(system, handle).IsSuccess();
    }
    size_t Handles() const {
        return process->GetHandleTable().GetCount();
    }
    s64 Events() const {
        return process->GetResourceLimit()->GetCurrentValue(LimitableResource::EventCountMax);
    }

    const Settings::RendererBackend backend{Settings::values.renderer_backend.GetValue()};
    ScopedSystemTestContext environment;
    Window window;
    Core::System system;
    KernelCore& kernel{system.Kernel()};
    KThread bootstrap{kernel};
    KThread thread{kernel};
    KProcess* process{};
    u64 message{};
    u64 server_message{};
    Handle server{};
    Handle client{};
    Handle event{};
    size_t handles{};
    s64 events{};
};

} // Anonymous namespace

TEST_CASE("An asynchronous request with a wrong buffer is refused", "[core][kernel][async_ipc]") {
    Caller caller;
    const u64 address = caller.message;
    constexpr u64 size = Caller::BufferSize;
    const auto refused = [&](u64 at, u64 length, Result expected) {
        CHECK(caller.Send(at, length) == expected);
        CHECK(caller.Handles() == caller.handles);
        CHECK(caller.Events() == caller.events);
        CHECK_FALSE(caller.Server().IsSignaled(caller.kernel));
        CHECK_FALSE(caller.Locked());
    };
    SECTION("address in the middle of a page") {
        refused(address + 0x10, size, ResultInvalidAddress);
    }
    SECTION("no size") {
        refused(address, 0, ResultInvalidSize);
    }
    SECTION("size in the middle of a page") {
        refused(address, size - 0x10, ResultInvalidSize);
    }
    SECTION("past the end of the address space") {
        refused(address, 0 - address, ResultInvalidCurrentMemory);
    }
    SECTION("nothing mapped") {
        refused(address + Caller::HeapSize, size, ResultInvalidCurrentMemory);
    }
    SECTION("end not mapped") {
        refused(address + Caller::HeapSize - size / 2, size, ResultInvalidCurrentMemory);
    }
    SECTION("read-only") {
        REQUIRE(caller.process->GetPageTable()
                    .SetMemoryPermission(address, size, Svc::MemoryPermission::Read)
                    .IsSuccess());
        refused(address, size, ResultInvalidCurrentMemory);
    }
    SECTION("in use by another request") {
        caller.WriteRequest();
        REQUIRE(caller.Send(address, size).IsSuccess());
        const Handle first = caller.event;
        CHECK(caller.Send(address, size) == ResultInvalidCurrentMemory);
        CHECK(caller.Handles() == caller.handles + 1);
        CHECK(caller.Locked());
        REQUIRE(caller.Close(caller.server));
        caller.event = first;
        CHECK(caller.Ended());
        CHECK_FALSE(caller.Locked());
    }
}

TEST_CASE("An asynchronous request that isn't sent leaves its buffer unlocked",
          "[core][kernel][async_ipc]") {
    Caller caller;
    caller.WriteRequest();
    SECTION("no such session") {
        REQUIRE(caller.Close(caller.client));
        CHECK(caller.Send(caller.message, Caller::BufferSize) == ResultInvalidHandle);
        CHECK(caller.Handles() == caller.handles - 1);
    }
    SECTION("server closed") {
        REQUIRE(caller.Close(caller.server));
        CHECK(caller.Send(caller.message, Caller::BufferSize) == ResultSessionClosed);
        CHECK(caller.Handles() == caller.handles - 1);
    }
    SECTION("no room for the event's handle") {
        auto& table = caller.process->GetHandleTable();
        Handle filling{};
        while (table.GetCount() < table.GetTableSize()) {
            REQUIRE(table.Add(caller.kernel, &filling, &caller.thread).IsSuccess());
        }
        CHECK(caller.Send(caller.message, Caller::BufferSize) == ResultOutOfHandles);
    }
    CHECK_FALSE(caller.Locked());
    CHECK(caller.Events() == caller.events);
}

TEST_CASE("The buffer of an asynchronous request is locked until the request ends",
          "[core][kernel][async_ipc]") {
    Caller caller;
    auto& kernel = caller.kernel;
    auto& table = caller.process->GetPageTable();
    // More words than the buffer has make the kernel refuse to deliver the message.
    const bool too_long = GENERATE(false, true);
    CAPTURE(too_long);
    caller.WriteRequest(too_long ? 0x3ff : 8);
    const u64 size = too_long ? 0x1000 : Caller::BufferSize;
    REQUIRE(caller.Send(caller.message, size).IsSuccess());
    CHECK(caller.Handles() == caller.handles + 1);
    CHECK(caller.Locked());
    CHECK_FALSE(caller.Ended());
    // The game can't take the memory away meanwhile.
    KProcessAddress heap{};
    CHECK(table.SetHeapSize(&heap, 0) == ResultInvalidCurrentMemory);

    std::shared_ptr<Service::HLERequestContext> context;
    SECTION("the server closes before it takes it") {
        REQUIRE(caller.Close(caller.server));
    }
    SECTION("the client closes before the server takes it") {
        REQUIRE(caller.Close(caller.client));
    }
    Service::ServerManager services{caller.system};
    services.SkipLoop();
    const auto manager = std::make_shared<Service::SessionRequestManager>(kernel, services);
    SECTION("a service") {
        auto& server = caller.Server();
        // It may refuse a message that is too long, which ends the request
        const Result received = server.ReceiveRequestHLE(kernel, &context, manager);
        CHECK((received.IsSuccess() || (too_long && received == ResultNotFound)));
        if (received.IsSuccess()) {
            CHECK(caller.Locked());
            SECTION("replies") {
                CHECK(server.SendReplyHLE(kernel).IsSuccess());
            }
            SECTION("closes the session with its reply") {
                CHECK(server.SendReplyHLE(kernel, true) == ResultSessionClosed);
            }
            SECTION("replies after the client closed") {
                REQUIRE(caller.Close(caller.client));
                CHECK(caller.Locked());
                CHECK(server.SendReplyHLE(kernel) == ResultSessionClosed);
            }
            SECTION("goes away without a reply") {
                REQUIRE(caller.Close(caller.server));
            }
        }
        context.reset();
    }
    SECTION("a server in the game") {
        const Result received = caller.ReplyAndReceive(Svc::InvalidHandle);
        if (!too_long) {
            CHECK(received.IsSuccess());
            CHECK(caller.Locked());
            SECTION("replies") {
                CHECK(caller.ReplyAndReceive(caller.server) == ResultTimedOut);
            }
            SECTION("goes away without a reply") {
                REQUIRE(caller.Close(caller.server));
            }
        }
    }
    CHECK(caller.Ended());
    CHECK_FALSE(caller.Locked());
    // Unlocked, and it can be locked again.
    CHECK(table.LockForIpcUserBuffer(nullptr, caller.message, size).IsSuccess());
    CHECK(caller.Locked());
    CHECK(table.UnlockForIpcUserBuffer(caller.message, size).IsSuccess());
}
