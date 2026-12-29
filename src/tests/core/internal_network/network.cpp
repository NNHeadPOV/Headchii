// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <semaphore>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef __APPLE__
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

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

namespace {

/// Two ends of a TCP connection on this machine
struct Connection {
    explicit Connection(bool non_blocking_listener = false) {
        Network::Socket listener;
        REQUIRE(listener.Initialize(Network::Domain::INET, Network::Type::STREAM,
                                    Network::Protocol::TCP) == Network::Errno::SUCCESS);
        REQUIRE(listener.Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) ==
                Network::Errno::SUCCESS);
        REQUIRE(listener.Listen(1) == Network::Errno::SUCCESS);
        REQUIRE(local.Initialize(Network::Domain::INET, Network::Type::STREAM,
                                 Network::Protocol::TCP) == Network::Errno::SUCCESS);
        REQUIRE(local.Connect(listener.GetSockName().first) == Network::Errno::SUCCESS);
        REQUIRE(listener.SetNonBlock(non_blocking_listener) == Network::Errno::SUCCESS);
        auto [accepted, error] = listener.Accept();
        for (int i = 0; i < 100 && error == Network::Errno::AGAIN; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
            std::tie(accepted, error) = listener.Accept();
        }
        REQUIRE(error == Network::Errno::SUCCESS);
        peer = std::move(accepted.socket);
    }

    Network::NetworkInstance network_instance;
    Network::Socket local;
    std::unique_ptr<Network::SocketBase> peer;
};

} // namespace

TEST_CASE("Network::PerCallNonblockingSend", "[core][sockets]") {
    using namespace std::chrono_literals;
    const bool send_to = GENERATE(false, true);
    CAPTURE(send_to);
    Connection connection;
    Network::Socket& socket = connection.local;
    const auto send = [&](std::span<const u8> data, int flags) {
        return send_to ? socket.SendTo(static_cast<u32>(flags), data, nullptr)
                       : socket.Send(data, flags);
    };

    // The peer doesn't read, so at some point there is no space left.
    const std::vector<u8> piece(0x1000);
    auto fill = std::async(std::launch::async, [&] {
        for (int i = 0; i < 10'000; ++i) {
            if (const auto result = send(piece, Network::FLAG_MSG_DONTWAIT); result.first < 0) {
                return result;
            }
        }
        return std::pair{0, Network::Errno::SUCCESS};
    });
    const bool returned = fill.wait_for(10s) == std::future_status::ready;
    std::vector<u8> buffer(0x10000);
    while (fill.wait_for(0ms) != std::future_status::ready) {
        // It waits: let it end.
        connection.peer->Recv(Network::FLAG_MSG_DONTWAIT, buffer);
    }
    const auto full = fill.get();
    REQUIRE(returned);
    CHECK(full == std::pair{-1, Network::Errno::AGAIN});

    // The socket's own mode is still to wait.
    REQUIRE(socket.SetRcvTimeo(200) == Network::Errno::SUCCESS);
    const auto start = std::chrono::steady_clock::now();
    CHECK(socket.Recv(0, buffer).first == -1);
    CHECK(std::chrono::steady_clock::now() - start >= 150ms);
    const std::vector<u8> data(16'000'000);
    auto blocking = std::async(std::launch::async, [&] { return send(data, 0); });
    while (blocking.wait_for(0ms) != std::future_status::ready) {
        connection.peer->Recv(Network::FLAG_MSG_DONTWAIT, buffer);
    }
    CHECK(blocking.get() == std::pair{static_cast<s32>(data.size()), Network::Errno::SUCCESS});
}

// Not on Windows and the BSDs, where Accept doesn't clear the mode a socket may take from its
// listener.
#if defined(__linux__) || defined(__APPLE__)
TEST_CASE("Network::AcceptedSocketsWait", "[core][sockets]") {
    // Whatever the mode of the listener
    using namespace std::chrono_literals;
    const bool non_blocking_listener = GENERATE(false, true);
    CAPTURE(non_blocking_listener);
    Connection connection{non_blocking_listener};
    REQUIRE(connection.peer->SetRcvTimeo(200) == Network::Errno::SUCCESS);
    const std::array<u8, 1> data{'x'};
    std::array<u8, 1> buffer{};
    for (int i = 0; i < 2; ++i) {
        const auto start = std::chrono::steady_clock::now();
        CHECK(connection.peer->Recv(0, buffer).second == Network::Errno::AGAIN);
        CHECK(std::chrono::steady_clock::now() - start >= 150ms);
        // A send that doesn't wait changes nothing.
        CHECK(connection.peer->Send(data, Network::FLAG_MSG_DONTWAIT).first == 1);
    }
}
#endif

TEST_CASE("Network::BlockingReceivesBesideNonblockingSends", "[core][sockets]") {
    using namespace std::chrono_literals;
    Connection connection;
    Network::Socket& socket = connection.local;
    std::atomic_bool stop = false;
    std::atomic<size_t> sent = 0;
    std::jthread sender{[&] {
        const std::array<u8, 1> data{'x'};
        while (!stop) {
            if (const auto [size, error] = socket.Send(data, Network::FLAG_MSG_DONTWAIT);
                size > 0) {
                ++sent;
            } else if (error != Network::Errno::AGAIN) {
                break;
            }
        }
    }};
    std::jthread reader{[&] {
        std::vector<u8> buffer(0x1000);
        while (connection.peer->Recv(0, buffer).first > 0) {
        }
    }};
    SCOPE_EXIT {
        stop = true;
        sender.join();
        socket.Shutdown(Network::ShutdownHow::RDWR);
        reader.join();
    };

    SECTION("A receive waits as long as its timeout") {
        REQUIRE(socket.SetRcvTimeo(200) == Network::Errno::SUCCESS);
        for (int i = 0; i < 5; ++i) {
            std::array<u8, 1> buffer{};
            const auto start = std::chrono::steady_clock::now();
            const auto [size, error] = socket.Recv(0, buffer);
            const auto waited = std::chrono::steady_clock::now() - start;
            CHECK(size == -1);
            CHECK((error == Network::Errno::AGAIN || error == Network::Errno::TIMEDOUT));
            CHECK(waited >= 190ms);
            CHECK(waited < 10s);
        }
    }
    SECTION("A receive waits for data") {
        for (int i = 0; i < 20; ++i) {
            std::array<u8, 1> buffer{};
            auto receive = std::async(std::launch::async, [&] { return socket.Recv(0, buffer); });
            CHECK(receive.wait_for(10ms) == std::future_status::timeout);
            const std::array<u8, 1> data{'y'};
            CHECK(connection.peer->Send(data, 0).first == 1);
            CHECK(receive.get() == std::pair{1, Network::Errno::SUCCESS});
        }
    }
    CHECK(sent > 0);
}

// Only macOS goes on with such calls itself. Elsewhere this would test the host, or on Windows a
// wait without a limit.
#ifdef __APPLE__
namespace {
/// Called with the number of the socket before each of the host's sends, while set
std::atomic<const std::function<void(int)>*> before_send = nullptr;

/// What a call gives that has to end soon. One that doesn't fails the test, which then closes the
/// connection's other side to let it end.
std::pair<s32, Network::Errno> EndOf(std::future<std::pair<s32, Network::Errno>>& call,
                                     Connection& connection) {
    const bool ended = call.wait_for(std::chrono::seconds{5}) == std::future_status::ready;
    CHECK(ended);
    if (!ended) {
        connection.peer->Close();
    }
    return call.get();
}

/// Sends pieces that don't wait until there is no space left
void Fill(Network::Socket& socket, std::span<const u8> piece) {
    for (int full = 0; full < 20; ++full) {
        while (socket.Send(piece, Network::FLAG_MSG_DONTWAIT).first > 0) {
            full = 0;
        }
        // The host may still move data to the peer's side.
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
}

/// Keeps the host's socket nonblocking: holds a send of nothing that doesn't wait right before the
/// host's send. Calls next before the socket's other sends, which have to end before this does.
class NonblockingHold {
public:
    explicit NonblockingHold(Network::Socket& socket, std::function<void()> next)
        : hook{[this, number = socket.GetFD(), next_send = std::move(next)](int fd) {
              if (fd != number) {
                  return;
              }
              if (first.exchange(false)) {
                  held.release();
                  go.acquire();
              } else {
                  next_send();
              }
          }} {
        before_send = &hook;
        sender = std::jthread{[&socket] { socket.Send({}, Network::FLAG_MSG_DONTWAIT); }};
        held.acquire();
    }
    ~NonblockingHold() {
        go.release();
        sender.join();
        before_send = nullptr;
    }

private:
    std::atomic_bool first = true;
    std::binary_semaphore held{0};
    std::binary_semaphore go{0};
    const std::function<void(int)> hook;
    std::jthread sender;
};
} // namespace

// The emulator's sends come here too, as the linker takes the program's own function first.
extern "C" ssize_t send(int fd, const void* data, size_t size, int flags) {
    static const auto host_send = reinterpret_cast<decltype(&send)>(dlsym(RTLD_NEXT, "send"));
    if (const auto* const hook = before_send.load()) {
        (*hook)(fd);
    }
    return host_send(fd, data, size, flags);
}

TEST_CASE("Network::CloseDuringASendThatGoesOn", "[core][sockets]") {
    using namespace std::chrono_literals;
    Connection connection;
    Network::Socket& socket = connection.local;
    const int number = socket.GetFD();
    // More than there ever is space for, so that the host's own call can't send all of it
    const std::vector<u8> message(32'000'000, 'x');
    std::vector<u8> buffer(0x10000);

    // Hold the call that goes on right before the host's send, and close the socket there.
    std::binary_semaphore held{0};
    std::binary_semaphore go{0};
    std::atomic_int sends = 0;
    const NonblockingHold hold{socket, [&] {
                                   if (sends++ == 1) {
                                       held.release();
                                       go.acquire();
                                   }
                               }};
    auto send = std::async(std::launch::async, [&] { return socket.Send(message, 0); });
    bool is_held = false;
    for (int i = 0; i < 1000 && !is_held; ++i) {
        connection.peer->Recv(Network::FLAG_MSG_DONTWAIT, buffer);
        is_held = held.try_acquire_for(10ms);
    }
    CHECK(is_held);
    auto close = std::async(std::launch::async, [&] { return socket.Close(); });
    std::array<int, 2> others{-1, -1};
    SCOPE_EXIT {
        for (const int fd : others) {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    };
    const auto open_others = [&] {
        // They get the lowest numbers that are free.
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, others.data()) == 0);
        for (const int fd : others) {
            CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
        }
    };
    const bool closed = close.wait_for(200ms) == std::future_status::ready;
    if (closed) {
        open_others();
    }
    go.release();
    CHECK(EndOf(send, connection).first == -1);
    CHECK(close.get() == Network::Errno::SUCCESS);
    if (!closed) {
        open_others();
    }
    REQUIRE((others[0] == number || others[1] == number));
    const int other_side = others[0] == number ? others[1] : others[0];
    CHECK(recv(other_side, buffer.data(), buffer.size(), 0) == -1);
}

TEST_CASE("Network::TimeoutChangedDuringASend", "[core][sockets]") {
    using namespace std::chrono_literals;
    Connection connection;
    Network::Socket& socket = connection.local;
    const std::vector<u8> piece(0x1000);
    Fill(socket, piece);
    REQUIRE(socket.SetSndTimeo(500) == Network::Errno::SUCCESS);
    // Change it once the call runs, right before the host's own send, which then fails at once.
    std::atomic_int sends = 0;
    std::chrono::steady_clock::time_point start;
    Network::Errno changed{};
    const NonblockingHold hold{socket, [&] {
                                   if (sends++ == 0) {
                                       start = std::chrono::steady_clock::now();
                                       changed = socket.SetSndTimeo(3000);
                                   }
                               }};
    auto send = std::async(std::launch::async, [&] {
        const auto result = socket.Send(piece, 0);
        return std::pair{result, std::chrono::steady_clock::now()};
    });
    const auto [result, end] = send.get();
    CHECK(changed == Network::Errno::SUCCESS);
    CHECK(result == std::pair{-1, Network::Errno::AGAIN});
    CHECK(end - start >= 490ms);
    CHECK(end - start < 1500ms);
}

TEST_CASE("Network::TimeoutsBesideOverlappingNonblockingSends", "[core][sockets]") {
    using namespace std::chrono_literals;
    Connection connection;
    Network::Socket& socket = connection.local;
    // There is no space left, so these sends fail and one of them runs at nearly any time.
    const std::vector<u8> piece(0x1000);
    Fill(socket, piece);
    std::atomic_bool stop = false;
    std::vector<std::jthread> senders;
    const auto start_senders = [&] {
        stop = false;
        for (int i = 0; i < 4; ++i) {
            senders.emplace_back([&] {
                while (!stop) {
                    socket.Send(piece, Network::FLAG_MSG_DONTWAIT);
                }
            });
        }
    };
    start_senders();
    SCOPE_EXIT {
        stop = true;
    };
    std::vector<u8> buffer(0x1000);

    SECTION("A receive ends at its timeout") {
        REQUIRE(socket.SetRcvTimeo(500) == Network::Errno::SUCCESS);
        for (int i = 0; i < 4; ++i) {
            const auto start = std::chrono::steady_clock::now();
            CHECK(socket.Recv(0, buffer) == std::pair{-1, Network::Errno::AGAIN});
            const auto waited = std::chrono::steady_clock::now() - start;
            CHECK(waited >= 490ms);
            CHECK(waited < 900ms);
        }
    }
    SECTION("A send ends at its timeout") {
        REQUIRE(socket.SetSndTimeo(500) == Network::Errno::SUCCESS);
        for (int i = 0; i < 4; ++i) {
            const auto start = std::chrono::steady_clock::now();
            CHECK(socket.Send(piece, 0) == std::pair{-1, Network::Errno::AGAIN});
            const auto waited = std::chrono::steady_clock::now() - start;
            CHECK(waited >= 490ms);
            CHECK(waited < 900ms);
        }
    }
    SECTION("A send that gets some space ends at its timeout") {
        REQUIRE(socket.SetSndTimeo(1000) == Network::Errno::SUCCESS);
        const std::vector<u8> data(32'000'000);
        const auto start = std::chrono::steady_clock::now();
        auto send = std::async(std::launch::async, [&] { return socket.Send(data, 0); });
        std::this_thread::sleep_for(600ms);
        // Far less than the message. The other sends end once there is space, so that the message
        // gets some of it.
        for (size_t read = 0;
             read < 2'000'000 && std::chrono::steady_clock::now() - start < 900ms;) {
            const auto [size, error] = connection.peer->Recv(Network::FLAG_MSG_DONTWAIT, buffer);
            read += size > 0 ? static_cast<size_t>(size) : 0;
            stop = stop || read > 500'000;
        }
        stop = true;
        const auto [sent, send_error] = send.get();
        const auto waited = std::chrono::steady_clock::now() - start;
        CHECK(send_error == Network::Errno::SUCCESS);
        CHECK(sent > 0);
        CHECK(sent < static_cast<s32>(data.size()));
        CHECK(waited >= 990ms);
        CHECK(waited < 1400ms);
    }
    SECTION("A send goes on with the rest of its data") {
        REQUIRE(socket.SetSndTimeo(10'000) == Network::Errno::SUCCESS);
        REQUIRE(connection.peer->SetRcvTimeo(5000) == Network::Errno::SUCCESS);
        // No zeros, unlike what the other sends have sent
        std::vector<u8> data(16'000'000);
        for (size_t i = 0; i < data.size(); ++i) {
            data[i] = static_cast<u8>(i % 251 + 1);
        }
        auto send = std::async(std::launch::async, [&] { return socket.Send(data, 0); });
        std::this_thread::sleep_for(100ms);
        stop = true;
        senders.clear();
        std::vector<u8> received;
        received.reserve(data.size() + buffer.size());
        while (received.size() < data.size()) {
            const auto [size, error] = connection.peer->Recv(0, buffer);
            if (size <= 0) {
                break;
            }
            std::copy_if(buffer.begin(), buffer.begin() + size, std::back_inserter(received),
                         [](u8 value) { return value != 0; });
        }
        CHECK(send.get() == std::pair{static_cast<s32>(data.size()), Network::Errno::SUCCESS});
        const bool same = received == data;
        CHECK(same);
    }
    SECTION("A send without a timeout sends everything") {
        // While the other sends go on, and to a peer that reads slowly
        std::vector<u8> data(8'000'000);
        for (size_t i = 0; i < data.size(); ++i) {
            data[i] = static_cast<u8>(i % 251 + 1);
        }
        for (int i = 0; i < 8; ++i) {
            CAPTURE(i);
            const bool send_to = i >= 4;
            if (i % 2 != 0) {
                // The other sends start once this one has sent some of its data
                stop = true;
                senders.clear();
            }
            auto send = std::async(std::launch::async, [&] {
                return send_to ? socket.SendTo(0, data, nullptr) : socket.Send(data, 0);
            });
            std::vector<u8> received;
            received.reserve(data.size() + 0x10000);
            std::vector<u8> part(0x10000);
            const auto start = std::chrono::steady_clock::now();
            while (received.size() < data.size() &&
                   std::chrono::steady_clock::now() - start < 10s) {
                // The send can end before all its data is on the peer's side, so go on reading.
                std::this_thread::sleep_for(1ms);
                if (senders.empty() && received.size() > 1'000'000) {
                    start_senders();
                }
                const auto [size, error] = connection.peer->Recv(Network::FLAG_MSG_DONTWAIT, part);
                if (size > 0) {
                    std::copy_if(part.begin(), part.begin() + size, std::back_inserter(received),
                                 [](u8 value) { return value != 0; });
                }
            }
            const bool same = received == data;
            CHECK(same);
            if (!same) {
                // Lets a send that still waits end
                socket.Shutdown(Network::ShutdownHow::RDWR);
            }
            CHECK(EndOf(send, connection) ==
                  std::pair{static_cast<s32>(data.size()), Network::Errno::SUCCESS});
            if (!same) {
                break;
            }
        }
    }
    SECTION("A send without a timeout ends when the connection does") {
        const bool closes = GENERATE(false, true);
        // It fails even if it has sent some of its data
        const bool sends_some = GENERATE(false, true);
        CAPTURE(closes, sends_some);
        REQUIRE(connection.peer->SetRcvTimeo(5000) == Network::Errno::SUCCESS);
        const std::vector<u8> data(sends_some ? 32'000'000 : 0x1000, 'x');
        auto send = std::async(std::launch::async, [&] { return socket.Send(data, 0); });
        std::this_thread::sleep_for(100ms);
        if (sends_some) {
            // The other sends' data keeps coming, whatever this one does
            const auto start = std::chrono::steady_clock::now();
            std::ptrdiff_t read = 0;
            while (read < 100'000 && std::chrono::steady_clock::now() - start < 10s) {
                const s32 size = connection.peer->Recv(0, buffer).first;
                if (size <= 0) {
                    break;
                }
                read += std::count(buffer.begin(), buffer.begin() + size, u8{'x'});
            }
            CHECK(read >= 100'000);
        }
        stop = true;
        senders.clear();
        CHECK(send.wait_for(0ms) == std::future_status::timeout);
        const auto start = std::chrono::steady_clock::now();
        CHECK((closes ? socket.Close() : socket.Shutdown(Network::ShutdownHow::RDWR)) ==
              Network::Errno::SUCCESS);
        CHECK(EndOf(send, connection).first == -1);
        CHECK(std::chrono::steady_clock::now() - start < 2s);
    }
    SECTION("A receive gets data that comes before its timeout, if it has one") {
        REQUIRE(socket.SetRcvTimeo(GENERATE(0, 5000)) == Network::Errno::SUCCESS);
        const std::array<u8, 1> data{'y'};
        for (int i = 0; i < 4; ++i) {
            auto receive = std::async(std::launch::async, [&] { return socket.Recv(0, buffer); });
            std::this_thread::sleep_for(50ms);
            CHECK(connection.peer->Send(data, 0).first == 1);
            CHECK(receive.get() == std::pair{1, Network::Errno::SUCCESS});
        }
    }
    SECTION("A receive ends when the socket closes") {
        REQUIRE(socket.SetRcvTimeo(GENERATE(0, 5000)) == Network::Errno::SUCCESS);
        const auto start = std::chrono::steady_clock::now();
        auto receive = std::async(std::launch::async, [&] { return socket.Recv(0, buffer); });
        std::this_thread::sleep_for(50ms);
        stop = true;
        senders.clear();
        CHECK(socket.Close() == Network::Errno::SUCCESS);
        CHECK(EndOf(receive, connection).first == -1);
        CHECK(std::chrono::steady_clock::now() - start < 2s);
    }
}
#endif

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
