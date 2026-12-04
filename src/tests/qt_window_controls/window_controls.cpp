// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QCoreApplication>
#include <QPoint>
#include <QTest>
#include <QWidget>

#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/top_bar.h"

namespace {

class WindowControlsTest final : public QObject {
    Q_OBJECT

private slots:
    void sidebarDragBarDoesNotMaximize();
    void defaultDragBarStillMaximizes();
};

void WindowControlsTest::sidebarDragBarDoesNotMaximize() {
    if (!Spotlight::ClientFrame()) {
        QSKIP("Client-side window frames are not enabled on this platform.");
    }

    Spotlight::SettingsPage settings_page(nullptr, false);
    settings_page.resize(1024, 768);
    settings_page.show();
    QCoreApplication::processEvents();

    Spotlight::WindowDragBar* sidebar_drag = nullptr;
    for (auto* bar : settings_page.findChildren<Spotlight::WindowDragBar*>()) {
        if (bar->mapTo(&settings_page, QPoint{}).x() < 264) {
            sidebar_drag = bar;
            break;
        }
    }
    QVERIFY(sidebar_drag);

    QTest::mouseDClick(sidebar_drag, Qt::LeftButton);
    QCoreApplication::processEvents();

    QVERIFY(!settings_page.isMaximized());
}

void WindowControlsTest::defaultDragBarStillMaximizes() {
    if (!Spotlight::ClientFrame()) {
        QSKIP("Client-side window frames are not enabled on this platform.");
    }

    QWidget window;
    Spotlight::WindowDragBar bar(&window);
    window.resize(400, 300);
    bar.setGeometry(0, 0, 200, 40);
    window.show();
    QCoreApplication::processEvents();

    QTest::mouseDClick(&bar, Qt::LeftButton);
    QCoreApplication::processEvents();

    QVERIFY(window.isMaximized());
}

} // namespace

QTEST_MAIN(WindowControlsTest)
#include "window_controls.moc"
