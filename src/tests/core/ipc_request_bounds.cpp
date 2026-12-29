// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/alignment.h"
#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scoped_resource_reservation.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc_results.h"
#include "core/hle/service/am/library_applet_storage.h"
#include "core/hle/service/am/service/library_applet_accessor.h"
#include "core/hle/service/am/service/storage.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_multi_commit_manager.h"
#include "core/hle/service/filesystem/fsp/fs_i_storage.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/nx2_stub_interface.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/service.h"
#include "core/memory.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/core/system_test_context.h"

namespace {

constexpr u32 InMagic = 0x49434653;
constexpr u32 OutMagic = 0x4f434653;
constexpr u32 BufferWords = static_cast<u32>(IPC::COMMAND_BUFFER_LENGTH);

/// What a request holds. Its words past the headers are their own index plus Pattern.
struct Shape {
    u32 copy_handles{};
    u32 move_handles{};
    u32 x{};
    u32 a{};
    u32 b{};
    u32 w{};
    u32 c{};
    bool pid{};
    bool domain{};
    bool tipc{};
    u32 end{BufferWords}; ///< Where the raw data ends, and the C descriptors start
};
constexpr u32 Pattern = 0x5a00'0000;
constexpr u32 TipcCommand = 5;

struct Message {
    /// More than any header can ask for, so that going past the command buffer is wrong but stays
    /// inside the array
    std::array<u32_le, 2048> words{};
    u32 arguments{}; ///< The index of the first
};

Message Make(const Shape& shape, u32 command) {
    Message message{};
    auto& words = message.words;
    for (u32 index = 0; index < words.size(); ++index) {
        words[index] = Pattern + index;
    }
    IPC::CommandHeader header{};
    header.type.Assign(
        shape.tipc ? static_cast<IPC::CommandType>(
                         static_cast<u32>(IPC::CommandType::TIPC_CommandRegion) + TipcCommand)
                   : IPC::CommandType::Request);
    header.num_buf_x_descriptors.Assign(shape.x);
    header.num_buf_a_descriptors.Assign(shape.a);
    header.num_buf_b_descriptors.Assign(shape.b);
    header.num_buf_w_descriptors.Assign(shape.w);
    if (shape.c != 0) {
        header.buf_c_descriptor_flags.Assign(
            static_cast<IPC::CommandHeader::BufferDescriptorCFlag>(shape.c == 1 ? 2 : shape.c + 2));
    }
    u32 index = 2;
    if (shape.pid || shape.copy_handles != 0 || shape.move_handles != 0) {
        header.enable_handle_descriptor.Assign(1);
        IPC::HandleDescriptorHeader handles{};
        handles.send_current_pid.Assign(shape.pid ? 1 : 0);
        handles.num_handles_to_copy.Assign(shape.copy_handles);
        handles.num_handles_to_move.Assign(shape.move_handles);
        std::memcpy(words.data() + index, &handles, sizeof(handles));
        index += 1 + (shape.pid ? 2 : 0) + shape.copy_handles + shape.move_handles;
    }
    index += 2 * shape.x + 3 * (shape.a + shape.b + shape.w);
    header.data_size.Assign(shape.end - index);
    std::memcpy(words.data(), &header, sizeof(header));
    if (shape.tipc) {
        return message; // No headers before the arguments
    }
    index = Common::AlignUp(index, 4);
    const auto put = [&](u32 value) {
        if (index < words.size()) {
            words[index] = value;
        }
        ++index;
    };
    if (shape.domain) {
        put(static_cast<u32>(IPC::DomainMessageHeader::CommandType::SendMessage));
        put(1); // Object
        put(0);
        put(0);
    }
    put(InMagic);
    put(0);
    put(command);
    put(0);
    message.arguments = index;
    return message;
}

struct Large {
    std::array<u32, 40> words;
};

struct Pair {
    u32 first;
    u32 second;
};

class Interface final : public Service::ServiceFramework<Interface> {
public:
    explicit Interface(Core::System& system_) : ServiceFramework{system_, "test:interface"} {}
};

/// Another class of the same name.
class OtherInterface final : public Service::ServiceFramework<OtherInterface> {
public:
    explicit OtherInterface(Core::System& system_) : ServiceFramework{system_, "test:interface"} {}
};

/// A handler outside the framework, which has no tag.
class BareHandler final : public Service::SessionRequestHandler {
public:
    explicit BareHandler(Kernel::KernelCore& kernel_)
        : SessionRequestHandler{kernel_, "test:interface"} {}

    Result HandleSyncRequest(Kernel::KServerSession&, Service::HLERequestContext&) override {
        R_SUCCEED();
    }
};

class TestService final : public Service::ServiceFramework<TestService> {
public:
    explicit TestService(Core::System& system_) : ServiceFramework{system_, "test:bounds"} {
        static const FunctionInfo functions[] = {
            {0, &TestService::Echo, "Echo"},
            {1, C<&TestService::EchoCmif>, "EchoCmif"},
            {2, &TestService::EchoInterface, "EchoInterface"},
            {3, &TestService::ReadFar, "ReadFar"},
            {4, &TestService::MoveObject, "MoveObject"},
            {5, &TestService::WaitOnce, "WaitOnce"},
            {6, D<&TestService::TakeObject>, "TakeObject"},
            {7, D<&TestService::TakeObjectAndMore>, "TakeObjectAndMore"},
            {8, D<&TestService::TakeTwoObjects>, "TakeTwoObjects"},
        };
        RegisterHandlers(functions);
    }

    std::atomic<u32> calls{};
    Large read{};
    std::weak_ptr<Interface> returned;
    std::shared_ptr<Interface> taken;
    Kernel::KAutoObject* moved{};
    Kernel::KEvent* deferral_event{};
    std::function<void()> on_wait;

private:
    void Echo(Service::HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        read = rp.PopRaw<Large>();
        IPC::ResponseBuilder rb{ctx, 2 + sizeof(Large) / sizeof(u32)};
        rb.Push(ResultSuccess);
        rb.PushRaw(read);
        ++calls;
    }

    Result EchoCmif(Service::Out<Large> out, Large in) {
        ++calls;
        read = in;
        *out = in;
        R_SUCCEED();
    }

    Result TakeObject(Service::SharedPointer<Interface> object) {
        ++calls;
        taken = object;
        R_SUCCEED();
    }

    /// Its other arguments can't be tested as an object can.
    Result TakeObjectAndMore(Service::Out<Pair> out, Pair in,
                             Service::SharedPointer<Interface> object) {
        ++calls;
        taken = object;
        *out = {in.second, in.first};
        R_SUCCEED();
    }

    Result TakeTwoObjects(Service::SharedPointer<Interface> first,
                          Service::SharedPointer<Interface> second) {
        ++calls;
        R_SUCCEED();
    }

    void EchoInterface(Service::HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        read = rp.PopRaw<Large>();
        auto object = std::make_shared<Interface>(system);
        returned = object;
        IPC::ResponseBuilder rb{ctx, 2, 0, 1};
        rb.Push(ResultSuccess);
        rb.PushIpcInterface<Interface>(ctx, std::move(object));
        ++calls;
    }

    void ReadFar(Service::HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        rp.Skip(2 * BufferWords, false);
        read.words[0] = rp.Pop<u32>();
        const u64 pair = rp.Pop<u64>();
        std::memcpy(&read.words[1], &pair, sizeof(pair));
        read.words[3] = rp.Pop<u8>();
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
        ++calls;
    }

    void MoveObject(Service::HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        read = rp.PopRaw<Large>();
        moved->Open(kernel); // The reference that the reply gives away
        IPC::ResponseBuilder rb{ctx, 2, 0, 1};
        rb.Push(ResultSuccess);
        rb.PushMoveObjects(ctx, moved);
        ++calls;
    }

    /// Waits the first time, and has the request tried again at once.
    void WaitOnce(Service::HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        read = rp.PopRaw<Large>();
        if (++calls == 1) {
            ctx.SetIsDeferred();
            if (on_wait) {
                on_wait();
            }
            if (deferral_event != nullptr) {
                deferral_event->Signal(kernel);
            }
            return;
        }
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }
};

class Window final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

/// What a fixture needs of SysmixTests::Context, with the system powered on: only then does the
/// server write replies.
class PoweredContext {
public:
    PoweredContext() {
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
        Settings::values.use_asynchronous_gpu_emulation.SetValue(true);
        REQUIRE(system.Initialize());
        dummy_thread.emplace(system.Kernel());
        REQUIRE(
            Kernel::KThread::InitializeDummyThread(system, &*dummy_thread, nullptr).IsSuccess());
        system.Kernel().SetCurrentEmuThread(&*dummy_thread);
        REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
        REQUIRE(system.IsPoweredOn());
        process.emplace(system.Kernel());
        Kernel::KAutoObject::Create(&*process);
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(20, 12);
        const auto map = [&table](u64 address, u8* memory) {
            table.entries.GetAndFault(address >> 12)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(memory) - address);
        };
        map(SysmixTests::Context::Base, backing);
        map(SysmixTests::Context::Base + 0x1000, backing + 0x1000);
        // A thread without a region of its own, as the client is, has address 0 for it. The
        // message is there too, so that is where the reply goes.
        map(0, backing);
        process->GetMemory().SetCurrentPageTable(*process);
    }
    ~PoweredContext() {
        system.Kernel().UnregisterKernelObject(&*process);
        process.reset();
        system.ShutdownMainProcess();
        system.Kernel().SetCurrentEmuThread(nullptr);
        system.Kernel().UnregisterKernelObject(&*dummy_thread);
        dummy_thread.reset();
        Settings::values.renderer_backend.SetValue(previous_backend);
        Settings::values.use_asynchronous_gpu_emulation.SetValue(previous_async);
    }
    Core::Memory::Memory& Memory() {
        return process->GetMemory();
    }

private:
    struct alignas(0x1000) Storage {
        std::array<u8, 0x2000> message{};
    };
    std::unique_ptr<Storage> storage{std::make_unique<Storage>()};
    const Settings::RendererBackend previous_backend{Settings::values.renderer_backend.GetValue()};
    const bool previous_async{Settings::values.use_asynchronous_gpu_emulation.GetValue()};
    ScopedSystemTestContext environment;
    Window window;

public:
    Core::System system;
    std::optional<Kernel::KProcess> process;
    u8* backing{storage->message.data()};

private:
    std::optional<Kernel::KThread> dummy_thread;
};

template <typename Context_>
struct BasicFixture {
    Context_ context;
    Kernel::KernelCore& kernel{context.system.Kernel()};
    Kernel::KThread client{kernel};
    std::optional<Service::ServerManager> server;
    std::shared_ptr<Service::SessionRequestManager> manager;
    std::shared_ptr<TestService> service;
    std::optional<std::jthread> server_thread;

    /// Serves requests from the start, or once Serve is called.
    explicit BasicFixture(bool serves = true) {
        Kernel::KAutoObject::Create(&client);
        REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                    .IsSuccess());
        server.emplace(context.system);
        if (serves) {
            Serve();
        }
        manager = std::make_shared<Service::SessionRequestManager>(kernel, *server);
        service = std::make_shared<TestService>(context.system);
        manager->SetSessionHandler(service);
    }

    void Serve() {
        server_thread.emplace(
            kernel.RunOnHostCoreProcess("ipc-bounds-test", [this] { server->LoopProcess(); }));
    }

    ~BasicFixture() {
        manager.reset();
        server.reset();
        server_thread.reset();
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    }

    std::unique_ptr<Service::HLERequestContext> Context() {
        auto request = std::make_unique<Service::HLERequestContext>(kernel, context.Memory(),
                                                                    nullptr, &client);
        request->SetSessionRequestManager(manager);
        return request;
    }

    /// A session with the service. It belongs to a process with a resource limit, which the test's
    /// own doesn't have.
    Kernel::KSession& Session() {
        Kernel::KSession* session{};
        kernel
            .RunOnHostCoreProcess("ipc-bounds-session",
                                  [&] {
                                      Kernel::KScopedResourceReservation reservation(
                                          kernel, Kernel::GetCurrentProcessPointer(kernel),
                                          Kernel::LimitableResource::SessionCountMax);
                                      session = Kernel::KSession::Create(kernel);
                                      if (session == nullptr || !reservation.Succeeded()) {
                                          return;
                                      }
                                      session->Initialize(kernel, nullptr, 0);
                                      reservation.Commit();
                                      Kernel::KSession::Register(kernel, session);
                                  })
            .join();
        REQUIRE(session != nullptr);
        REQUIRE(server->RegisterSession(&session->GetServerSession(), manager).IsSuccess());
        return *session;
    }

    /// Sends a request and waits for the answer, as a guest thread does. Nothing if none comes.
    std::optional<Result> Send(Kernel::KClientSession& session, const Shape& shape, u32 command) {
        return Send(session, Make(shape, command));
    }

    std::optional<Result> Send(Kernel::KClientSession& session, const Message& message) {
        std::memcpy(context.backing, message.words.data(), sizeof(message.words));
        Result result = ResultSuccess;
        std::atomic<bool> answered{};
        std::jthread caller{[&] {
            kernel.SetCurrentEmuThread(&client);
            result = session.SendSyncRequest(kernel, SysmixTests::Context::Base, 0x1000);
            answered = true;
        }};
        for (u32 step = 0; step < 2000 && !answered; ++step) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        if (!answered) {
            // Closes the session, which lets the caller go
            server.reset();
            return std::nullopt;
        }
        return result;
    }

    /// Sends a request to the service and returns the reply.
    std::array<u32, BufferWords> Call(const Shape& shape, u32 command) {
        Message message = Make(shape, command);
        const auto request = Context();
        REQUIRE(request->PopulateFromIncomingCommandBuffer(message.words.data()).IsSuccess());
        service->InvokeRequest(*request);
        REQUIRE(request->WriteToOutgoingCommandBuffer().IsSuccess());
        std::array<u32, BufferWords> reply;
        std::copy_n(request->CommandBuffer(), reply.size(), reply.begin());
        return reply;
    }
};

using Fixture = BasicFixture<SysmixTests::Context>;

bool AllZero(std::span<const u32> words) {
    return std::ranges::all_of(words, [](u32 word) { return word == 0; });
}

} // Anonymous namespace

TEST_CASE("Requests that fill the command buffer are read whole", "[ipc][ipc_bounds]") {
    Fixture f;
    const std::array shapes{
        Shape{},
        Shape{.copy_handles = 15, .move_handles = 15, .c = 7, .pid = true, .end = 50},
        Shape{.x = 15},
        Shape{.x = 15, .a = 4, .b = 2, .w = 2},
        Shape{.a = 15},
        Shape{.b = 15},
        Shape{.w = 15},
        Shape{.c = 13, .end = 38},
        Shape{.copy_handles = 1, .x = 1, .a = 1, .b = 1, .w = 1, .c = 1, .pid = true, .end = 62},
        Shape{.x = 13, .a = 10},
        Shape{.domain = true},
        Shape{.copy_handles = 15, .c = 7, .pid = true, .domain = true, .end = 50},
        Shape{.x = 15, .a = 3, .b = 2, .w = 1, .domain = true},
        Shape{.a = 15, .domain = true},
        // No room for arguments
        Shape{.a = 15, .b = 3, .domain = true},
    };
    for (size_t index = 0; index < shapes.size(); ++index) {
        CAPTURE(index);
        const Shape& shape = shapes[index];
        if (shape.domain && !f.manager->IsDomain()) {
            f.manager->ConvertToDomain();
        }
        Message message = Make(shape, 77);
        const auto request = f.Context();
        REQUIRE(request->PopulateFromIncomingCommandBuffer(message.words.data()).IsSuccess());
        CHECK(request->GetCommand() == 77);
        CHECK(request->HasDomainMessageHeader() == shape.domain);
        CHECK(request->BufferDescriptorX().size() == shape.x);
        CHECK(request->BufferDescriptorA().size() == shape.a);
        CHECK(request->BufferDescriptorB().size() == shape.b);
        CHECK(request->BufferDescriptorC().size() == shape.c);
        if (shape.copy_handles != 0) {
            const u32 first = shape.pid ? 5 : 3;
            CHECK(request->GetCopyHandle(shape.copy_handles - 1) ==
                  Pattern + first + shape.copy_handles - 1);
        }
        if (shape.c != 0) {
            CHECK(static_cast<u32>(request->BufferDescriptorC().back().Address()) ==
                  Pattern + shape.end + 2 * (shape.c - 1));
        }
        REQUIRE(request->GetDataPayloadOffset() + 2 == message.arguments);
        IPC::RequestParser rp{*request};
        for (u32 word = message.arguments; word < BufferWords; ++word) {
            REQUIRE(rp.Pop<u32>() == Pattern + word);
        }
    }
}

TEST_CASE("Requests larger than the command buffer are refused", "[ipc][ipc_bounds]") {
    Fixture f;
    const std::array shapes{
        Shape{.end = BufferWords + 1},
        Shape{.end = 1000},
        Shape{.c = 1, .end = BufferWords - 1},
        Shape{.c = 13, .end = 39},
        Shape{.x = 15, .a = 15, .b = 15, .w = 15, .end = 170},
        Shape{.copy_handles = 15, .move_handles = 15, .x = 15, .pid = true, .end = 65},
        // Room for the descriptors, but not for the headers after them
        Shape{.x = 15, .a = 10},
        Shape{.a = 15, .b = 4, .domain = true},
    };
    for (size_t index = 0; index < shapes.size(); ++index) {
        CAPTURE(index);
        if (shapes[index].domain && !f.manager->IsDomain()) {
            f.manager->ConvertToDomain();
        }
        Message message = Make(shapes[index], 0);
        const Message sent = message;
        const auto request = f.Context();
        CHECK(request->PopulateFromIncomingCommandBuffer(message.words.data()) ==
              Kernel::ResultInvalidCombination);
        // The padding before the raw data is zeroed in the copy, not in the guest's own message
        CHECK(message.words == sent.words);
    }
}

TEST_CASE("TIPC requests have the same limit", "[ipc][ipc_bounds]") {
    Fixture f;
    for (const Shape& shape : {Shape{.tipc = true}, Shape{.x = 15, .a = 10, .tipc = true}}) {
        Message message = Make(shape, 0);
        const auto request = f.Context();
        REQUIRE(request->PopulateFromIncomingCommandBuffer(message.words.data()).IsSuccess());
        CHECK(request->IsTipc());
        CHECK(request->GetCommand() == TipcCommand);
        CHECK(request->BufferDescriptorA().size() == shape.a);
    }
    for (const Shape& shape : {Shape{.tipc = true, .end = BufferWords + 1},
                               Shape{.x = 15, .a = 15, .tipc = true, .end = 77}}) {
        Message message = Make(shape, 0);
        CHECK(f.Context()->PopulateFromIncomingCommandBuffer(message.words.data()) ==
              Kernel::ResultInvalidCombination);
    }
}

TEST_CASE("Arguments past the end of a request read as zeros and fail it", "[ipc][ipc_bounds]") {
    Fixture f;
    const auto refused = [&](const std::array<u32, BufferWords>& reply) {
        CHECK(reply[4] == OutMagic);
        CHECK(reply[6] == IPC::ResultInvalidCmifRequest.raw);
        CHECK(AllZero(std::span{reply}.subspan(7)));
    };
    const auto echoed = [&](const std::array<u32, BufferWords>& reply, u32 first) {
        CHECK(reply[4] == OutMagic);
        CHECK(reply[6] == ResultSuccess.raw);
        for (u32 word = 0; word < 40; ++word) {
            REQUIRE(reply[8 + word] == Pattern + first + word);
        }
    };
    SECTION("a handler that reads the request itself") {
        // Nine descriptors leave exactly the forty words
        echoed(f.Call({.x = 9}, 0), 24);
        std::ranges::fill(f.service->read.words, 1U);
        refused(f.Call({.x = 10}, 0));
        CHECK(AllZero(f.service->read.words));
        std::ranges::fill(f.service->read.words, 1U);
        refused(f.Call({.x = 15}, 0));
        CHECK(AllZero(f.service->read.words));
        CHECK(f.service->calls == 3);
    }
    SECTION("a CMIF handler, which isn't called") {
        echoed(f.Call({.x = 9}, 1), 24);
        refused(f.Call({.x = 10}, 1));
        refused(f.Call({.x = 15}, 1));
        CHECK(f.service->calls == 1);
    }
    SECTION("a read that starts past the end") {
        std::ranges::fill(f.service->read.words, 1U);
        refused(f.Call({}, 3));
        CHECK(AllZero(std::span{f.service->read.words}.first(4)));
    }
    SECTION("a handler that moves an object to the caller") {
        f.service->moved = &f.client;
        const u32 references = f.client.GetReferenceCount();
        refused(f.Call({.x = 15}, 4));
        CHECK(f.service->calls == 1);
        CHECK(f.client.GetReferenceCount() == references);
    }
    SECTION("a handler that returns an interface") {
        f.manager->ConvertToDomain();
        const auto handlers = f.manager->DomainHandlerCount();
        const auto reply = f.Call({.x = 15, .domain = true}, 2);
        CHECK(reply[8] == OutMagic);
        CHECK(reply[10] == IPC::ResultInvalidCmifRequest.raw);
        CHECK(reply[4] == 0); // Objects
        CHECK(f.manager->DomainHandlerCount() == handlers);
        CHECK(f.service->returned.expired());
    }
}

TEST_CASE("A session goes on after a request it refuses", "[ipc][ipc_bounds]") {
    Fixture f;
    auto& client = f.Session().GetClientSession();
    SCOPE_EXIT {
        client.Close(f.kernel);
    };
    for (u32 round = 1; round <= 2; ++round) {
        CAPTURE(round);
        const auto refused = f.Send(client, {.end = BufferWords + 1}, 0);
        REQUIRE(refused.has_value());
        CHECK(*refused == Kernel::ResultInvalidCombination);
        CHECK(f.service->calls == round - 1);

        const auto served = f.Send(client, {}, 0);
        REQUIRE(served.has_value());
        CHECK(*served == ResultSuccess);
        CHECK(f.service->calls == round);
    }
}

TEST_CASE("A request doesn't wait with arguments it doesn't have", "[ipc][ipc_bounds]") {
    Fixture f{false};
    std::atomic<u32> cancelled{};
    f.server->SetDeferralCancelHandler([&](const Service::HLERequestContext&) { ++cancelled; });
    Kernel::KEvent* event{};
    REQUIRE(f.server->ManageDeferral(&event).IsSuccess());
    f.Serve();
    auto& client = f.Session().GetClientSession();
    SCOPE_EXIT {
        client.Close(f.kernel);
        f.service->deferral_event = nullptr;
        event->Close(f.kernel);
    };
    SECTION("a whole request waits and is tried again") {
        f.service->deferral_event = event;
        const auto answer = f.Send(client, {.x = 9}, 5);
        REQUIRE(answer.has_value());
        CHECK(*answer == ResultSuccess);
        CHECK(f.service->calls == 2);
        CHECK(cancelled == 0);
    }
    SECTION("a short one is answered, and its handler forgets it") {
        // Nothing signals the event, so a request that waited would get no answer
        const auto answer = f.Send(client, {.x = 10}, 5);
        REQUIRE(answer.has_value());
        CHECK(f.service->calls == 1);
        CHECK(cancelled == 1);
        // The session goes on
        const auto next = f.Send(client, {}, 0);
        REQUIRE(next.has_value());
        CHECK(f.service->calls == 2);
    }
}

TEST_CASE("The caller gets the error of a request that can't wait", "[ipc][ipc_bounds]") {
    BasicFixture<PoweredContext> f{false};
    std::atomic<u32> cancelled{};
    f.server->SetDeferralCancelHandler([&](const Service::HLERequestContext&) { ++cancelled; });
    Kernel::KEvent* event{};
    REQUIRE(f.server->ManageDeferral(&event).IsSuccess());
    f.Serve();
    auto& client = f.Session().GetClientSession();
    SCOPE_EXIT {
        client.Close(f.kernel);
        event->Close(f.kernel);
    };
    const auto send = [&](const Shape& shape, u32 command) {
        const auto answer = f.Send(client, shape, command);
        REQUIRE(answer.has_value());
        CHECK(*answer == ResultSuccess);
        // Instead of the request, whose magic is another
        std::array<u32, BufferWords> reply;
        std::memcpy(reply.data(), f.context.backing, sizeof(reply));
        return reply;
    };
    const auto refused = send({.x = 10}, 5);
    CHECK(refused[4] == OutMagic);
    CHECK(refused[6] == IPC::ResultInvalidCmifRequest.raw);
    CHECK(f.service->calls == 1);
    CHECK(cancelled == 1);
    // The session goes on
    const auto served = send({.x = 9}, 0);
    CHECK(served[4] == OutMagic);
    CHECK(served[6] == ResultSuccess.raw);
    CHECK(served[8] == Pattern + 24);
    CHECK(f.service->calls == 2);
}

using Type = IPC::DomainMessageHeader::CommandType;

/// A request to an object of a domain, with a count of input objects. The domain header is eight
/// words before the arguments.
static Message MessageTo(u32 target, u32 objects, u32 command, Type type = Type::SendMessage) {
    Message message = Make({.domain = true}, command);
    IPC::DomainMessageHeader header{};
    header.command.Assign(type);
    header.input_object_count.Assign(objects);
    header.object_id = target;
    std::memcpy(message.words.data() + message.arguments - 8, &header, sizeof(header));
    return message;
}

TEST_CASE("Object ids that no object has are answered", "[ipc][ipc_bounds]") {
    Fixture f;
    f.manager->ConvertToDomain();
    const auto object = std::make_shared<Interface>(f.context.system);
    const u32 id = static_cast<u32>(f.manager->AppendDomainHandler(std::shared_ptr{object}));
    const u32 closed = static_cast<u32>(
        f.manager->AppendDomainHandler(std::make_shared<Interface>(f.context.system)));
    f.manager->CloseDomainHandler(closed - 1);
    const u32 missing = GENERATE_COPY(0U, closed, closed + 1, 0x8000'0000U, 0xFFFF'FFFFU);
    CAPTURE(missing);
    CHECK(f.manager->DomainHandler(size_t{missing} - 1).expired());
    SECTION("as the target") {
        Message message = MessageTo(missing, 0, 0);
        const auto request = f.Context();
        REQUIRE(request->PopulateFromIncomingCommandBuffer(message.words.data()).IsSuccess());
        CHECK(f.manager->CompleteSyncRequest(nullptr, *request) == ResultSuccess);
        CHECK(request->CommandBuffer()[8] == OutMagic);
        CHECK(request->CommandBuffer()[10] == IPC::ResultTargetNotFound.raw);
        CHECK(f.service->calls == 0);
    }
    // Already so before ids were checked
    SECTION("to close it") {
        const auto count = f.manager->DomainHandlerCount();
        for (const u32 target : {missing, id}) {
            CAPTURE(target);
            CHECK_FALSE(f.manager->DomainHandler(id - 1).expired());
            Message message = MessageTo(target, 0, 0, Type::CloseVirtualHandle);
            const auto request = f.Context();
            REQUIRE(request->PopulateFromIncomingCommandBuffer(message.words.data()).IsSuccess());
            CHECK(f.manager->CompleteSyncRequest(nullptr, *request) == ResultSuccess);
            CHECK(request->CommandBuffer()[8] == OutMagic);
            CHECK(request->CommandBuffer()[10] == ResultSuccess.raw);
        }
        CHECK(f.manager->DomainHandlerCount() == count);
        // Only the object that was there is closed
        CHECK_FALSE(f.manager->DomainHandler(0).expired());
        CHECK(object.use_count() == 1);
    }
    SECTION("as an argument, for a command that isn't run") {
        const auto call = [&](u32 argument, u32 objects) {
            Message message = MessageTo(1, objects, 6);
            message.words[message.arguments] = argument;
            const auto request = f.Context();
            REQUIRE(request->PopulateFromIncomingCommandBuffer(message.words.data()).IsSuccess());
            f.service->InvokeRequest(*request);
            CHECK(request->CommandBuffer()[8] == OutMagic);
            return request->CommandBuffer()[10];
        };
        CHECK(call(missing, 1) == IPC::ResultInvalidInObject.raw);
        CHECK(call(missing, 0) == IPC::ResultInvalidNumInObjects.raw);
        CHECK(call(id, 0) == IPC::ResultInvalidNumInObjects.raw);
        CHECK(f.service->calls == 0);
        CHECK(call(id, 1) == ResultSuccess.raw);
        CHECK(f.service->calls == 1);
        CHECK(f.service->taken == object);
        // More than the command takes are accepted
        CHECK(call(id, 2) == ResultSuccess.raw);
        CHECK(f.service->calls == 2);
    }
    SECTION("next to other arguments") {
        const auto call = [&](u32 argument) {
            Message message = MessageTo(1, 1, 7);
            message.words[message.arguments] = 3;
            message.words[message.arguments + 1] = 4;
            message.words[message.arguments + 2] = argument;
            const auto request = f.Context();
            REQUIRE(request->PopulateFromIncomingCommandBuffer(message.words.data()).IsSuccess());
            f.service->InvokeRequest(*request);
            return std::array<u32, 3>{request->CommandBuffer()[10], request->CommandBuffer()[12],
                                      request->CommandBuffer()[13]};
        };
        CHECK(call(missing)[0] == IPC::ResultInvalidInObject.raw);
        CHECK(f.service->calls == 0);
        CHECK(call(id) == std::array<u32, 3>{ResultSuccess.raw, 4, 3});
        CHECK(f.service->taken == object);
    }
}

TEST_CASE("A command that takes an object isn't run outside a domain", "[ipc][ipc_bounds]") {
    Fixture f;
    REQUIRE_FALSE(f.manager->IsDomain());
    CHECK(f.Call({}, 6)[6] == IPC::ResultInvalidNumInObjects.raw);
    CHECK(f.Call({}, 7)[6] == IPC::ResultInvalidNumInObjects.raw);
    CHECK(f.service->calls == 0);
}

TEST_CASE("The caller gets the error for a request that its domain can't serve",
          "[ipc][ipc_bounds]") {
    BasicFixture<PoweredContext> f;
    f.manager->ConvertToDomain();
    const auto object = std::make_shared<Interface>(f.context.system);
    const u32 id = static_cast<u32>(f.manager->AppendDomainHandler(std::shared_ptr{object}));
    const u32 closed = static_cast<u32>(
        f.manager->AppendDomainHandler(std::make_shared<Interface>(f.context.system)));
    auto& client = f.Session().GetClientSession();
    SCOPE_EXIT {
        client.Close(f.kernel);
    };
    std::array<u32, BufferWords> reply;
    const auto send = [&](u32 target, u32 argument, Type type = Type::SendMessage) {
        Message message = MessageTo(target, 1, 6, type);
        message.words[message.arguments] = argument;
        const auto answer = f.Send(client, message);
        REQUIRE(answer.has_value());
        CHECK(*answer == ResultSuccess);
        std::memcpy(reply.data(), f.context.backing, sizeof(reply));
        return std::array<u32, 2>{reply[8], reply[10]};
    };
    CHECK(send(1, closed + 1) == std::array<u32, 2>{OutMagic, IPC::ResultInvalidInObject.raw});
    CHECK(send(1, 0) == std::array<u32, 2>{OutMagic, IPC::ResultInvalidInObject.raw});
    // The errors differ in the code only. Past them is what the request had there, its argument
    auto expected = reply;
    expected[MessageTo(1, 1, 6).arguments] = id;
    expected[10] = IPC::ResultTargetNotFound.raw;
    // A close is answered without a reply of its own, whether or not the object is there: the
    // request's magic and command stay
    constexpr std::array<u32, 2> untouched{InMagic, 6};
    CHECK(send(closed, 0, Type::CloseVirtualHandle) == untouched);
    CHECK(send(closed, 0, Type::CloseVirtualHandle) == untouched);
    for (const u32 target : {0U, closed, closed + 1, 0xFFFF'FFFFU}) {
        CAPTURE(target);
        CHECK(send(target, id) == std::array<u32, 2>{OutMagic, IPC::ResultTargetNotFound.raw});
        CHECK(reply == expected);
    }
    // So is a command that is neither a request nor a close, whatever its target
    expected[10] = IPC::ResultInvalidInHeader.raw;
    for (const u32 target : {0U, 1U, closed}) {
        for (const u32 command : {0U, 3U, 0xFFU}) {
            CAPTURE(target, command);
            CHECK(send(target, id, Type{command}) ==
                  std::array<u32, 2>{OutMagic, IPC::ResultInvalidInHeader.raw});
            CHECK(reply == expected);
        }
    }
    CHECK(f.service->calls == 0);
    // The session goes on
    CHECK(send(1, id) == std::array<u32, 2>{OutMagic, ResultSuccess.raw});
    CHECK(f.service->calls == 1);
    CHECK(f.service->taken == object);
}

TEST_CASE("A request whose object is closed while it waits is answered and forgotten",
          "[ipc][ipc_bounds]") {
    BasicFixture<PoweredContext> f{false};
    f.manager->ConvertToDomain();
    std::atomic<u32> cancelled{};
    f.server->SetDeferralCancelHandler([&](const Service::HLERequestContext&) { ++cancelled; });
    Kernel::KEvent* event{};
    REQUIRE(f.server->ManageDeferral(&event).IsSuccess());
    f.Serve();
    const auto target = std::make_shared<TestService>(f.context.system);
    const u32 id = static_cast<u32>(f.manager->AppendDomainHandler(std::shared_ptr{target}));
    auto& client = f.Session().GetClientSession();
    SCOPE_EXIT {
        client.Close(f.kernel);
        target->deferral_event = nullptr;
        event->Close(f.kernel);
    };
    target->deferral_event = event;
    const bool closes = GENERATE(false, true);
    CAPTURE(closes);
    if (closes) {
        // As a session cloned from this one can do in the meantime
        target->on_wait = [&] { f.manager->CloseDomainHandler(id - 1); };
    }
    const auto answer = f.Send(client, MessageTo(id, 0, 5));
    REQUIRE(answer.has_value());
    CHECK(*answer == ResultSuccess);
    std::array<u32, 11> reply;
    std::memcpy(reply.data(), f.context.backing, sizeof(reply));
    CHECK(reply[8] == OutMagic);
    CHECK(reply[10] == (closes ? IPC::ResultTargetNotFound : ResultSuccess).raw);
    CHECK(target->calls == (closes ? 1 : 2));
    CHECK(cancelled == (closes ? 1 : 0));
}

TEST_CASE("Each service class has its own tag", "[ipc][ipc_bounds]") {
    using namespace Service;
    // The compiler knows that these are different variables, but not that the linker keeps them
    // apart: it must not see where the addresses it compares come from.
    const auto tags = [] {
        const void* const volatile known[]{
            AM::IStorage::TypeTag(),
            AM::ILibraryAppletAccessor::TypeTag(),
            FileSystem::IFileSystem::TypeTag(),
            FileSystem::IStorage::TypeTag(),
            FileSystem::IMultiCommitManager::TypeTag(),
            INx2StubInterface::TypeTag(),
            Interface::TypeTag(),
            OtherInterface::TypeTag(),
        };
        std::vector<const void*> read;
        for (const void* const volatile& tag : known) {
            read.emplace_back(tag);
        }
        return read;
    };
    const auto first = tags();
    CHECK(std::set<const void*>(first.begin(), first.end()).size() == first.size());
    CHECK(std::ranges::find(first, nullptr) == first.end());
    CHECK(tags() == first);

    // The same through objects, some of them made elsewhere in the program
    Fixture f;
    auto& system = f.context.system;
    const std::vector<std::pair<SessionRequestHandlerPtr, size_t>> objects{
        {std::make_shared<AM::IStorage>(system, std::vector<u8>(4)), 0},
        {std::make_shared<FileSystem::IStorage>(system, nullptr), 3},
        {std::make_shared<FileSystem::IMultiCommitManager>(system), 4},
        {std::make_shared<INx2StubInterface>(system, "nx2:test"), 5},
        {std::make_shared<Interface>(system), 6},
        {std::make_shared<OtherInterface>(system), 7},
    };
    std::set<const void*> seen;
    for (const auto& [object, index] : objects) {
        CAPTURE(index);
        CHECK(object->GetTypeTag() == first[index]);
        seen.insert(object->GetTypeTag());
    }
    CHECK(seen.size() == objects.size());
    CHECK(SessionRequestHandlerPtr{std::make_shared<BareHandler>(f.kernel)}->GetTypeTag() ==
          nullptr);
}

TEST_CASE("A command isn't run with an object of another type", "[ipc][ipc_bounds]") {
    Fixture f;
    f.manager->ConvertToDomain();
    const auto add = [&](Service::SessionRequestHandlerPtr handler) {
        return static_cast<u32>(f.manager->AppendDomainHandler(std::move(handler)));
    };
    auto& system = f.context.system;
    const auto object = std::make_shared<Interface>(system);
    const u32 id = add(object);
    const std::array others{
        u32{1}, // the service of the session
        add(std::make_shared<OtherInterface>(system)),
        add(std::make_shared<Service::INx2StubInterface>(system, "nx2:test")),
        add(std::make_shared<BareHandler>(f.kernel)),
    };
    const auto call = [&](u32 argument) {
        Message message = MessageTo(1, 1, 6);
        message.words[message.arguments] = argument;
        const auto request = f.Context();
        REQUIRE(request->PopulateFromIncomingCommandBuffer(message.words.data()).IsSuccess());
        f.service->InvokeRequest(*request);
        CHECK(request->HasMistypedObject() == (argument != id));
        CHECK(request->CommandBuffer()[8] == OutMagic);
        return request->CommandBuffer()[10];
    };
    for (const u32 other : others) {
        CAPTURE(other);
        CHECK(call(other) == IPC::ResultInvalidInObject.raw);
    }
    CHECK(f.service->calls == 0);
    CHECK(f.service->taken == nullptr);
    CHECK(call(id) == ResultSuccess.raw);
    CHECK(f.service->calls == 1);
    CHECK(f.service->taken == object);
}

TEST_CASE("Each of the objects that a command takes is checked", "[ipc][ipc_bounds]") {
    Fixture f;
    f.manager->ConvertToDomain();
    auto& system = f.context.system;
    const auto add = [&](Service::SessionRequestHandlerPtr handler) {
        return static_cast<u32>(f.manager->AppendDomainHandler(std::move(handler)));
    };
    const auto call = [&](u32 target, u32 command, std::span<const u32> ids) {
        Message message = MessageTo(target, static_cast<u32>(ids.size()), command);
        std::ranges::copy(ids, message.words.begin() + message.arguments);
        const auto request = f.Context();
        REQUIRE(request->PopulateFromIncomingCommandBuffer(message.words.data()).IsSuccess());
        const auto handler = std::static_pointer_cast<Service::ServiceFrameworkBase>(
            f.manager->DomainHandler(target - 1).lock());
        handler->InvokeRequest(*request);
        return request->CommandBuffer()[10];
    };
    SECTION("one missing and one of another type") {
        const u32 right = add(std::make_shared<Interface>(system));
        const u32 other = add(std::make_shared<OtherInterface>(system));
        const u32 missing = other + 1;
        for (const auto& ids : {std::array{missing, other}, std::array{other, missing},
                                std::array{right, other}, std::array{missing, right}}) {
            CAPTURE(ids[0], ids[1]);
            CHECK(call(1, 8, ids) == IPC::ResultInvalidInObject.raw);
        }
        CHECK(f.service->calls == 0);
        CHECK(call(1, 8, std::array{right, right}) == ResultSuccess.raw);
        CHECK(f.service->calls == 1);
    }
    SECTION("by a command of the emulator") {
        using namespace Service;
        const u32 manager = add(std::make_shared<FileSystem::IMultiCommitManager>(system));
        const auto root = std::make_shared<FileSys::VectorVfsDirectory>();
        const std::array right{
            add(std::make_shared<FileSystem::IFileSystem>(system, root, FileSystem::SizeGetter{}))};
        const std::array storages{
            add(std::make_shared<AM::IStorage>(system, std::vector<u8>(4))),
            add(std::make_shared<FileSystem::IStorage>(system, nullptr)),
        };
        for (const u32 storage : storages) {
            CAPTURE(storage);
            CHECK(call(manager, 1, std::array{storage}) == IPC::ResultInvalidInObject.raw);
        }
        CHECK(call(manager, 1, right) == ResultSuccess.raw);
    }
}
