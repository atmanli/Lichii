// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <vector>

#include <QPixmap>
#include <QWidget>

namespace Spotlight {

/// The console's user icons along the top bar: click one to make it the profile games use.
class ProfileStrip final : public QWidget {
    Q_OBJECT

public:
    explicit ProfileStrip(QWidget* parent = nullptr);

    /// Re-reads the profiles, after one is added, removed, edited or selected in Settings.
    void Refresh();
    QSize sizeHint() const override;

signals:
    void CurrentUserChanged(int index);
    void WidthChanged(int delta);

protected:
    bool event(QEvent* event) override;
    void changeEvent(QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    struct Entry {
        int index;
        QString name;
        QPixmap avatar;
    };

    QRect AvatarRect(int position) const;
    int PositionAt(const QPoint& point) const;
    void Select(int position);

    std::vector<Entry> entries;
    int current = 0;
    int hovered = -1;

    static constexpr int AvatarSize = 34;
    static constexpr int Gap = 8;
    static constexpr int Ring = 2;
    static constexpr int Height = 44;
};

} // namespace Spotlight
