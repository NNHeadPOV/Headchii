// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "core/internal_network/network.h"
#include "core/internal_network/sockets.h"
#include "tests/common/restore_eden_path.h"
#include "tests/common/test_log.h"

TEST_CASE("Network::Errors", "[core]") {
    Network::NetworkInstance network_instance; // initialize network

    Network::Socket socks[2];
    for (Network::Socket& sock : socks) {
        REQUIRE(sock.Initialize(Network::Domain::INET, Network::Type::STREAM,
                                Network::Protocol::TCP) == Network::Errno::SUCCESS);
    }

    Network::SockAddrIn addr{
        Network::Domain::INET,
        {127, 0, 0, 1},
        1, // hopefully nobody running this test has something listening on port 1
    };
    REQUIRE(socks[0].Connect(addr) == Network::Errno::CONNREFUSED);

    std::vector<u8> message{1, 2, 3, 4};
    REQUIRE(socks[1].Recv(0, message).second == Network::Errno::NOTCONN);
}

TEST_CASE("Network::PerCallNonblockingReceive", "[core][sockets]") {
    using namespace std::chrono_literals;
    Network::NetworkInstance network_instance;
    Network::Socket receiver;
    Network::Socket sender;
    REQUIRE(receiver.Initialize(Network::Domain::INET, Network::Type::DGRAM,
                                Network::Protocol::UDP) == Network::Errno::SUCCESS);
    REQUIRE(sender.Initialize(Network::Domain::INET, Network::Type::DGRAM,
                              Network::Protocol::UDP) == Network::Errno::SUCCESS);
    REQUIRE(receiver.Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) ==
            Network::Errno::SUCCESS);
    REQUIRE(receiver.SetRcvTimeo(2000) == Network::Errno::SUCCESS);
    const auto [address, address_error] = receiver.GetSockName();
    REQUIRE(address_error == Network::Errno::SUCCESS);

    auto blocking = std::async(std::launch::async, [&] {
        std::array<u8, 1> buffer{};
        const auto [size, error] = receiver.RecvFrom(0, buffer, nullptr);
        return std::pair{std::pair{size, error}, buffer[0]};
    });
    const bool remained_blocked = blocking.wait_for(100ms) == std::future_status::timeout;
    auto no_wait = std::async(std::launch::async, [&] {
        std::array<u8, 1> buffer{};
        return receiver.RecvFrom(Network::FLAG_MSG_DONTWAIT, buffer, nullptr);
    });
    const bool returned_promptly = no_wait.wait_for(1s) == std::future_status::ready;
    const std::array<u8, 1> data{'x'};
    const auto first_send = sender.SendTo(0, data, &address);
    const auto second_send = sender.SendTo(0, data, &address);
    const auto no_wait_result = no_wait.get();
    const auto [blocking_result, received] = blocking.get();

    CHECK(remained_blocked);
    CHECK(returned_promptly);
    CHECK(no_wait_result.first == -1);
    CHECK(no_wait_result.second == Network::Errno::AGAIN);
    CHECK(first_send.second == Network::Errno::SUCCESS);
    CHECK(second_send.second == Network::Errno::SUCCESS);
    CHECK(blocking_result.first == 1);
    CHECK(blocking_result.second == Network::Errno::SUCCESS);
    CHECK(received == 'x');
}

TEST_CASE("Network::ReusePortSharesUdpPort", "[core][sockets]") {
    Network::NetworkInstance network_instance;
    Network::Socket first;
    Network::Socket second;
    Network::Socket without_option;
    for (Network::Socket* socket : {&first, &second, &without_option}) {
        REQUIRE(socket->Initialize(Network::Domain::INET, Network::Type::DGRAM,
                                   Network::Protocol::UDP) == Network::Errno::SUCCESS);
    }
    REQUIRE(first.SetReusePort(true) == Network::Errno::SUCCESS);
    REQUIRE(second.SetReusePort(true) == Network::Errno::SUCCESS);
    REQUIRE(first.Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) == Network::Errno::SUCCESS);
    const auto [address, address_error] = first.GetSockName();
    REQUIRE(address_error == Network::Errno::SUCCESS);

    CHECK(first.GetReusePort() == std::pair{true, Network::Errno::SUCCESS});
    CHECK(without_option.GetReusePort() == std::pair{false, Network::Errno::SUCCESS});
    CHECK(second.Bind(address) == Network::Errno::SUCCESS);
    CHECK(without_option.Bind(address) == Network::Errno::ADDRINUSE);
}

TEST_CASE("Network::ReuseOptionsStayIndependent", "[core][sockets]") {
    Network::NetworkInstance network_instance;
    Network::Socket socket;
    REQUIRE(socket.Initialize(Network::Domain::INET, Network::Type::DGRAM,
                              Network::Protocol::UDP) == Network::Errno::SUCCESS);
    constexpr std::pair set{true, Network::Errno::SUCCESS};
    constexpr std::pair unset{false, Network::Errno::SUCCESS};

    REQUIRE(socket.SetReuseAddr(true) == Network::Errno::SUCCESS);
    CHECK(socket.GetReusePort() == unset);
    REQUIRE(socket.SetReusePort(false) == Network::Errno::SUCCESS);
    CHECK(socket.GetReuseAddr() == set);

    REQUIRE(socket.SetReusePort(true) == Network::Errno::SUCCESS);
    REQUIRE(socket.SetReuseAddr(false) == Network::Errno::SUCCESS);
    CHECK(socket.GetReusePort() == set);
    CHECK(socket.GetReuseAddr() == unset);
}

TEST_CASE("Network::UnconnectedUdpIgnoresPortUnreachable", "[core][sockets]") {
    using namespace std::chrono_literals;
    Network::NetworkInstance network_instance;
    Network::Socket socket;
    Network::Socket departed;
    for (Network::Socket* each : {&socket, &departed}) {
        REQUIRE(each->Initialize(Network::Domain::INET, Network::Type::DGRAM,
                                 Network::Protocol::UDP) == Network::Errno::SUCCESS);
        REQUIRE(each->Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) ==
                Network::Errno::SUCCESS);
    }
    const auto [own_address, own_error] = socket.GetSockName();
    const auto [departed_address, departed_error] = departed.GetSockName();
    REQUIRE(own_error == Network::Errno::SUCCESS);
    REQUIRE(departed_error == Network::Errno::SUCCESS);
    REQUIRE(departed.Close() == Network::Errno::SUCCESS);

    // The closed port answers with ICMP port unreachable, as a peer that left does.
    const std::array<u8, 1> data{'x'};
    REQUIRE(socket.SendTo(0, data, &departed_address).second == Network::Errno::SUCCESS);
    std::this_thread::sleep_for(50ms);
    std::array<u8, 1> buffer{};
    CHECK(socket.RecvFrom(Network::FLAG_MSG_DONTWAIT, buffer, nullptr) ==
          std::pair{-1, Network::Errno::AGAIN});

    REQUIRE(socket.SendTo(0, data, &own_address).second == Network::Errno::SUCCESS);
    REQUIRE(socket.SetRcvTimeo(2000) == Network::Errno::SUCCESS);
    CHECK(socket.RecvFrom(0, buffer, nullptr) == std::pair{1, Network::Errno::SUCCESS});
}

#ifndef _WIN32
namespace {
volatile std::sig_atomic_t broken_pipes = 0;
} // namespace

TEST_CASE("Network::SendAfterTheConnectionEnded", "[core][sockets]") {
    // Both sends fail with EPIPE. SIGPIPE would end the emulator, so here it is only counted.
    const bool send_to = GENERATE(false, true);
    const bool peer_left = GENERATE(false, true);
    CAPTURE(send_to, peer_left);
    struct sigaction count{};
    struct sigaction previous{};
    count.sa_handler = [](int) { broken_pipes = broken_pipes + 1; };
    REQUIRE(sigaction(SIGPIPE, &count, &previous) == 0);
    SCOPE_EXIT {
        sigaction(SIGPIPE, &previous, nullptr);
    };
    broken_pipes = 0;

    Network::NetworkInstance network_instance;
    Network::Socket listener;
    Network::Socket socket;
    for (Network::Socket* each : {&listener, &socket}) {
        REQUIRE(each->Initialize(Network::Domain::INET, Network::Type::STREAM,
                                 Network::Protocol::TCP) == Network::Errno::SUCCESS);
    }
    REQUIRE(listener.Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) == Network::Errno::SUCCESS);
    REQUIRE(listener.Listen(1) == Network::Errno::SUCCESS);
    REQUIRE(socket.Connect(listener.GetSockName().first) == Network::Errno::SUCCESS);
    const auto accepted = listener.Accept();
    REQUIRE(accepted.second == Network::Errno::SUCCESS);
    if (peer_left) {
        REQUIRE(accepted.first.socket->Close() == Network::Errno::SUCCESS);
    } else {
        REQUIRE(socket.Shutdown(Network::ShutdownHow::WR) == Network::Errno::SUCCESS);
    }

    // Once the peer has left, some sends can still succeed or fail another way first.
    const std::array<u8, 1> data{'x'};
    std::pair<s32, Network::Errno> result;
    for (int i = 0; i < 200; ++i) {
        result = send_to ? socket.SendTo(0, data, nullptr) : socket.Send(data, 0);
        if (result.second == Network::Errno::PIPE) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    CHECK(result == std::pair{-1, Network::Errno::PIPE});
    CHECK(broken_pipes == 0);
}
#endif

TEST_CASE("Network::DefaultProtocol", "[core][sockets]") {
    // Protocol 0 (IP) asks the host for its default protocol: Ocarina of Time's boot probe opens
    // an INET6 datagram socket with it. Outside FreeBSD it reached 0 only through the
    // unimplemented path, which logged a critical line at every boot.
    Network::NetworkInstance network_instance;
    Tests::InitializeTestLog();
    Common::Log::SetRingCapacity(1024);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
    };
    // Markers around the sockets: the end one shows the ring caught this test's lines, so the
    // check below can't pass on an empty ring, and only lines between them are checked.
    const auto stamp = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::string begin = "protocol ip begin " + stamp;
    const std::string end = "protocol ip end " + stamp;
    LOG_INFO(Network, "{}", begin);
    u64 after = 0;
    for (const auto& line : Common::Log::ReadRing(0)) {
        if (line.text.find(begin) != std::string::npos) {
            after = line.sequence;
        }
    }
    REQUIRE(after != 0);

    Network::Socket v4;
    CHECK(v4.Initialize(Network::Domain::INET, Network::Type::DGRAM, Network::Protocol::IP) ==
          Network::Errno::SUCCESS);
    // A host without IPv6 refuses the socket itself; only the translation is checked then.
    Network::Socket v6;
    const bool has_v6 = v6.Initialize(Network::Domain::INET6, Network::Type::DGRAM,
                                      Network::Protocol::IP) == Network::Errno::SUCCESS;
    INFO("host IPv6 socket: " << has_v6);
    LOG_INFO(Network, "{}", end);

    bool ended = false;
    for (const auto& line : Common::Log::ReadRing(after)) {
        if (line.text.find(end) != std::string::npos) {
            ended = true;
            break;
        }
        INFO(line.text);
        CHECK(line.text.find("Unimplemented protocol") == std::string::npos);
    }
    REQUIRE(ended);
}
