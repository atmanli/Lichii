// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QList>
#include <QPointer>
#include <QVariantAnimation>
#include <QWidget>

class ControllerNavigation;

namespace Core::HID {
class HIDCore;
}

namespace InputCommon {
class InputSubsystem;
}

namespace Channel {

class PointerLayer;

// The "Game paused" overlay the controller's logo button opens over a running game. It floats
// above the game's frame (a tool window, since the frame is a native surface), dims it, and
// offers big tiles for the pointer and the d-pad.
class PauseOverlay final : public QWidget {
    Q_OBJECT

public:
    PauseOverlay(QWidget* anchor, const QString& game_title, Core::HID::HIDCore& hid_core,
                 InputCommon::InputSubsystem* input);
    ~PauseOverlay() override;

    // Follows the game frame when the window moves or resizes.
    void Reposition();

signals:
    void ResumeRequested();
    void CloseRequested();
    void SettingsRequested();
    void GameSettingsRequested();
    void HomeRequested();
    void ConsoleHomeRequested();

protected:
    void keyPressEvent(QKeyEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    enum class Tile { Resume, Close, Settings, GameSettings, Home, ConsoleHome, ConfirmYes, ConfirmNo };
    QList<Tile> Tiles() const;
    QRectF TileRect(int index) const;
    int TileAt(QPoint position) const;
    void Press(int index);
    QString Label(Tile tile) const;
    QString Detail(Tile tile) const;

    QPointer<QWidget> anchor;
    QString title;
    ControllerNavigation* navigation;
    PointerLayer* pointers;
    int selected = 0;
    int focus_player = -1;
    bool confirming = false;
    QVariantAnimation intro;
};

} // namespace Channel
