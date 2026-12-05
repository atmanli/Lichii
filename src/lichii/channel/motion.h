// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QGraphicsOpacityEffect>
#include <QPropertyAnimation>
#include <QWidget>

#include "qt_common/config/uisettings.h"

// Channel page transitions, all following Settings > Animations.
namespace Channel::Motion {

inline bool Enabled() {
    return UISettings::values.channel_animations.GetValue();
}

// A duration, or 0 (the end state at once) with animations off.
inline int Ms(int ms) {
    return Enabled() ? ms : 0;
}

namespace Detail {
inline void Fade(QWidget* widget, qreal from, qreal to, int ms, bool delete_after) {
    auto* effect = new QGraphicsOpacityEffect(widget);
    effect->setOpacity(from);
    widget->setGraphicsEffect(effect);
    auto* animation = new QPropertyAnimation(effect, "opacity", widget);
    animation->setDuration(ms);
    animation->setStartValue(from);
    animation->setEndValue(to);
    animation->setEasingCurve(to > from ? QEasingCurve::OutCubic : QEasingCurve::InCubic);
    QObject::connect(
        animation, &QAbstractAnimation::finished, widget,
        [widget, effect, delete_after] {
            if (delete_after) {
                widget->deleteLater();
            } else if (widget->graphicsEffect() == effect) {
                widget->setGraphicsEffect(nullptr);
            }
        },
        Qt::QueuedConnection);
    animation->start(QAbstractAnimation::DeleteWhenStopped);
}
} // namespace Detail

// Fades a page in as it opens.
inline void FadeIn(QWidget* widget, int ms = 200) {
    if (Enabled() && widget->graphicsEffect() == nullptr) {
        Detail::Fade(widget, 0.0, 1.0, ms, false);
    }
}

// Fades a page out, then deletes it. It takes no more input meanwhile.
inline void FadeOutAndDelete(QWidget* widget, int ms = 160) {
    if (widget == nullptr) {
        return;
    }
    // Closing: no more clicks or keys, whether it fades or goes at once.
    widget->setAttribute(Qt::WA_TransparentForMouseEvents);
    widget->setFocusPolicy(Qt::NoFocus);
    widget->clearFocus();
    if (!Enabled() || !widget->isVisible()) {
        widget->deleteLater();
        return;
    }
    widget->setGraphicsEffect(nullptr);
    Detail::Fade(widget, 1.0, 0.0, ms, true);
}

} // namespace Channel::Motion
