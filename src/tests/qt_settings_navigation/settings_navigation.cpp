// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QAbstractButton>
#include <QColor>
#include <QLineEdit>
#include <QSignalSpy>
#include <QTest>
#include <QWidget>

#include "lichii/spotlight/settings_page.h"

namespace {

class SettingsNavigationTest final : public QObject {
    Q_OBJECT

private slots:
    void advancedToggleReportsSearchState();
};

void SettingsNavigationTest::advancedToggleReportsSearchState() {
    Spotlight::SettingsPage settings_page(nullptr, false);
    const int category = settings_page.AddCategory(
        QStringLiteral("Map buttons"), {}, QStringLiteral("gamepad"), QColor(64, 128, 192));
    settings_page.SetBuilder(category, [&settings_page, category] {
        settings_page.AddBlock(category, new QWidget, QStringLiteral("Basic controller setting"));
        settings_page.AddBlock(category, new QWidget, QStringLiteral("Advanced controller setting"),
                               true);
    });
    settings_page.SetCategory(category);

    auto* search = settings_page.findChild<QLineEdit*>();
    QVERIFY(search);

    QAbstractButton* advanced = nullptr;
    QAbstractButton* everyday = nullptr;
    for (auto* button : settings_page.findChildren<QAbstractButton*>()) {
        if (button->text() == QStringLiteral("Advanced")) {
            advanced = button;
        } else if (button->text() == QStringLiteral("Everyday")) {
            everyday = button;
        }
    }
    QVERIFY(advanced);
    QVERIFY(everyday);

    QSignalSpy changes(&settings_page, &Spotlight::SettingsPage::AdvancedModeChanged);
    QVERIFY(changes.isValid());

    search->setText(QStringLiteral("controller"));
    advanced->click();
    QCOMPARE(changes.count(), 1);
    auto arguments = changes.takeFirst();
    QCOMPARE(arguments.at(0).toInt(), category);
    QCOMPARE(arguments.at(1).toBool(), true);
    QCOMPARE(arguments.at(2).toBool(), true);
    QCOMPARE(search->text(), QStringLiteral("controller"));

    everyday->click();
    QCOMPARE(changes.count(), 1);
    arguments = changes.takeFirst();
    QCOMPARE(arguments.at(0).toInt(), category);
    QCOMPARE(arguments.at(1).toBool(), false);
    QCOMPARE(arguments.at(2).toBool(), true);

    search->clear();
    advanced->click();
    QCOMPARE(changes.count(), 1);
    arguments = changes.takeFirst();
    QCOMPARE(arguments.at(0).toInt(), category);
    QCOMPARE(arguments.at(1).toBool(), true);
    QCOMPARE(arguments.at(2).toBool(), false);
}

} // namespace

QTEST_MAIN(SettingsNavigationTest)
#include "settings_navigation.moc"
