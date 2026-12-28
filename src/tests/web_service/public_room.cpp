// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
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
#include "network/announce_multiplayer_session.h"
#include "network/network.h"
#include "web_service/verify_user_jwt.h"

namespace {

using namespace std::chrono_literals;
using WebService::WebResult;
using Code = WebResult::Code;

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

/// What a scripted service was asked. It outlives the session, which owns the backend.
struct Script {
    std::mutex mutex;
    std::vector<WebResult> registers; ///< Answers in order; the last one repeats
    std::vector<WebResult> updates;
    std::size_t registered{};
    std::size_t updated{};
    std::size_t deleted{};

    static WebResult Answer(const std::vector<WebResult>& answers, std::size_t index) {
        return answers[std::min(index, answers.size() - 1)];
    }
    std::size_t Registered() {
        std::scoped_lock lock{mutex};
        return registered;
    }
    std::size_t Updated() {
        std::scoped_lock lock{mutex};
        return updated;
    }
    std::size_t Deleted() {
        std::scoped_lock lock{mutex};
        return deleted;
    }
};

class ScriptedBackend final : public AnnounceMultiplayerRoom::Backend {
public:
    explicit ScriptedBackend(Script& script_) : script{script_} {}

    void SetRoomInformation(const std::string&, const std::string&, const u16, const u32, const u32,
                            const bool, const AnnounceMultiplayerRoom::GameInfo&) override {}
    void AddPlayer(const AnnounceMultiplayerRoom::Member&) override {}
    WebResult Update() override {
        std::scoped_lock lock{script.mutex};
        return Script::Answer(script.updates, script.updated++);
    }
    WebResult Register() override {
        std::scoped_lock lock{script.mutex};
        return Script::Answer(script.registers, script.registered++);
    }
    void ClearPlayers() override {}
    AnnounceMultiplayerRoom::RoomList GetRoomList() override {
        return {};
    }
    void Delete() override {
        std::scoped_lock lock{script.mutex};
        ++script.deleted;
    }

private:
    Script& script;
};

/// A room on this machine
struct OpenRoom {
    OpenRoom() {
        REQUIRE(Network::Init());
        REQUIRE(Network::GetRoom().lock()->Create("room", "", "127.0.0.1", 0, "", 4, "host", {},
                                                  nullptr, {}));
    }
    ~OpenRoom() {
        Network::Shutdown();
    }
};

const WebResult Success{Code::Success, "", "uid"};
const WebResult Down{Code::LibError, "Null response", ""};
const WebResult NoAccount{Code::CredentialsMissing, "Credentials needed", ""};
const WebResult NotFound{Code::HttpError, "404", ""};
const WebResult LoginNotFound{Code::HttpError, "Login failed: 404", ""};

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

std::string PlayerToken(const std::string& private_key) {
    using namespace jwt::params;
    jwt::jwt_object token{algorithm("RS256"), secret(private_key)};
    token.add_claim("iss", "citra-core");
    token.add_claim("aud", "external-uid");
    token.add_claim("jti", "1");
    token.add_claim("iat", std::chrono::system_clock::now() - 1min);
    token.add_claim("username", "player");
    return token.signature();
}

} // Anonymous namespace

TEST_CASE("A public room registers once the service is back", "[web_service]") {
    OpenRoom room;
    Script script{.registers = {Down, {Code::HttpError, "503", ""}, Success}, .updates = {Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 10ms};
    std::atomic<int> errors{};
    session.BindErrorCallback([&](const WebResult&) { ++errors; });
    session.Start();
    CHECK(WaitUntil([&] { return script.Updated() >= 2; }));
    session.Stop();
    CHECK(script.Registered() == 3);
    CHECK(errors == 2);
    CHECK(Network::GetRoom().lock()->GetVerifyUID() == "uid");
}

TEST_CASE("A public room without an account is not registered again", "[web_service]") {
    OpenRoom room;
    Script script{.registers = {NoAccount, Success}, .updates = {Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 5ms};
    session.Start();
    REQUIRE(WaitUntil([&] { return script.Registered() == 1; }));
    std::this_thread::sleep_for(200ms);
    CHECK(script.Registered() == 1);
    CHECK(script.Updated() == 0);
    // The thread ended by itself: stopping it must not stop the next one
    session.Stop();
    session.Start();
    CHECK(WaitUntil([&] { return script.Updated() >= 2; }));
    session.Stop();
}

TEST_CASE("A public room the service forgot registers again", "[web_service]") {
    OpenRoom room;
    // The errors of a proxy for a while: no reply takes the room out of the list for good
    Script script{.registers = {Success, NotFound, NotFound, Success},
                  .updates = {Success, NotFound, Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 10ms};
    REQUIRE(session.Register().result_code == Code::Success);
    session.Start();
    CHECK(WaitUntil([&] { return script.Updated() >= 4; }));
    session.Stop();
    CHECK(script.Registered() == 4);
}

TEST_CASE("A public room is not registered again when only the login fails", "[web_service]") {
    // The login's address wasn't found: that says nothing about the room
    OpenRoom room;
    Script script{.registers = {Success}, .updates = {Success, LoginNotFound, Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 10ms};
    std::atomic<int> errors{};
    session.BindErrorCallback([&](const WebResult&) { ++errors; });
    session.Start();
    CHECK(WaitUntil([&] { return script.Updated() >= 4; }));
    session.Stop();
    CHECK(script.Registered() == 1);
    CHECK(errors == 1);
}

TEST_CASE("A public room stays listed when the last one was stopped first", "[web_service]") {
    // As Android does: register, then start
    OpenRoom room;
    Script script{.registers = {Success}, .updates = {Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 1h};
    for (std::size_t rooms = 0; rooms < 2; ++rooms) {
        session.Stop();
        REQUIRE(session.Register().result_code == Code::Success);
        session.Start();
        CHECK(WaitUntil([&] { return script.Updated() == rooms + 1; }));
        // Only the rooms before this one
        CHECK(script.Deleted() == rooms);
    }
    CHECK(script.Registered() == 2);
}

TEST_CASE("Stopping a public room ends the wait for a retry", "[web_service]") {
    OpenRoom room;
    Script script{.registers = {Down}, .updates = {Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 1h};
    session.Start();
    REQUIRE(WaitUntil([&] { return script.Registered() == 1; }));
    const auto start = std::chrono::steady_clock::now();
    session.Stop();
    CHECK(std::chrono::steady_clock::now() - start < 5s);
}

TEST_CASE("Accounts are verified once the service gives its key", "[web_service]") {
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{EVP_RSA_gen(2048),
                                                                  &EVP_PKEY_free};
    REQUIRE(key);
    const std::string token{PlayerToken(Pem(key.get(), true))};
    const std::string public_key{Pem(key.get(), false)};

    httplib::Server server;
    std::atomic<int> requests{};
    std::atomic<int> status{404};
    std::atomic<bool> hang{};
    server.Get("/jwt/external/key.pem", [&](const httplib::Request&, httplib::Response& response) {
        ++requests;
        hang.wait(true);
        response.status = status;
        response.set_content(public_key, "text/plain");
    });
    const std::string url{fmt::format("http://127.0.0.1:{}", server.bind_to_any_port("127.0.0.1"))};
    std::jthread thread{[&] { server.listen_after_bind(); }};
    server.wait_until_ready();
    {
        // Closing the room ends the wait for a retry
        const auto start = std::chrono::steady_clock::now();
        {
            WebService::VerifyUserJWT verify{url, 1h};
        }
        CHECK(std::chrono::steady_clock::now() - start < 5s);
        CHECK(requests == 1);
    }
    {
        // And it doesn't wait for long when a retry gets no answer
        auto verify = std::make_unique<WebService::VerifyUserJWT>(url, 100ms);
        hang = true;
        CHECK(WaitUntil([&] { return requests >= 3; }));
        const auto start = std::chrono::steady_clock::now();
        verify.reset();
        CHECK(std::chrono::steady_clock::now() - start < 15s);
        hang = false;
        hang.notify_all();
    }
    const int before = requests;
    {
        WebService::VerifyUserJWT verify{url, 5ms};
        CHECK(verify.LoadUserData("uid", token).username.empty());
        CHECK(WaitUntil([&] { return requests >= before + 3; }));
        status = 503;
        CHECK(WaitUntil([&] { return requests >= before + 5; }));
        status = 200;
        CHECK(WaitUntil([&] { return verify.LoadUserData("uid", token).username == "player"; }));
        CHECK(verify.LoadUserData("another-uid", token).username.empty());
    }
    server.stop();
}
