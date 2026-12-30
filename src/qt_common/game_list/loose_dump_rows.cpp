// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cctype>

#include "qt_common/game_list/loose_dump_rows.h"

namespace QtCommon::GameList {
namespace {

// Explicit UTF-8 text of a path component. path::string() is the ANSI code page on Windows,
// so a non-ASCII folder name would not round-trip there.
std::string Utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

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
    if (EqualsIgnoreCase(Utf8(dir.filename()), "exefs")) {
        dir = dir.parent_path();
    }
    // An explicit base/update(s) marker ends the walk: its parent is the game
    // folder. Bare hexadecimal levels are ascended only while looking for that
    // marker; without one the hex-looking name is the game folder itself (a
    // title-id folder, BEEF, Cafe), so stop at the topmost hex level instead of
    // climbing into its parent.
    std::filesystem::path hex_top;
    while (IsLooseDumpStorageLevel(Utf8(dir.filename()))) {
        const std::string name = Utf8(dir.filename());
        const bool is_base = EqualsIgnoreCase(name, "base");
        if (is_base || EqualsIgnoreCase(name, "update") || EqualsIgnoreCase(name, "updates")) {
            out.is_update = !is_base;
            const std::filesystem::path up = dir.parent_path();
            out.game_dir = up == dir ? dir : up;
            return out;
        }
        hex_top = dir;
        const std::filesystem::path up = dir.parent_path();
        if (up == dir) {
            break;
        }
        dir = up;
    }
    out.game_dir = hex_top.empty() ? dir : hex_top;
    return out;
}

std::string LooseDumpGameDirKey(const std::filesystem::path& game_dir) {
    const std::u8string text = game_dir.lexically_normal().generic_u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

bool LooseDumpRowVisible(const LooseDumpPlacement& placement,
                         const std::set<std::string>& base_game_dirs) {
    return !placement.is_update ||
           !base_game_dirs.contains(LooseDumpGameDirKey(placement.game_dir));
}

} // namespace QtCommon::GameList
