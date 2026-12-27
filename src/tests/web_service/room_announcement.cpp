// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/httplib.h"
#include "web_service/announce_room_json.h"

TEST_CASE("A room is announced when a text is not UTF-8", "[web_service]") {
    // A service on this machine that keeps what it is sent
    httplib::Server server;
    std::mutex mutex;
    std::vector<std::string> bodies;
    server.Post("/jwt/internal", [](const httplib::Request&, httplib::Response& response) {
        response.set_content("jwt", "text/html");
    });
    server.Post("/lobby.*", [&](const httplib::Request& request, httplib::Response& response) {
        std::scoped_lock lock{mutex};
        bodies.push_back(request.body);
        response.set_content(R"({"id": "1", "externalGuid": "uid", "address": "127.0.0.1",
            "name": "room", "owner": "host", "port": 1, "preferredGameName": "game",
            "preferredGameId": 1, "maxPlayers": 4, "netVersion": 1, "hasPassword": false})",
                             "application/json");
    });
    const std::string url{fmt::format("http://127.0.0.1:{}", server.bind_to_any_port("127.0.0.1"))};
    std::thread thread{[&] { server.listen_after_bind(); }};
    server.wait_until_ready();

    const std::string text{"game \xFF"};
    const auto prepare = [&](WebService::RoomJson& room) {
        room.SetRoomInformation(text, text, 1, 4, 1, false, {.name = text, .id = 1});
        room.ClearPlayers();
        AnnounceMultiplayerRoom::Member player{};
        player.nickname = "player";
        player.game.name = text;
        room.AddPlayer(player);
    };
    WebService::RoomJson room{url, "announcement-user", "token"};
    prepare(room);
    CHECK_NOTHROW(room.Register());
    prepare(room);
    CHECK_NOTHROW(room.Update());
    server.stop();
    thread.join();

    REQUIRE(bodies.size() == 2);
    const std::string replaced{"game \xEF\xBF\xBD"};
    for (const auto& body : bodies) {
        const auto json = nlohmann::json::parse(body);
        REQUIRE(json.at("players").size() == 1);
        CHECK(json.at("players")[0].at("nickname") == "player");
        CHECK(json.at("players")[0].at("gameName") == replaced);
    }
    const auto registered = nlohmann::json::parse(bodies[0]);
    CHECK(registered.at("name") == replaced);
    CHECK(registered.at("description") == replaced);
    CHECK(registered.at("preferredGameName") == replaced);
}
