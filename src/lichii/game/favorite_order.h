// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

namespace Lichii {

/// The "Favorites first" rule for two games: a favorite sorts before a game that is not one.
/// Returns nothing when both or neither are favorites, so the caller falls back to the name.
constexpr std::optional<bool> FavoritesFirstOrder(bool lhs_favorite, bool rhs_favorite) {
    if (lhs_favorite == rhs_favorite) {
        return std::nullopt;
    }
    return lhs_favorite;
}

} // namespace Lichii
