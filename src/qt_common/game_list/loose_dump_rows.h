// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <set>
#include <string>

namespace QtCommon::GameList {

// Where a loose ExeFS dump sits: the game folder its row belongs to (the level above any
// base/ or updates/<title id> storage folders) and whether it is an update dump.
struct LooseDumpPlacement {
    std::filesystem::path game_dir;
    bool is_update = false;
};

// base, update, updates, or a title-id-looking hex name (case-insensitive).
bool IsLooseDumpStorageLevel(const std::string& name);

// Analyze a loose dump's `main` path (<game>/exefs/main, <game>/base/exefs/main,
// <game>/updates/<title id>/exefs/main, or the same without the exefs level).
LooseDumpPlacement PlaceLooseDump(const std::filesystem::path& main_file);

// The stable key PlaceLooseDump results are compared by.
std::string LooseDumpGameDirKey(const std::filesystem::path& game_dir);

// An update dump keeps its row only when no base row exists for the same game folder, so a
// base-deleted game still shows. Everything else is always listed.
bool LooseDumpRowVisible(const LooseDumpPlacement& placement,
                         const std::set<std::string>& base_game_dirs);

} // namespace QtCommon::GameList
