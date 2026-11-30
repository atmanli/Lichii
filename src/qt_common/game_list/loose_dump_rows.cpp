// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include "qt_common/game_list/loose_dump_rows.h"

namespace QtCommon::GameList {
namespace {

std::string LowerAscii(std::string name) {
    std::ranges::transform(name, name.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return name;
}

bool EqualsIgnoreCase(const std::string& a, std::string_view b) {
    return LowerAscii(a) == b;
}

} // namespace

bool IsLooseDumpStorageLevel(const std::string& name) {
    const std::string lower = LowerAscii(name);
    if (lower == "base" || lower == "update" || lower == "updates") {
        return true;
    }
    return !lower.empty() && std::ranges::all_of(lower, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

LooseDumpPlacement PlaceLooseDump(const std::filesystem::path& main_file) {
    LooseDumpPlacement out;
    std::filesystem::path dir = main_file.parent_path();
    if (EqualsIgnoreCase(dir.filename().string(), "exefs")) {
        dir = dir.parent_path();
    }
    // An explicit base/update(s) marker ends the walk: its parent is the game
    // folder. Without a marker, bare hexadecimal levels (version folders, a
    // title-id level) are still storage levels, so keep ascending.
    while (IsLooseDumpStorageLevel(dir.filename().string())) {
        const std::string name = dir.filename().string();
        const bool is_base = EqualsIgnoreCase(name, "base");
        if (is_base || EqualsIgnoreCase(name, "update") || EqualsIgnoreCase(name, "updates")) {
            out.is_update = !is_base;
            const std::filesystem::path up = dir.parent_path();
            dir = up == dir ? dir : up;
            break;
        }
        const std::filesystem::path up = dir.parent_path();
        if (up == dir) {
            break;
        }
        dir = up;
    }
    out.game_dir = dir;
    return out;
}

std::string LooseDumpGameDirKey(const std::filesystem::path& game_dir) {
    return game_dir.lexically_normal().generic_string();
}

bool LooseDumpRowVisible(const LooseDumpPlacement& placement,
                         const std::set<std::string>& base_game_dirs) {
    return !placement.is_update ||
           !base_game_dirs.contains(LooseDumpGameDirKey(placement.game_dir));
}

} // namespace QtCommon::GameList
