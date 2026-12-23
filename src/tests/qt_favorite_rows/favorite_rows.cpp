// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QStandardItemModel>
#include <QTest>

#include "qt_common/game_list/game_list_p.h"

namespace {

QStandardItem* MakeGame(u64 program_id, const QString& title) {
    auto* game = new QStandardItem{title};
    game->setData(static_cast<int>(GameListItemType::Game), GameListItem::TypeRole);
    game->setData(QVariant::fromValue<quint64>(program_id), GameListItemPath::ProgramIdRole);
    return game;
}

QStandardItem* MakeFolder(int type = static_cast<int>(GameListItemType::CustomDir)) {
    auto* folder = new QStandardItem{QStringLiteral("folder")};
    folder->setData(type, GameListItem::TypeRole);
    return folder;
}

} // Anonymous namespace

class FavoriteRowsTest : public QObject {
    Q_OBJECT

private slots:
    // The flat list keeps games at the top level: exactly that row repaints.
    void FlatListFindsTheTopLevelGame() {
        QStandardItemModel model;
        model.appendRow(MakeGame(0x1000, QStringLiteral("Alpha")));
        model.appendRow(MakeGame(0x2000, QStringLiteral("Beta")));
        model.appendRow(MakeGame(0x3000, QStringLiteral("Gamma")));

        const QList<QModelIndex> rows = FavoriteGameRows(model, 0x2000);
        QCOMPARE(rows.size(), 1);
        QCOMPARE(rows.first().row(), 1);
        QVERIFY(!rows.first().parent().isValid());
    }

    // The tree keeps one copy under its folder and one under Favorites; both
    // show the badge, so both must repaint.
    void TreeFindsTheFolderAndFavoritesCopies() {
        QStandardItemModel model;
        auto* favorites = MakeFolder(static_cast<int>(GameListItemType::Favorites));
        auto* folder = MakeFolder();
        auto* other = MakeFolder();
        favorites->appendRow(MakeGame(0x2000, QStringLiteral("Beta")));
        folder->appendRow(MakeGame(0x2000, QStringLiteral("Beta")));
        folder->appendRow(MakeGame(0x3000, QStringLiteral("Gamma")));
        other->appendRow(MakeGame(0x4000, QStringLiteral("Delta")));
        model.appendRow(favorites);
        model.appendRow(folder);
        model.appendRow(other);

        const QList<QModelIndex> rows = FavoriteGameRows(model, 0x2000);
        QCOMPARE(rows.size(), 2);
        QCOMPARE(rows.at(0).parent(), model.index(0, 0)); // favorites copy
        QCOMPARE(rows.at(1).parent(), model.index(1, 0)); // folder copy
    }

    // Non-game rows without children and unknown ids find nothing.
    void UnknownIdFindsNothing() {
        QStandardItemModel model;
        model.appendRow(MakeGame(0x1000, QStringLiteral("Alpha")));
        model.appendRow(MakeFolder());
        QVERIFY(FavoriteGameRows(model, 0x9999).isEmpty());
        QVERIFY(FavoriteGameRows(model, 0x1000).size() == 1);
    }
};

QTEST_MAIN(FavoriteRowsTest)
#include "favorite_rows.moc"
