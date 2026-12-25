// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

#include <QWidget>

#include "lichii/game/common.h"
#include "lichii/spotlight/big_picture.h"

class QAction;
class QAbstractButton;
class QActionGroup;
class QLabel;
class QMenu;

namespace Spotlight {

class LibraryHeader final : public QWidget {
    Q_OBJECT

public:
    LibraryHeader(QAction* grid, QAction* list, QMenu* artwork_size, QWidget* parent = nullptr);
    void SetCount(int games);
    void SetSortLabel(std::optional<Lichii::LibrarySort> sort_key, const QString& column_name);
    void SetFormFactor(BigPictureFormFactor factor, qreal tv_scale = 1.0);
    QWidget* ViewButtonsForPhone() const { return view_buttons; }

signals:
    void SortChanged(Lichii::LibrarySort sort);

protected:
    void changeEvent(QEvent* event) override;

private:
    QString SortLabel(Lichii::LibrarySort key) const;
    void RetranslateUI();

    QLabel* heading;
    QLabel* count;
    QAbstractButton* sort;
    QAbstractButton* size_button;
    QWidget* view_buttons;
    QActionGroup* sort_choices;
    QMenu* sort_menu = nullptr;
    QMenu* artwork_size_menu = nullptr;
    QLabel* sort_heading_label = nullptr;
    int game_count = 0;
    std::optional<Lichii::LibrarySort> current_sort = Lichii::LibrarySort::Recent;
    QString current_column_name;
    BigPictureFormFactor form_factor = BigPictureFormFactor::Desktop;
    qreal tv_scale = 1.0;
};

} // namespace Spotlight
