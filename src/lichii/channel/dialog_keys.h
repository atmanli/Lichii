// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QApplication>
#include <QKeyEvent>
#include <QWidget>

namespace Channel {

// The settings window (or other modal dialog) opened over `window`, or nullptr. A dialog opened
// from such a dialog (a mapping dialog from the Controls page) counts too.
inline QWidget* ModalOver(const QWidget* window) {
    QWidget* modal = QApplication::activeModalWidget();
    if (modal == nullptr) {
        return nullptr;
    }
    for (const QWidget* owner = modal->parentWidget(); owner != nullptr;
         owner = owner->parentWidget()) {
        if (owner->window() == window) {
            return modal;
        }
        owner = owner->window();
    }
    return nullptr;
}

// Moves through a dialog opened from the Channel home with controller keys: up and down step
// between options (and scroll the page with them), A presses the option, B closes the dialog.
// Returns false when there is no such dialog, or a button is being mapped and listens itself.
inline bool SendKeyToDialog(const QWidget* window, Qt::Key key) {
    QWidget* modal = ModalOver(window);
    if (modal == nullptr || QWidget::keyboardGrabber() != nullptr) {
        return false;
    }
    QWidget* focus = QApplication::focusWidget();
    if (focus == nullptr || focus->window() != modal) {
        focus = modal;
    }
    Qt::Key sent = key;
    switch (key) {
    case Qt::Key_Up:
        sent = Qt::Key_Backtab;
        break;
    case Qt::Key_Down:
        sent = Qt::Key_Tab;
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
        sent = Qt::Key_Space;
        break;
    default:
        break;
    }
    const Qt::KeyboardModifiers modifiers =
        sent == Qt::Key_Backtab ? Qt::ShiftModifier : Qt::NoModifier;
    const QString text = sent == Qt::Key_Space ? QStringLiteral(" ") : QString{};
    QKeyEvent press(QEvent::KeyPress, sent, modifiers, text);
    QCoreApplication::sendEvent(focus, &press);
    QKeyEvent release(QEvent::KeyRelease, sent, modifiers, text);
    QCoreApplication::sendEvent(focus, &release);
    return true;
}

} // namespace Channel
