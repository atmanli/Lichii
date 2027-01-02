// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <QRegularExpression>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QStringList>

#include "qt_common/game_list/game_list_p.h"

namespace Lichii {

enum class LibraryPlatform { All, Switch2, Switch1 };
enum class LibrarySort { Recent, Name, PlayTime, Size, FavoritesFirst };

inline LibraryPlatform PlatformOf(const QModelIndex& game) {
    if (game.data(GameListItemPath::ProgramIdRole).toULongLong() == 0) {
        return LibraryPlatform::All;
    }
    return game.data(GameListItemPath::Switch2Role).toBool() ? LibraryPlatform::Switch2
                                                             : LibraryPlatform::Switch1;
}

inline void CopyLibraryGames(QStandardItemModel& destination, const QStandardItemModel& library) {
    destination.clear();
    const auto copy = [&](const auto& visit, const QStandardItem* parent) -> void {
        for (int i = 0; i < parent->rowCount(); ++i) {
            const auto* item = parent->child(i);
            const auto type = item->data(GameListItem::TypeRole).value<GameListItemType>();
            if (type == GameListItemType::Game) {
                destination.appendRow(item->clone());
            } else if (type != GameListItemType::Favorites) {
                visit(visit, item);
            }
        }
    };
    copy(copy, library.invisibleRootItem());
}

inline bool ContainsAllWords(const QString& haystack, const QString& userinput) {
    const QStringList userinput_split = userinput.split(QLatin1Char{' '}, Qt::SkipEmptyParts);
    return std::all_of(userinput_split.begin(), userinput_split.end(),
                       [&haystack](const QString& s) { return haystack.contains(s); });
}

inline bool FilterMatches(const QString& filter, const QStandardItem* item) {
    if (filter.isEmpty())
        return true;

    auto const sluggify = [](const QString& s) {
        QString o(s.normalized(QString::NormalizationForm_D).toLower());
        return o.replace(QRegularExpression(QStringLiteral("[^a-z0-9\\s]")), QStringLiteral(""));
    };

    // Digits stay, so a numeric title such as "2048" is still found by name.
    const auto norm_filter = sluggify(filter).trimmed();
    // Compare the program id with the raw query, and only when all of it is hexadecimal, so a name
    // like "mario" never matches ids.
    const auto id_filter = filter.trimmed().toLower();
    static const QRegularExpression hex_only(QStringLiteral("\\A[0-9a-f]+\\z"));
    const auto program_id = item->data(GameListItemPath::ProgramIdRole).toULongLong();
    const QString file_path = sluggify(item->data(GameListItemPath::FullPathRole).toString());
    const QString file_title = sluggify(item->data(GameListItemPath::TitleRole).toString());
    const QString file_program_id = QStringLiteral("%1").arg(program_id, 16, 16, QLatin1Char{'0'});
    const QString file_name = sluggify(file_path.mid(file_path.lastIndexOf(QLatin1Char{'/'}) + 1) +
                                       QLatin1Char{' '} + file_title);
    const bool name_matches = !norm_filter.isEmpty() && (ContainsAllWords(file_name, norm_filter) ||
                                                         ContainsAllWords(file_title, norm_filter));
    const bool id_matches = program_id != 0 && hex_only.match(id_filter).hasMatch() &&
                            file_program_id.contains(id_filter);
    return name_matches || id_matches;
}

} // namespace Lichii
