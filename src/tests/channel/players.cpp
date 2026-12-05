// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "lichii/channel/players.h"

namespace {
struct FakePlayer {
    bool connected;
    std::string profile;
};

std::array<FakePlayer, 10> MakePlayers() {
    return {{{true, "pro"},
             {true, "dualsense"},
             {false, "xbox"},
             {true, "joycon"},
             {false, ""},
             {false, ""},
             {false, ""},
             {false, ""},
             {false, "handheld"},
             {false, "other"}}};
}
} // namespace

TEST_CASE("Swapping players moves the whole record", "[channel][players]") {
    auto players = MakePlayers();
    REQUIRE(Channel::Players::Swap(players, 0, 3));
    REQUIRE(players[0].profile == "joycon");
    REQUIRE(players[3].profile == "pro");
    REQUIRE(players[0].connected);
    REQUIRE(players[3].connected);
    // Swapping into an empty slot moves the connection with it.
    REQUIRE(Channel::Players::Swap(players, 1, 2));
    REQUIRE_FALSE(players[1].connected);
    REQUIRE(players[2].connected);
    REQUIRE(players[2].profile == "dualsense");
}

TEST_CASE("Swaps stay within the eight players", "[channel][players]") {
    auto players = MakePlayers();
    REQUIRE_FALSE(Channel::Players::Swap(players, 0, 8)); // handheld is not a player slot
    REQUIRE_FALSE(Channel::Players::Swap(players, -1, 2));
    REQUIRE_FALSE(Channel::Players::Swap(players, 2, 2));
    REQUIRE(players[8].profile == "handheld");
    REQUIRE(Channel::Players::Shift(players, 0, -1) == 0); // already first
    REQUIRE(Channel::Players::Shift(players, 0, +1) == 1);
    REQUIRE(players[1].profile == "pro");
    REQUIRE(Channel::Players::Shift(players, 7, +1) == 7); // already last
}

TEST_CASE("Disconnect and first free slot", "[channel][players]") {
    auto players = MakePlayers();
    REQUIRE(Channel::Players::FirstFreeSlot(players) == 2);
    REQUIRE(Channel::Players::Disconnect(players, 1));
    REQUIRE_FALSE(Channel::Players::Disconnect(players, 1)); // already off
    REQUIRE(Channel::Players::FirstFreeSlot(players) == 1);
    for (auto& p : players) {
        p.connected = true;
    }
    REQUIRE(Channel::Players::FirstFreeSlot(players) == -1);
}
