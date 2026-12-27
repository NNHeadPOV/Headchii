// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <tuple>
#include <vector>

#include "core/internal_network/local_redirect.h"
#include "core/internal_network/loopback.h"
#include "core/internal_network/sockets.h"

namespace Network {
namespace {

struct Message {
    SockAddrIn source;
    std::vector<u8> bytes;
    size_t offset{};
};

struct Endpoint {
    Type type{};
    SockAddrIn local{};
    std::optional<SockAddrIn> remote;
    std::weak_ptr<Endpoint> peer;
    std::deque<std::shared_ptr<Endpoint>> pending;
    size_t backlog{};
    std::deque<Message> messages;
    size_t queued{};
    bool read_closed{};
    bool write_closed{};
    bool closed{};
    bool v6_only{true};
    bool dual_stack{};

    bool Eof() const {
        const auto other = peer.lock();
        return read_closed ||
               (type == Type::STREAM && remote && (!other || other->closed || other->write_closed));
    }
};

IPv6Address AddressKey(const SockAddrIn& addr) {
    if (addr.family == Domain::INET6) {
        return addr.ip6;
    }
    IPv6Address mapped{};
    mapped[10] = mapped[11] = 0xff;
    std::copy(addr.ip.begin(), addr.ip.end(), mapped.begin() + 12);
    return mapped;
}

SockAddrIn AsFamily(SockAddrIn addr, Domain family) {
    if (addr.family != family) {
        if (family == Domain::INET6) {
            addr.ip6 = AddressKey(addr);
            addr.ip = {};
        } else {
            std::copy_n(addr.ip6.begin() + 12, 4, addr.ip.begin());
            addr.ip6 = {};
        }
        addr.family = family;
    }
    return addr;
}

SockAddrIn LocalAddress(Domain family) {
    SockAddrIn address{.family = family};
    if (family == Domain::INET6) {
        address.ip6.back() = 1;
    } else {
        address.ip = {127, 0, 0, 1};
    }
    return address;
}

} // namespace

struct LoopbackNetwork::State {
    std::mutex mutex;
    std::condition_variable changed;
    std::map<std::tuple<Type, IPv6Address, u16>, std::weak_ptr<Endpoint>> ports;
    u16 next_port{49152};
};

class LoopbackNetwork::Socket final : public SocketBase {
public:
    Socket(std::shared_ptr<State> network_, std::function<void()> notify_,
           std::shared_ptr<Endpoint> endpoint_ = std::make_shared<Endpoint>())
        : network{std::move(network_)}, notify{std::move(notify_)}, endpoint{std::move(endpoint_)} {
    }

    Errno Initialize(Domain domain, Type type, Protocol protocol) override {
        endpoint->type = type;
        endpoint->local.family = domain;
        return Errno::SUCCESS;
    }

    Errno Bind(SockAddrIn addr) override {
        std::scoped_lock lock{network->mutex};
        if (endpoint->closed || endpoint->local.portno || addr.family != endpoint->local.family) {
            return Errno::INVAL;
        }
        if (addr.ip == IPv4Address{} && addr.ip6 == IPv6Address{}) {
            const auto port = addr.portno;
            addr = LocalAddress(addr.family);
            addr.portno = port;
            return BindLocked(addr, addr.family == Domain::INET6 && !endpoint->v6_only);
        }
        if (!Reachable(addr)) {
            return Errno::ADDRNOTAVAIL;
        }
        return BindLocked(addr);
    }

    Errno Listen(s32 backlog) override {
        std::scoped_lock lock{network->mutex};
        if (endpoint->closed || endpoint->type != Type::STREAM || endpoint->remote) {
            return Errno::INVAL;
        }
        if (const auto err = AutoBind(); err != Errno::SUCCESS) {
            return err;
        }
        endpoint->backlog = std::clamp(backlog, 1, 128);
        return Errno::SUCCESS;
    }

    Errno Connect(SockAddrIn addr) override {
        std::unique_lock lock{network->mutex};
        if (!Reachable(addr)) {
            return Errno::NETUNREACH;
        }
        if (endpoint->closed) {
            return Errno::INVAL;
        }
        if (endpoint->type == Type::STREAM && endpoint->remote) {
            return Errno::ISCONN;
        }
        if (const auto err = AutoBind(&addr); err != Errno::SUCCESS) {
            return err;
        }
        if (endpoint->type == Type::STREAM) {
            auto listener = Find(addr);
            if (!listener || listener->pending.size() >= listener->backlog) {
                return Errno::CONNREFUSED;
            }
            auto accepted = std::make_shared<Endpoint>();
            accepted->type = Type::STREAM;
            accepted->v6_only = listener->v6_only;
            accepted->local = AsFamily(addr, listener->local.family);
            accepted->remote = AsFamily(SourceFor(addr), listener->local.family);
            accepted->peer = endpoint;
            endpoint->peer = accepted;
            listener->pending.push_back(std::move(accepted));
        }
        endpoint->remote = addr;
        Signal(lock);
        return Errno::SUCCESS;
    }

    std::pair<AcceptResult, Errno> Accept() override {
        std::unique_lock lock{network->mutex};
        if (!endpoint->backlog) {
            return {AcceptResult{}, Errno::INVAL};
        }
        if (const auto err = Wait(lock, 0, Deadline(receive_timeout),
                                  [&] { return !endpoint->pending.empty(); });
            err != Errno::SUCCESS) {
            return {AcceptResult{}, err};
        }
        auto accepted = endpoint->pending.front();
        endpoint->pending.pop_front();
        auto socket = std::make_unique<Socket>(network, notify, accepted);
        socket->receive_timeout = receive_timeout.load();
        socket->send_timeout = send_timeout.load();
        return {AcceptResult{std::move(socket), *accepted->remote}, Errno::SUCCESS};
    }

    std::pair<SockAddrIn, Errno> GetPeerName() override {
        std::scoped_lock lock{network->mutex};
        return {endpoint->remote.value_or(SockAddrIn{}),
                endpoint->remote ? Errno::SUCCESS : Errno::NOTCONN};
    }

    std::pair<SockAddrIn, Errno> GetSockName() override {
        std::scoped_lock lock{network->mutex};
        return {endpoint->local, Errno::SUCCESS};
    }

    std::pair<s32, Errno> Send(std::span<const u8> message, int flags) override {
        return SendTo(flags, message, nullptr);
    }

    std::pair<s32, Errno> SendTo(u32 flags, std::span<const u8> message,
                                 const SockAddrIn* addr) override {
        std::unique_lock lock{network->mutex};
        if (addr && !Reachable(*addr)) {
            return {-1, Errno::NETUNREACH};
        }
        if (endpoint->closed || endpoint->write_closed) {
            return {-1, Errno::PIPE};
        }
        const bool stream = endpoint->type == Type::STREAM;
        if (!endpoint->remote && (stream || !addr)) {
            return {-1, Errno::NOTCONN};
        }
        if (const auto err = AutoBind(addr); err != Errno::SUCCESS) {
            return {-1, err};
        }
        auto receiver = stream ? endpoint->peer.lock() : Find(addr ? *addr : *endpoint->remote);
        const auto disconnected = [&] {
            return !receiver || receiver->closed || receiver->read_closed || endpoint->write_closed;
        };
        const auto enqueue = [&](std::span<const u8> bytes) {
            const auto source = SourceFor(addr ? *addr : *endpoint->remote);
            receiver->messages.push_back(
                {AsFamily(source, receiver->local.family), {bytes.begin(), bytes.end()}});
            receiver->queued += bytes.size();
            Signal(lock);
        };
        if (!stream) {
            if (message.size() > MaxBytes) {
                return {-1, Errno::MSGSIZE};
            }
            if (!disconnected() && receiver->messages.size() < MaxMessages &&
                message.size() <= MaxBytes - receiver->queued) {
                enqueue(message);
            }
            return {static_cast<s32>(message.size()), Errno::SUCCESS};
        }
        const auto deadline = Deadline(send_timeout);
        const auto writable = [&] { return disconnected() || AvailableBytes(*receiver) != 0; };
        size_t sent{};
        while (sent < message.size()) {
            const auto err = Wait(lock, flags, deadline, writable);
            if (err != Errno::SUCCESS || disconnected()) {
                if (sent != 0) {
                    break;
                }
                return {-1, err != Errno::SUCCESS ? err : Errno::PIPE};
            }
            const auto count = std::min(message.size() - sent, AvailableBytes(*receiver));
            enqueue(message.subspan(sent, count));
            sent += count;
            if (sent == message.size() || non_blocking || (flags & FLAG_MSG_DONTWAIT)) {
                break;
            }
            lock.lock();
        }
        return {static_cast<s32>(sent), Errno::SUCCESS};
    }

    std::pair<s32, Errno> Recv(int flags, std::span<u8> message) override {
        return RecvFrom(flags, message, nullptr);
    }

    std::pair<s32, Errno> RecvFrom(int flags, std::span<u8> message, SockAddrIn* addr) override {
        u32 msg_flags{};
        return RecvMsg(flags, message, addr, msg_flags);
    }

    std::pair<s32, Errno> RecvMsg(int flags, std::span<u8> message, SockAddrIn* addr,
                                  u32& msg_flags) override {
        std::unique_lock lock{network->mutex};
        msg_flags = 0;
        if (endpoint->type == Type::STREAM && !endpoint->remote) {
            return {-1, Errno::NOTCONN};
        }
        const auto readable = [&] { return !endpoint->messages.empty() || endpoint->Eof(); };
        if (const auto err = Wait(lock, flags, Deadline(receive_timeout), readable);
            err != Errno::SUCCESS) {
            return {-1, err};
        }
        if (endpoint->messages.empty()) {
            return {0, Errno::SUCCESS};
        }
        auto& front = endpoint->messages.front();
        if (addr) {
            *addr = front.source;
        }
        const auto unread = std::span{front.bytes}.subspan(front.offset);
        const auto count = std::min(message.size(), unread.size());
        std::copy_n(unread.begin(), count, message.begin());
        if (count < unread.size() && endpoint->type == Type::DGRAM) {
            msg_flags = FLAG_MSG_TRUNC;
        }
        if (!(flags & FLAG_MSG_PEEK)) {
            if (count < unread.size() && endpoint->type == Type::STREAM) {
                front.offset += count;
                endpoint->queued -= count;
            } else {
                endpoint->queued -= unread.size();
                endpoint->messages.pop_front();
            }
            Signal(lock);
        }
        return {static_cast<s32>(count), Errno::SUCCESS};
    }

    std::optional<PollEvents> EmulatedPoll(PollEvents events) override {
        std::scoped_lock lock{network->mutex};
        PollEvents ready{};
        if (!endpoint->pending.empty() || !endpoint->messages.empty() || endpoint->Eof()) {
            ready |= events & (PollEvents::In | PollEvents::RdNorm);
        }
        if (endpoint->type == Type::STREAM && endpoint->remote && endpoint->write_closed &&
            endpoint->Eof()) {
            ready |= PollEvents::Hup;
        }
        auto peer = endpoint->peer.lock();
        if (endpoint->type == Type::DGRAM ||
            (endpoint->remote && (!peer || peer->closed || peer->read_closed ||
                                  endpoint->write_closed || AvailableBytes(*peer) != 0))) {
            ready |= events & PollEvents::Out;
        }
        return ready;
    }

    Errno Close() override {
        std::unique_lock lock{network->mutex};
        endpoint->closed = true;
        const auto& local = endpoint->local;
        const auto it = network->ports.find({endpoint->type, AddressKey(local), local.portno});
        if (it != network->ports.end() && it->second.lock() == endpoint) {
            network->ports.erase(it);
            if (endpoint->dual_stack) {
                network->ports.erase(
                    {endpoint->type, AddressKey(LocalAddress(Domain::INET)), local.portno});
            }
        }
        for (const auto& pending : endpoint->pending) {
            pending->closed = true;
        }
        endpoint->pending.clear();
        Signal(lock);
        return Errno::SUCCESS;
    }

    Errno Shutdown(ShutdownHow how) override {
        std::unique_lock lock{network->mutex};
        endpoint->read_closed |= how != ShutdownHow::WR;
        endpoint->write_closed |= how != ShutdownHow::RD;
        Signal(lock);
        return Errno::SUCCESS;
    }

    Errno SetIpv6Option(Ipv6Option option, s32 value) override {
        std::scoped_lock lock{network->mutex};
        if (option != Ipv6Option::V6Only || endpoint->local.portno != 0) {
            return Errno::INVAL;
        }
        endpoint->v6_only = value != 0;
        return Errno::SUCCESS;
    }

    std::pair<s32, Errno> GetIpv6Option(Ipv6Option option) override {
        std::scoped_lock lock{network->mutex};
        return {endpoint->v6_only, option == Ipv6Option::V6Only ? Errno::SUCCESS : Errno::INVAL};
    }

    bool IsOpened() const override {
        return false;
    }
    bool AcceptsProxyPacket(const ProxyPacket&) override {
        return false;
    }
    void HandleProxyPacket(const ProxyPacket&) override {}
    Errno SetLinger(bool, u32) override {
        return Errno::SUCCESS;
    }
    Errno SetKeepAlive(bool) override {
        return Errno::SUCCESS;
    }
    Errno SetBroadcast(bool) override {
        return Errno::SUCCESS;
    }
    Errno SetSndBuf(u32) override {
        return Errno::SUCCESS;
    }
    Errno SetRcvBuf(u32) override {
        return Errno::SUCCESS;
    }
    Errno SetSndTimeo(u32 value) override {
        send_timeout = value;
        return Errno::SUCCESS;
    }
    Errno SetRcvTimeo(u32 value) override {
        receive_timeout = value;
        return Errno::SUCCESS;
    }
    Errno SetNonBlock(bool value) override {
        non_blocking = value;
        return Errno::SUCCESS;
    }
    Errno SetNoDelay(bool value) override {
        no_delay = value;
        return Errno::SUCCESS;
    }
    Errno SetReuseAddr(bool value) override {
        reuse_addr = value;
        return Errno::SUCCESS;
    }
    Errno SetReusePort(bool value) override {
        reuse_port = value;
        return Errno::SUCCESS;
    }
    std::pair<bool, Errno> GetNoDelay() override {
        return {no_delay, Errno::SUCCESS};
    }
    std::pair<bool, Errno> GetReuseAddr() override {
        return {reuse_addr, Errno::SUCCESS};
    }
    std::pair<bool, Errno> GetReusePort() override {
        return {reuse_port, Errno::SUCCESS};
    }
    std::pair<Errno, Errno> GetPendingError() override {
        return {Errno::SUCCESS, Errno::SUCCESS};
    }

private:
    static constexpr size_t MaxBytes = 1024 * 1024;
    static constexpr size_t MaxMessages = 1024;

    static size_t AvailableBytes(const Endpoint& receiver) {
        return receiver.messages.size() < MaxMessages ? MaxBytes - receiver.queued : 0;
    }

    void Signal(std::unique_lock<std::mutex>& lock) {
        lock.unlock();
        network->changed.notify_all();
        notify();
    }

    static std::chrono::steady_clock::time_point Deadline(u32 timeout) {
        using namespace std::chrono;
        return timeout ? steady_clock::now() + milliseconds{timeout}
                       : steady_clock::time_point::max();
    }

    Errno Wait(std::unique_lock<std::mutex>& lock, u32 flags,
               std::chrono::steady_clock::time_point deadline, const auto& ready) {
        using namespace std::chrono;
        while (!endpoint->closed && !ready()) {
            if (SocketOperationsCancelled()) {
                return Errno::CONNABORTED;
            }
            const auto now = steady_clock::now();
            if (non_blocking || (flags & FLAG_MSG_DONTWAIT) || now >= deadline) {
                return Errno::AGAIN;
            }
            network->changed.wait_until(lock, std::min(deadline, now + milliseconds{50}));
        }
        return endpoint->closed ? Errno::BADF : Errno::SUCCESS;
    }

    SockAddrIn SourceFor(const SockAddrIn& target) const {
        if (endpoint->dual_stack && AddressKey(target)[10] == 0xff) {
            auto local = AsFamily(LocalAddress(Domain::INET), Domain::INET6);
            local.portno = endpoint->local.portno;
            return local;
        }
        return endpoint->local;
    }

    Errno BindLocked(SockAddrIn addr, bool dual_stack = false) {
        const bool automatic = !addr.portno;
        for (size_t i = 0; i < 16384; ++i) {
            if (automatic) {
                addr.portno = network->next_port++;
                if (!network->next_port) {
                    network->next_port = 49152;
                }
            }
            const auto key = std::tuple{endpoint->type, AddressKey(addr), addr.portno};
            const auto mapped =
                std::tuple{endpoint->type, AddressKey(LocalAddress(Domain::INET)), addr.portno};
            const auto available = [&](const auto& address) {
                const auto it = network->ports.find(address);
                return it == network->ports.end() || it->second.expired();
            };
            if (available(key) && (!dual_stack || available(mapped))) {
                network->ports[key] = endpoint;
                if (dual_stack) {
                    network->ports[mapped] = endpoint;
                }
                endpoint->dual_stack = dual_stack;
                endpoint->local = addr;
                return Errno::SUCCESS;
            }
            if (!automatic) {
                break;
            }
        }
        return Errno::ADDRINUSE;
    }

    bool Reachable(const SockAddrIn& addr) const {
        return addr.family == endpoint->local.family && LocalRedirect::IsLoopback(addr) &&
               !(addr.family == Domain::INET6 && endpoint->v6_only && addr.ip6[10] == 0xff);
    }

    Errno AutoBind(const SockAddrIn* target = nullptr) {
        if (endpoint->local.portno) {
            return Errno::SUCCESS;
        }
        if (target && target->family == Domain::INET6 && target->ip6[10] == 0xff) {
            return BindLocked(AsFamily(LocalAddress(Domain::INET), Domain::INET6));
        }
        return BindLocked(LocalAddress(endpoint->local.family),
                          !target && endpoint->local.family == Domain::INET6 && !endpoint->v6_only);
    }

    std::shared_ptr<Endpoint> Find(const SockAddrIn& target) const {
        const auto it = network->ports.find({endpoint->type, AddressKey(target), target.portno});
        if (it == network->ports.end()) {
            return {};
        }
        auto other = it->second.lock();
        if (!other || other->closed) {
            return {};
        }
        return other;
    }

    std::shared_ptr<State> network;
    std::function<void()> notify;
    std::shared_ptr<Endpoint> endpoint;
    std::atomic_bool non_blocking{};
    std::atomic<u32> receive_timeout{};
    std::atomic<u32> send_timeout{};
    std::atomic_bool no_delay{};
    std::atomic_bool reuse_addr{};
    std::atomic_bool reuse_port{};
};

LoopbackNetwork::LoopbackNetwork() : state{std::make_shared<State>()} {}

std::shared_ptr<SocketBase> LoopbackNetwork::Open(std::function<void()> notify) {
    return std::make_shared<Socket>(state, std::move(notify));
}

} // namespace Network
