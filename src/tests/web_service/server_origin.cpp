// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/httplib.h"
#include "web_service/web_backend.h"
#include "web_service/web_result.h"

namespace WebService {
namespace {

/// A web service on this machine that speaks plain HTTP and counts the requests it understands.
struct PlainServer {
    PlainServer() {
        server.set_read_timeout(1);
        server.Post("/jwt/internal",
                    [this](const httplib::Request& request, httplib::Response& response) {
                        ++requests;
                        username = request.get_header_value("x-username");
                        response.set_content("a-jwt", "text/html");
                    });
        server.Post("/lobby", [this](const httplib::Request& request, httplib::Response& response) {
            ++requests;
            authorization = request.get_header_value("Authorization");
            response.set_content("{}", "application/json");
        });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::jthread{[this] { server.listen_after_bind(); }};
        server.wait_until_ready();
    }
    ~PlainServer() {
        server.stop();
    }

    httplib::Server server;
    int port{};
    std::atomic<int> requests{};
    std::string username;
    std::string authorization;
    std::jthread thread;
};

} // Anonymous namespace

TEST_CASE("ServerOrigin: an address without a scheme uses https", "[web_service]") {
    CHECK(ServerOrigin("api.example.com") == "https://api.example.com");
    CHECK(ServerOrigin("api.example.com/") == "https://api.example.com");
    CHECK(ServerOrigin("api.example.com:8443") == "https://api.example.com:8443");
    CHECK(ServerOrigin("localhost:8080/") == "https://localhost:8080");
    CHECK(ServerOrigin("//api.example.com") == "https://api.example.com");
    CHECK(ServerOrigin("[::1]") == "https://[::1]");
    CHECK(ServerOrigin("[::1]:8443") == "https://[::1]:8443");
}

TEST_CASE("ServerOrigin: a written scheme stays", "[web_service]") {
    CHECK(ServerOrigin("https://api.example.com") == "https://api.example.com");
    CHECK(ServerOrigin("https://api.example.com:8443/") == "https://api.example.com:8443");
    CHECK(ServerOrigin("http://127.0.0.1:3000") == "http://127.0.0.1:3000");
    CHECK(ServerOrigin("http://[::1]:3000/") == "http://[::1]:3000");
    // httplib only takes a scheme in lowercase
    CHECK(ServerOrigin("HTTPS://api.example.com") == "https://api.example.com");
}

TEST_CASE("ServerOrigin: an address with no HTTP server is empty", "[web_service]") {
    CHECK(ServerOrigin("").empty());
    CHECK(ServerOrigin("/").empty());
    CHECK(ServerOrigin("https://").empty());
    CHECK(ServerOrigin("://api.example.com").empty());
    CHECK(ServerOrigin("ftp://api.example.com").empty());
}

TEST_CASE("Client: an address that names no server is an invalid URL", "[web_service]") {
    for (const char* const address :
         {"", "ftp://127.0.0.1", "127.0.0.1:port", "https://[::1]:99999", ":8443", "::1", "[::1"}) {
        CAPTURE(address);
        Client client{address, "", ""};
        CHECK(client.GetJson("/lobby", true).result_code == WebResult::Code::InvalidURL);
        CHECK(client.GetJson("/lobby", true).result_code == WebResult::Code::InvalidURL);
    }
}

TEST_CASE("Client: the account goes unencrypted only to an http address", "[web_service]") {
    PlainServer server;
    SECTION("http written by the user") {
        Client client{fmt::format("http://127.0.0.1:{}", server.port), "plain-user", "token"};
        CHECK(client.PostJson("/lobby", "{}", false).result_code == WebResult::Code::Success);
        CHECK(server.requests == 2);
        CHECK(server.username == "plain-user");
        CHECK(server.authorization == "Bearer a-jwt");
    }
    SECTION("no scheme") {
        // The server doesn't speak TLS: the request fails instead of going out in the clear.
        Client client{fmt::format("127.0.0.1:{}", server.port), "tls-user", "token"};
        CHECK(client.PostJson("/lobby", "{}", false).result_code != WebResult::Code::Success);
        CHECK(server.requests == 0);
    }
}

} // namespace WebService
