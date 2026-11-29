// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <string>

#include <QWidget>

#include "common/common_types.h"

class QPushButton;
class QTreeWidget;

/// The save slots of every game with saves, for the Data Manager's Saves tab.
class SaveSlotsWidget final : public QWidget {
    Q_OBJECT

public:
    struct Context {
        std::function<QString(u64)> game_title;
        /// The game being emulated, whose slots must not change. 0 if none.
        u64 running_title{};
    };

    explicit SaveSlotsWidget(Context context, QWidget* parent = nullptr);

public slots:
    void Refresh();

signals:
    void DataChanged();

private:
    struct Selection {
        u64 title_id{};
        std::string slot;
    };

    std::optional<Selection> Selected() const;
    QString GameName(u64 title_id) const;
    bool CheckStopped(u64 title_id);
    void Select(u64 title_id, const std::string& slot);

    void OpenFolder();
    void NewSlot();
    void ExportSlot();
    void ImportSlot();
    void SetActive();
    void DeleteSlot();

    Context context;
    QTreeWidget* tree;
    QPushButton* open;
    QPushButton* create;
    QPushButton* export_slot;
    QPushButton* import_slot;
    QPushButton* set_active;
    QPushButton* delete_slot;
};
