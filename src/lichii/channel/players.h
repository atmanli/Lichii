// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>

// Player slot rules of the Controllers page, over any array of player records with a
// `connected` flag (Settings::PlayerInput in the app, a small struct in tests).
namespace Channel::Players {

inline constexpr int MaxPlayers = 8;

// Swaps two players' whole records (profile, mapping, controller type and connection), which
// moves a controller to another player number. Returns false and changes nothing for a bad index.
template <typename Player, std::size_t N>
constexpr bool Swap(std::array<Player, N>& players, int a, int b) {
    const int limit = std::min<int>(MaxPlayers, static_cast<int>(N));
    if (a < 0 || b < 0 || a >= limit || b >= limit || a == b) {
        return false;
    }
    std::swap(players[static_cast<std::size_t>(a)], players[static_cast<std::size_t>(b)]);
    return true;
}

// Moves player `from` one step left (-1) or right (+1); the neighbour takes its place.
template <typename Player, std::size_t N>
constexpr int Shift(std::array<Player, N>& players, int from, int direction) {
    const int to = from + (direction < 0 ? -1 : 1);
    return Swap(players, from, to) ? to : from;
}

// Disconnects a player. Player 1 may be disconnected too; the game then sees no controller until
// one is connected again.
template <typename Player, std::size_t N>
constexpr bool Disconnect(std::array<Player, N>& players, int index) {
    if (index < 0 || index >= std::min<int>(MaxPlayers, static_cast<int>(N)) ||
        !players[static_cast<std::size_t>(index)].connected) {
        return false;
    }
    players[static_cast<std::size_t>(index)].connected = false;
    return true;
}

// The first player slot without a controller, where a newly seen controller is offered; -1 if
// all eight are taken.
template <typename Player, std::size_t N>
constexpr int FirstFreeSlot(const std::array<Player, N>& players) {
    const int limit = std::min<int>(MaxPlayers, static_cast<int>(N));
    for (int i = 0; i < limit; ++i) {
        if (!players[static_cast<std::size_t>(i)].connected) {
            return i;
        }
    }
    return -1;
}

} // namespace Channel::Players
