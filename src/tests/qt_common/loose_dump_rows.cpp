// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <set>
#include <string>
#include <catch2/catch_test_macros.hpp>

#include "qt_common/game_list/loose_dump_rows.h"

namespace fs = std::filesystem;
using QtCommon::GameList::IsLooseDumpStorageLevel;
using QtCommon::GameList::LooseDumpGameDirKey;
using QtCommon::GameList::LooseDumpRowVisible;
using QtCommon::GameList::PlaceLooseDump;

TEST_CASE("Loose dump placement walks the storage levels", "[qt_common]") {
    const auto base = PlaceLooseDump(fs::path("/games/DKB/base/exefs/main"));
    CHECK_FALSE(base.is_update);
    CHECK(base.game_dir == fs::path("/games/DKB"));

    const auto update = PlaceLooseDump(fs::path("/games/DKB/updates/458752/exefs/main"));
    CHECK(update.is_update);
    CHECK(update.game_dir == fs::path("/games/DKB"));

    const auto plain = PlaceLooseDump(fs::path("/games/DKB/exefs/main"));
    CHECK_FALSE(plain.is_update);
    CHECK(plain.game_dir == fs::path("/games/DKB"));

    const auto bare_main = PlaceLooseDump(fs::path("/games/DKB/updates/458752/main"));
    CHECK(bare_main.is_update);
    CHECK(bare_main.game_dir == fs::path("/games/DKB"));

    const auto singular = PlaceLooseDump(fs::path("/games/DKB/update/exefs/main"));
    CHECK(singular.is_update);
    CHECK(singular.game_dir == fs::path("/games/DKB"));

    // Storage-level names match case-insensitively.
    const auto upper = PlaceLooseDump(fs::path("/games/DKB/Updates/ABCDEF/exefs/main"));
    CHECK(upper.is_update);
    CHECK(upper.game_dir == fs::path("/games/DKB"));
    const auto big_base = PlaceLooseDump(fs::path("/games/DKB/BASE/exefs/main"));
    CHECK_FALSE(big_base.is_update);
    CHECK(big_base.game_dir == fs::path("/games/DKB"));

    // A bare title-id level is walked but is not an update.
    const auto hex_only = PlaceLooseDump(fs::path("/games/DKB/458752/exefs/main"));
    CHECK_FALSE(hex_only.is_update);
    CHECK(hex_only.game_dir == fs::path("/games/DKB"));
}

TEST_CASE("Loose dump storage-level names", "[qt_common]") {
    CHECK(IsLooseDumpStorageLevel("base"));
    CHECK(IsLooseDumpStorageLevel("update"));
    CHECK(IsLooseDumpStorageLevel("Updates"));
    CHECK(IsLooseDumpStorageLevel("458752"));
    CHECK(IsLooseDumpStorageLevel("deadbeef"));
    CHECK_FALSE(IsLooseDumpStorageLevel("DKB ROM"));
    CHECK_FALSE(IsLooseDumpStorageLevel("exefs"));
    CHECK_FALSE(IsLooseDumpStorageLevel(""));
}

TEST_CASE("An update row hides only behind a base row of the same game", "[qt_common]") {
    const auto update = PlaceLooseDump(fs::path("/games/DKB/updates/458752/exefs/main"));
    const auto base = PlaceLooseDump(fs::path("/games/DKB/base/exefs/main"));

    // Base deleted: the update-only folder keeps its row, the game must not vanish.
    CHECK(LooseDumpRowVisible(update, {}));

    // Base present: the update row folds away.
    CHECK_FALSE(LooseDumpRowVisible(update, {LooseDumpGameDirKey(base.game_dir)}));

    // Base rows are always listed.
    CHECK(LooseDumpRowVisible(base, {}));
    CHECK(LooseDumpRowVisible(base, {LooseDumpGameDirKey(base.game_dir)}));

    // A different game's base row hides nothing here.
    CHECK(LooseDumpRowVisible(update, {std::string("/games/PPP")}));
}

TEST_CASE("Hexadecimal game folder names stay inside the walk", "[qt_common]") {
    // /games/AAA/base and /games/BEEF/updates/... are different games: an
    // explicit base/update(s) marker ends the walk at the game folder.
    const auto hex_base = PlaceLooseDump(fs::path("/games/AAA/base/exefs/main"));
    CHECK((!hex_base.is_update && hex_base.game_dir == fs::path("/games/AAA")));

    const auto hex_update = PlaceLooseDump(fs::path("/games/BEEF/updates/458752/exefs/main"));
    CHECK((hex_update.is_update && hex_update.game_dir == fs::path("/games/BEEF")));

    // The unrelated base must not suppress this game's update row...
    CHECK(LooseDumpRowVisible(hex_update, {LooseDumpGameDirKey(hex_base.game_dir)}));
    // ...while its own base still does.
    CHECK_FALSE(LooseDumpRowVisible(hex_update, {LooseDumpGameDirKey(hex_update.game_dir)}));

    // A title-id-named game folder with an explicit marker keeps its folder.
    const auto tid = PlaceLooseDump(fs::path("/games/01007EF00011E000/base/exefs/main"));
    CHECK((!tid.is_update && tid.game_dir == fs::path("/games/01007EF00011E000")));

    // Without an explicit marker a bare hex level still reads as a version folder.
    const auto version_only = PlaceLooseDump(fs::path("/games/DKB/458752/exefs/main"));
    CHECK((!version_only.is_update && version_only.game_dir == fs::path("/games/DKB")));
}
