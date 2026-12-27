// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#include <jwt/jwt.hpp>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include "common/httplib.h"
#include "network/network.h"
#include "network/room.h"
#include "network/room_enet.h"
#include "network/room_member.h"
#include "web_service/verify_user_jwt.h"

namespace {

using namespace std::chrono_literals;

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

std::string Pem(EVP_PKEY* key, bool is_private) {
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio{BIO_new(BIO_s_mem()), &BIO_free};
    if (is_private) {
        PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr);
    } else {
        PEM_write_bio_PUBKEY(bio.get(), key);
    }
    char* data{};
    const auto size = BIO_get_mem_data(bio.get(), &data);
    return std::string(data, static_cast<std::size_t>(size));
}

std::string Encode(const std::string& bytes) {
    std::string text = jwt::base64_encode(bytes.data(), bytes.size());
    text.resize(jwt::base64_uri_encode(text.data(), text.size()));
    return text;
}

/// The token of a moderator, with some fields of its header and payload replaced
std::string PlayerToken(const std::string& private_key, const nlohmann::json& header_changes,
                        const nlohmann::json& payload_changes) {
    nlohmann::json header{{"alg", "RS256"}, {"typ", "JWT"}};
    header.update(header_changes);
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    nlohmann::json payload{
        {"iss", "citra-core"},   {"aud", "external-uid"}, {"jti", "1"},
        {"iat", now - 60},       {"username", "player"},  {"displayName", "Player"},
        {"avatarUrl", "avatar"}, {"roles", {"moderator"}}};
    payload.update(payload_changes);

    const std::string signed_part{Encode(header.dump()) + '.' + Encode(payload.dump())};
    const auto signature = jwt::PEMSign<jwt::algo::RS256>::sign(private_key, signed_part);
    REQUIRE(!signature.second);
    return signed_part + '.' + Encode(signature.first);
}

} // Anonymous namespace

TEST_CASE("A room lets players in unverified when their token is malformed", "[network][room]") {
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{EVP_RSA_gen(2048),
                                                                  &EVP_PKEY_free};
    REQUIRE(key);
    const std::string private_key{Pem(key.get(), true)};
    const std::string public_key{Pem(key.get(), false)};

    httplib::Server server;
    server.Get("/jwt/external/key.pem", [&](const httplib::Request&, httplib::Response& response) {
        response.set_content(public_key, "text/plain");
    });
    const std::string url{fmt::format("http://127.0.0.1:{}", server.bind_to_any_port("127.0.0.1"))};
    std::thread thread{[&] { server.listen_after_bind(); }};
    server.wait_until_ready();
    auto verify = std::make_unique<WebService::VerifyUserJWT>(url);
    server.stop();
    thread.join();

    const NetworkScope network;
    ENetAddress address{};
    enet_address_set_host_ip(&address, "127.0.0.1");
    ENetHost* const free_port = Network::CreateRoomHost(&address, 1);
    REQUIRE(free_port);
    const u16 port = free_port->address.port;
    enet_host_destroy(free_port);
    const auto room = Network::GetRoom().lock();
    REQUIRE(room->Create("room", "", "127.0.0.1", port, "", 4, "host", {}, std::move(verify), {}));
    room->SetVerifyUID("uid");

    // The account of a player who joins with the token
    const auto username = [&](const std::string& token) {
        const auto member = Network::GetRoomMember().lock();
        member->Join("tester", "127.0.0.1", port, 0, Network::NoPreferredIP, "", token);
        const auto joined = [&] {
            const auto state = member->GetState();
            return state == Network::RoomMember::State::Joined ||
                   state == Network::RoomMember::State::Moderator;
        };
        CHECK(WaitUntil(joined));
        const auto members = room->GetRoomMemberList();
        const bool moderator = member->GetState() == Network::RoomMember::State::Moderator;
        member->Leave();
        CHECK(WaitUntil([&] { return room->GetRoomMemberList().empty(); }));
        REQUIRE(members.size() == 1);
        // All of the account or none of it
        CHECK(moderator == !members[0].username.empty());
        CHECK(members[0].avatar_url.empty() == members[0].username.empty());
        return members[0].username;
    };

    const auto same = nlohmann::json::object();
    const std::string good{PlayerToken(private_key, same, same)};
    CHECK(username(good) == "player");

    // Many levels, which the library copies one inside another
    constexpr std::size_t levels = 300'000;
    const std::string nested{Encode(R"({"alg":"RS256","x":)" + std::string(levels, '[') +
                                    std::string(levels, ']') + '}') +
                             ".e30.AA"};

    const std::vector<std::pair<const char*, std::string>> malformed{
        {"no token", ""},
        {"not a token", "a.b.c"},
        // Only UBSan notices this one without the check: it is about a read out of bounds
        {"not ASCII", "\xC3\xB1" + good},
        {"many levels", nested},
        {"algorithm", PlayerToken(private_key, {{"alg", 1}}, same)},
        {"type", PlayerToken(private_key, {{"typ", 1}}, same)},
        {"user name", PlayerToken(private_key, same, {{"username", 1}})},
        {"display name", PlayerToken(private_key, same, {{"displayName", 1}})},
        {"avatar", PlayerToken(private_key, same, {{"avatarUrl", 1}})},
        {"roles", PlayerToken(private_key, same, {{"roles", "moderator"}})},
        {"one role", PlayerToken(private_key, same, {{"roles", {"moderator", 1}}})},
    };
    for (const auto& [name, token] : malformed) {
        INFO(name);
        CHECK(username(token).empty());
    }
    CHECK(username(good) == "player");
}
