// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>

#include <QRect>
#include <QWidget>

#include "common/settings_enums.h"

class ControllerNavigation;

namespace Core::HID {
class HIDCore;
}

namespace Channel {

// A full-window page that asks which home screen to use. It covers its parent, takes the
// keyboard, controller buttons and mouse, and emits Chosen once.
class StyleChooser final : public QWidget {
    Q_OBJECT

public:
    StyleChooser(Settings::LauncherStyle current, Core::HID::HIDCore& hid_core, QWidget* parent);

    // The previews in chooser order: Lichii, Basic, Channel.
    static constexpr std::array<Settings::LauncherStyle, 3> Order{
        Settings::LauncherStyle::Spotlight, Settings::LauncherStyle::Classic,
        Settings::LauncherStyle::Channel};

    static void PaintPreview(QPainter& painter, const QRectF& area, Settings::LauncherStyle style);

signals:
    void Chosen(Settings::LauncherStyle style);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    QRect CardRect(int index) const;
    int CardAt(QPoint position) const;
    void Choose(int index);

    ControllerNavigation* navigation;
    int selected = 0;
    int hovered = -1;
    bool done = false;
};

} // namespace Channel
