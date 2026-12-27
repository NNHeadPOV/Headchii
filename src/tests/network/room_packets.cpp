// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "network/network.h"
#include "network/packet.h"
#include "network/room.h"
#include "network/room_enet.h"
#include "network/room_member.h"

namespace {

using namespace std::chrono_literals;
using Host = std::unique_ptr<ENetHost, decltype(&enet_host_destroy)>;

template <typename Func>
bool WaitUntil(Func&& func) {
    const auto end = std::chrono::steady_clock::now() + 10s;
    while (!func()) {
        if (std::chrono::steady_clock::now() > end) {
            return false;
        }
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

struct NetworkScope {
    NetworkScope() {
        REQUIRE(Network::Init());
    }
    ~NetworkScope() {
        Network::Shutdown();
    }
};

/// A host on a free port of this machine
Host LocalHost() {
    ENetAddress address{};
    REQUIRE(enet_address_set_host_ip(&address, "127.0.0.1") == 0);
    Host host{Network::CreateRoomHost(&address, 4), &enet_host_destroy};
    REQUIRE(host);
    return host;
}

void Send(ENetPeer* peer, const Network::Packet& packet) {
    ENetPacket* const enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    REQUIRE(enet_packet);
    REQUIRE(enet_peer_send(peer, 0, enet_packet) == 0);
}

/// Runs the host until func holds
template <typename Func>
bool PumpUntil(ENetHost* host, Func&& func) {
    const auto end = std::chrono::steady_clock::now() + 10s;
    while (!func()) {
        if (std::chrono::steady_clock::now() > end) {
            return false;
        }
        ENetEvent event{};
        if (enet_host_service(host, &event, 5) > 0 && event.type == ENET_EVENT_TYPE_RECEIVE) {
            enet_packet_destroy(event.packet);
        }
    }
    return true;
}

Network::Packet JoinRequest(const std::string& nickname) {
    Network::Packet packet;
    packet.Write(static_cast<u8>(Network::IdJoinRequest));
    packet.Write(nickname);
    packet.Write(Network::NoPreferredIP);
    packet.Write(Network::network_version);
    packet.Write(std::string{});
    packet.Write(std::string{});
    return packet;
}

Network::Packet ChatFromRoom(const std::string& message) {
    Network::Packet packet;
    packet.Write(static_cast<u8>(Network::IdChatMessage));
    packet.Write(std::string{"sender"});
    packet.Write(std::string{});
    packet.Write(message);
    return packet;
}

} // Anonymous namespace

TEST_CASE("A room ignores packets without data", "[network][room]") {
    const NetworkScope network;
    const u16 port = LocalHost()->address.port;
    const auto room = Network::GetRoom().lock();
    REQUIRE(room->Create("room", "", "127.0.0.1", port, "", 4, "host", {}, nullptr, {}));

    const Host client{Network::CreateRoomHost(nullptr, 1), &enet_host_destroy};
    REQUIRE(client);
    ENetAddress address{};
    REQUIRE(enet_address_set_host_ip(&address, "127.0.0.1") == 0);
    address.port = port;
    ENetPeer* const peer = enet_host_connect(client.get(), &address, Network::RoomChannelCount, 0);
    REQUIRE(peer);
    REQUIRE(PumpUntil(client.get(), [&] { return peer->state == ENET_PEER_STATE_CONNECTED; }));

    // The packets are reliable and in order, so the room has read the empty one when it takes the
    // next
    Send(peer, {});
    Send(peer, JoinRequest("first"));
    CHECK(PumpUntil(client.get(), [&] { return room->GetRoomMemberList().size() == 1; }));
    Send(peer, {});
    CHECK(PumpUntil(client.get(), [&] { return enet_peer_has_outgoing_commands(peer) == 0; }));

    const auto member = Network::GetRoomMember().lock();
    member->Join("second", "127.0.0.1", port, 0, Network::NoPreferredIP, "", "");
    CHECK(WaitUntil([&] { return member->GetState() == Network::RoomMember::State::Joined; }));
    CHECK(room->GetRoomMemberList().size() == 2);
    member->Leave();
}

TEST_CASE("A room member ignores packets without data", "[network][room]") {
    const NetworkScope network;
    const Host host = LocalHost();
    std::atomic<bool> hosting{true};
    std::thread room{[&] {
        while (hosting) {
            ENetEvent event{};
            if (enet_host_service(host.get(), &event, 5) <= 0 ||
                event.type != ENET_EVENT_TYPE_RECEIVE) {
                continue;
            }
            const bool join =
                event.packet->dataLength != 0 && event.packet->data[0] == Network::IdJoinRequest;
            enet_packet_destroy(event.packet);
            if (join) {
                Network::Packet joined;
                joined.Write(static_cast<u8>(Network::IdJoinSuccess));
                joined.Write(Network::IPv4Address{192, 168, 0, 2});
                const auto send = [&](const Network::Packet& packet) {
                    enet_peer_send(event.peer, 0,
                                   enet_packet_create(packet.GetData(), packet.GetDataSize(),
                                                      ENET_PACKET_FLAG_RELIABLE));
                };
                send({});
                send(joined);
                send({});
                send(ChatFromRoom("still here"));
            }
        }
    }};

    const auto member = Network::GetRoomMember().lock();
    std::atomic<bool> chatted{};
    const auto handle = member->BindOnChatMessageReceived(
        [&](const Network::ChatEntry& chat) { chatted = chat.message == "still here"; });
    member->Join("player", "127.0.0.1", host->address.port, 0, Network::NoPreferredIP, "", "");
    CHECK(WaitUntil([&] { return chatted.load(); }));
    CHECK(member->GetState() == Network::RoomMember::State::Joined);
    member->Leave();
    member->Unbind(handle);
    hosting = false;
    room.join();
}
