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

    // A bare hex level without a marker reads as the game folder itself, not a version
    // folder: /games/DKB/458752 is a game named 458752, and its updates would live under
    // /games/DKB/458752/updates/...
    const auto hex_only = PlaceLooseDump(fs::path("/games/DKB/458752/exefs/main"));
    CHECK_FALSE(hex_only.is_update);
    CHECK(hex_only.game_dir == fs::path("/games/DKB/458752"));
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

    // A marker-less hex game folder is the game folder, so it shares a key with its own
    // updates folder, and a title-id-named folder works the same way.
    const auto beef_base = PlaceLooseDump(fs::path("/games/BEEF/exefs/main"));
    CHECK((!beef_base.is_update && beef_base.game_dir == fs::path("/games/BEEF")));
    CHECK(LooseDumpGameDirKey(beef_base.game_dir) == LooseDumpGameDirKey(hex_update.game_dir));
    CHECK_FALSE(LooseDumpRowVisible(hex_update, {LooseDumpGameDirKey(beef_base.game_dir)}));

    const auto tid_plain = PlaceLooseDump(fs::path("/games/01007EF00011E000/exefs/main"));
    CHECK((!tid_plain.is_update && tid_plain.game_dir == fs::path("/games/01007EF00011E000")));

    // A root-level update hides only behind a root-level base, never behind a hex-named
    // game's base in a sibling folder.
    const auto root_update = PlaceLooseDump(fs::path("/games/updates/458752/exefs/main"));
    CHECK((root_update.is_update && root_update.game_dir == fs::path("/games")));
    CHECK(LooseDumpRowVisible(root_update, {LooseDumpGameDirKey(beef_base.game_dir)}));
}

TEST_CASE("Non-ASCII game folders place and key as UTF-8", "[qt_common]") {
    // Built from UTF-8 literals so the case holds on Windows, where path::string() is the
    // ANSI code page and would not round-trip these names.
    const fs::path game(u8"/games/\u30bc\u30eb\u30c0 caf\u00e9");
    const auto update = PlaceLooseDump(game / u8"updates" / u8"458752" / u8"exefs" / u8"main");
    CHECK(update.is_update);
    CHECK((update.game_dir == game));

    const auto base = PlaceLooseDump(game / u8"base" / u8"exefs" / u8"main");
    CHECK_FALSE(base.is_update);
    CHECK((base.game_dir == game));

    const std::string key = LooseDumpGameDirKey(update.game_dir);
    CHECK((key == LooseDumpGameDirKey(base.game_dir)));
    CHECK((key == "/games/\xe3\x82\xbc\xe3\x83\xab\xe3\x83\x80 caf\xc3\xa9"));

    // A non-ASCII storage-level folder name must not be mistaken for a marker.
    const auto odd = PlaceLooseDump(game / u8"Updat\u00e9s" / u8"exefs" / u8"main");
    CHECK_FALSE(odd.is_update);

    const std::set<std::string> bases{key};
    CHECK_FALSE(LooseDumpRowVisible(update, bases));
    CHECK(LooseDumpRowVisible(base, bases));
}

TEST_CASE("Layouts outside the PackDump shape are not folded", "[qt_common]") {
    // updates nested inside base/ keys to <game>/base, not <game>, so it never hides behind
    // the base row: a duplicate row at worst, never a hidden one.
    const auto nested = PlaceLooseDump(fs::path("/games/DKB/base/updates/123/exefs/main"));
    CHECK(nested.is_update);
    CHECK((nested.game_dir == fs::path("/games/DKB/base")));
    const auto base = PlaceLooseDump(fs::path("/games/DKB/base/exefs/main"));
    const std::set<std::string> bases{LooseDumpGameDirKey(base.game_dir)};
    CHECK(LooseDumpRowVisible(nested, bases));

    // An extra program1/ level under an update is not a storage level, so the row is not an
    // update row and is always listed.
    const auto multi = PlaceLooseDump(fs::path("/games/DKB/updates/123/program1/exefs/main"));
    CHECK_FALSE(multi.is_update);
    CHECK(LooseDumpRowVisible(multi, bases));
}
