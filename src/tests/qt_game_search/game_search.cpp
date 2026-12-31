// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QStandardItem>
#include <QTest>

#include "lichii/game/common.h"

class GameSearchTest : public QObject {
    Q_OBJECT

private slots:
    // The name slug drops digits, so a program-id query went into the hex compare with every
    // digit removed: full ids only matched by luck, and a digits-only query matched every game.
    void ProgramIdSearchKeepsItsDigits() {
        QStandardItem game;
        game.setData(QStringLiteral("Tetris Worlds"), GameListItemPath::TitleRole);
        game.setData(QStringLiteral("/games/tetris/Tetris Worlds [0100F2C0115B6000].nsp"),
                     GameListItemPath::FullPathRole);
        game.setData(0x0100F2C0115B6000ULL, GameListItemPath::ProgramIdRole);

        // Name search still works.
        QVERIFY(Lichii::FilterMatches(QStringLiteral("tetris"), &game));
        QVERIFY(Lichii::FilterMatches(QStringLiteral("TETRIS WORLDS"), &game));

        // Id search works on purpose now, not through the slug's leftovers.
        QVERIFY(Lichii::FilterMatches(QStringLiteral("0100f2c0115b6000"), &game));
        QVERIFY(Lichii::FilterMatches(QStringLiteral("0100F2C0115B6000"), &game));
        QVERIFY(Lichii::FilterMatches(QStringLiteral("f2c0"), &game));
        QVERIFY(Lichii::FilterMatches(QStringLiteral("6000"), &game));

        // Queries the id does not contain must not match: before, the digit-less slug was
        // empty and every game matched.
        QVERIFY(!Lichii::FilterMatches(QStringLiteral("0123"), &game));
        QVERIFY(!Lichii::FilterMatches(QStringLiteral("9999"), &game));
        QVERIFY(!Lichii::FilterMatches(QStringLiteral("zelda"), &game));
        // A name with a hex letter in it is not an id search.
        QVERIFY(!Lichii::FilterMatches(QStringLiteral("mario"), &game));
    }

    // Items without a program id format as sixteen zeroes; a query of zeroes is a real id
    // search and must not vote them in.
    void ItemsWithoutAnIdStayOutOfIdSearch() {
        QStandardItem no_id;
        no_id.setData(QStringLiteral("Some folder"), GameListItemPath::TitleRole);
        no_id.setData(QStringLiteral("/games/some-folder"), GameListItemPath::FullPathRole);
        no_id.setData(0ULL, GameListItemPath::ProgramIdRole);

        QVERIFY(!Lichii::FilterMatches(QStringLiteral("0000"), &no_id));
        QVERIFY(Lichii::FilterMatches(QStringLiteral("folder"), &no_id));
    }

    void NumericTitlesStaySearchableByName() {
        QStandardItem game;
        game.setData(QStringLiteral("2048"), GameListItemPath::TitleRole);
        game.setData(QStringLiteral("/games/2048.nsp"), GameListItemPath::FullPathRole);
        game.setData(0x0100F2C0115B6000ULL, GameListItemPath::ProgramIdRole);

        QVERIFY(Lichii::FilterMatches(QStringLiteral("2048"), &game));
        QVERIFY(!Lichii::FilterMatches(QStringLiteral("9999 "), &game));
    }
};

QTEST_MAIN(GameSearchTest)
#include "game_search.moc"
