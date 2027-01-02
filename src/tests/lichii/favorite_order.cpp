// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "lichii/game/favorite_order.h"

TEST_CASE("Favorites first order", "[lichii]") {
    using Lichii::FavoritesFirstOrder;
    CHECK(FavoritesFirstOrder(true, false) == std::optional<bool>{true});
    CHECK(FavoritesFirstOrder(false, true) == std::optional<bool>{false});
    CHECK_FALSE(FavoritesFirstOrder(true, true).has_value());
    CHECK_FALSE(FavoritesFirstOrder(false, false).has_value());
}
