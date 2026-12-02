// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <fmt/format.h>
#include <QHelpEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QToolTip>

#include "common/fs/path_util.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "core/constants.h"
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "lichii/spotlight/profile_strip.h"
#include "lichii/spotlight/theme.h"
#include "qt_common/qt_common.h"

namespace Spotlight {

namespace {

QPixmap LoadAvatar(const Common::UUID& uuid, int size, qreal ratio) {
    const auto path =
        Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
        fmt::format("system/save/8000000000000010/su/avators/{}.jpg", uuid.FormattedString());
    QPixmap avatar{QString::fromStdString(Common::FS::PathToUTF8String(path))};
    if (avatar.isNull()) {
        avatar.loadFromData(Core::Constants::ACCOUNT_BACKUP_JPEG.data(),
                            static_cast<uint>(Core::Constants::ACCOUNT_BACKUP_JPEG.size()));
    }
    const int pixels = qRound(size * ratio);
    avatar = avatar.scaled(pixels, pixels, Qt::KeepAspectRatioByExpanding,
                           Qt::SmoothTransformation);
    avatar.setDevicePixelRatio(ratio);
    return avatar;
}

} // Anonymous namespace

ProfileStrip::ProfileStrip(QWidget* parent) : QWidget(parent) {
    setAccessibleName(tr("Profile"));
    setFocusPolicy(Qt::TabFocus);
    setMouseTracking(true);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    Refresh();
}

void ProfileStrip::Refresh() {
    const int old_width = sizeHint().width();
    entries.clear();
    current = 0;
    if (QtCommon::system) {
        const auto& manager = QtCommon::system->GetProfileManager();
        const int selected = Settings::values.current_user.GetValue();
        for (std::size_t index = 0; index < manager.GetUserCount(); ++index) {
            const auto uuid = manager.GetUser(index);
            Service::Account::ProfileBase profile{};
            if (!uuid || !manager.GetProfileBase(*uuid, profile)) {
                continue;
            }
            const auto name = Common::StringFromFixedZeroTerminatedBuffer(
                reinterpret_cast<const char*>(profile.username.data()), profile.username.size());
            if (static_cast<int>(index) == selected) {
                current = static_cast<int>(entries.size());
            }
            entries.push_back({static_cast<int>(index), QString::fromStdString(name),
                               LoadAvatar(*uuid, AvatarSize, devicePixelRatioF())});
        }
    }
    hovered = -1;
    updateGeometry();
    update();
    if (const int delta = sizeHint().width() - old_width; delta != 0) {
        emit WidthChanged(delta);
    }
}

QSize ProfileStrip::sizeHint() const {
    const int count = static_cast<int>(entries.size());
    const int slot = AvatarSize + 2 * (Ring + 2);
    return {count == 0 ? 0 : count * slot + (count - 1) * Gap, Height};
}

QRect ProfileStrip::AvatarRect(int position) const {
    const int slot = AvatarSize + 2 * (Ring + 2);
    return {position * (slot + Gap) + Ring + 2, (height() - AvatarSize) / 2, AvatarSize,
            AvatarSize};
}

int ProfileStrip::PositionAt(const QPoint& point) const {
    for (int position = 0; position < static_cast<int>(entries.size()); ++position) {
        if (AvatarRect(position).adjusted(-Ring - 2, -Ring - 2, Ring + 2, Ring + 2)
                .contains(point)) {
            return position;
        }
    }
    return -1;
}

void ProfileStrip::Select(int position) {
    if (position < 0 || position >= static_cast<int>(entries.size()) || position == current) {
        return;
    }
    if (QtCommon::system && QtCommon::system->IsPoweredOn()) {
        // A running game keeps the profile it booted with, as on the console.
        QToolTip::showText(QCursor::pos(), tr("Close the game to change profile"), this);
        return;
    }
    current = position;
    Settings::values.current_user = entries[position].index;
    update();
    emit CurrentUserChanged(entries[position].index);
}

bool ProfileStrip::event(QEvent* event) {
    if (event->type() == QEvent::ToolTip) {
        auto* help = static_cast<QHelpEvent*>(event);
        const int position = PositionAt(help->pos());
        if (position >= 0) {
            QToolTip::showText(help->globalPos(), entries[position].name, this,
                               AvatarRect(position));
        } else {
            QToolTip::hideText();
        }
        return true;
    }
    return QWidget::event(event);
}

void ProfileStrip::changeEvent(QEvent* event) {
    // Settings is a separate window: profile changes made there show up when this one is back.
    if (event->type() == QEvent::ActivationChange && isActiveWindow()) {
        Refresh();
    }
    QWidget::changeEvent(event);
}

void ProfileStrip::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    for (int position = 0; position < static_cast<int>(entries.size()); ++position) {
        const QRectF avatar = AvatarRect(position);
        const bool selected = position == current;
        if (selected || position == hovered) {
            const qreal grow = Ring + 1.5;
            painter.setPen(QPen(selected ? Color::Accent() : Color::ControlHover(), Ring));
            painter.setBrush(Qt::NoBrush);
            painter.drawEllipse(avatar.adjusted(-grow, -grow, grow, grow));
        }
        QPainterPath circle;
        circle.addEllipse(avatar);
        painter.save();
        painter.setClipPath(circle);
        painter.setOpacity(selected || position == hovered ? 1.0 : 0.6);
        painter.drawPixmap(avatar.toRect(), entries[position].avatar);
        painter.restore();
        if (hasFocus() && selected) {
            painter.setPen(QPen(Color::Text(), 1, Qt::DotLine));
            painter.drawEllipse(avatar.adjusted(-Ring - 4, -Ring - 4, Ring + 4, Ring + 4));
        }
    }
}

void ProfileStrip::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        Select(PositionAt(event->position().toPoint()));
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void ProfileStrip::mouseMoveEvent(QMouseEvent* event) {
    const int position = PositionAt(event->position().toPoint());
    if (position != hovered) {
        hovered = position;
        setCursor(position >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
        update();
    }
    QWidget::mouseMoveEvent(event);
}

void ProfileStrip::leaveEvent(QEvent* event) {
    hovered = -1;
    update();
    QWidget::leaveEvent(event);
}

void ProfileStrip::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Left) {
        Select(current - 1);
    } else if (event->key() == Qt::Key_Right) {
        Select(current + 1);
    } else {
        QWidget::keyPressEvent(event);
    }
}

} // namespace Spotlight
