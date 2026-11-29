// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <filesystem>
#include <utility>
#include <vector>

#include <QApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIcon>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QStandardPaths>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/core.h"
#include "core/file_sys/save_slots.h"
#include "core/hle/service/acc/profile_manager.h"
#include "frontend_common/data_manager.h"
#include "lichii/save_slots_widget.h"
#include "lichii/util/util.h"
#include "qt_common/qt_common.h"
#include "qt_common/util/save_backup.h"

namespace {

namespace fs = std::filesystem;
namespace SaveSlots = FileSys::SaveSlots;
namespace SaveBackup = QtCommon::SaveBackup;

constexpr int TitleRole = Qt::UserRole;
constexpr int SlotRole = Qt::UserRole + 1;

fs::path SaveRoot() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);
}

QString PathToQString(const fs::path& path) {
    return QString::fromStdString(Common::FS::PathToUTF8String(path));
}

u64 DirectorySize(const fs::path& path) {
    u64 size = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it{path, ec}, end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec)) {
            size += it->file_size(ec);
        }
    }
    return size;
}

bool IsDeviceSave(const fs::path& relative) {
    return Common::FS::PathToUTF8String(relative.parent_path().filename()) == std::string(32, '0');
}

std::string ProfileDirectory(const Common::UUID& uuid) {
    const auto id = uuid.AsU128();
    return fmt::format("{:016X}{:016X}", id[1], id[0]);
}

QPushButton* IconButton(const QString& icon, const QString& tooltip, QWidget* parent) {
    auto* button = new QPushButton(parent);
    button->setIcon(QIcon::fromTheme(icon));
    button->setIconSize(QSize(28, 28));
    button->setFixedSize(52, 47);
    button->setToolTip(tooltip);
    return button;
}

/// Keeps a game title usable as a file name.
QString FileNamePart(QString text) {
    static const QString forbidden = QStringLiteral("/\\:*?\"<>|");
    for (QChar& c : text) {
        if (forbidden.contains(c) || c.unicode() < 0x20) {
            c = QLatin1Char('_');
        }
    }
    return text.trimmed();
}

} // Anonymous namespace

SaveSlotsWidget::SaveSlotsWidget(Context context_, QWidget* parent)
    : QWidget(parent), context(std::move(context_)) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);

    auto* label = new QLabel(tr("Save slots of each game. Exports are Lichii save backups that "
                                "any slot can import."),
                             this);
    label->setWordWrap(true);
    layout->addWidget(label);

    tree = new QTreeWidget(this);
    tree->setColumnCount(2);
    tree->setHeaderLabels({tr("Game / Slot"), tr("Size")});
    tree->header()->setStretchLastSection(false);
    tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    tree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    tree->setRootIsDecorated(true);
    tree->setUniformRowHeights(true);
    layout->addWidget(tree, 1);

    auto* buttons = new QHBoxLayout();
    open = IconButton(QStringLiteral("folder"), tr("Open the slot with your system file manager"),
                      this);
    create = IconButton(QStringLiteral("list-add"), tr("Create a save slot for this game"), this);
    export_slot = IconButton(QStringLiteral("upload"), tr("Export this slot to a file"), this);
    import_slot = IconButton(QStringLiteral("download"),
                             tr("Import a save backup into an existing slot or a new one"), this);
    set_active =
        IconButton(QStringLiteral("emblem-default"), tr("Make this the slot the game uses"), this);
    delete_slot = IconButton(QStringLiteral("edit-delete"),
                             tr("Delete this slot. A backup of it is kept first."), this);
    for (auto* button : {open, create, export_slot, import_slot, set_active, delete_slot}) {
        buttons->addWidget(button);
    }
    buttons->addStretch();
    layout->addLayout(buttons);

    connect(open, &QPushButton::clicked, this, &SaveSlotsWidget::OpenFolder);
    connect(create, &QPushButton::clicked, this, &SaveSlotsWidget::NewSlot);
    connect(export_slot, &QPushButton::clicked, this, &SaveSlotsWidget::ExportSlot);
    connect(import_slot, &QPushButton::clicked, this, &SaveSlotsWidget::ImportSlot);
    connect(set_active, &QPushButton::clicked, this, &SaveSlotsWidget::SetActive);
    connect(delete_slot, &QPushButton::clicked, this, &SaveSlotsWidget::DeleteSlot);
    connect(tree, &QTreeWidget::itemSelectionChanged, this, [this] {
        const auto selection = Selected();
        for (auto* button : {open, create, export_slot}) {
            button->setEnabled(selection.has_value());
        }
        // Both need another slot than the active one; a leftover can only be deleted.
        bool inactive = false;
        bool known = false;
        if (selection) {
            const auto state = SaveSlots::GetState(SaveRoot(), selection->title_id);
            inactive = state.enabled && selection->slot != state.active;
            known = std::find(state.slot_names.begin(), state.slot_names.end(), selection->slot) !=
                    state.slot_names.end();
        }
        set_active->setEnabled(inactive && known);
        delete_slot->setEnabled(inactive);
    });

    Refresh();
}

void SaveSlotsWidget::Refresh() {
    const auto previous = Selected();
    tree->clear();

    const auto save_root = SaveRoot();
    std::vector<std::pair<QString, u64>> games;
    for (const u64 title_id : SaveSlots::ListTitles(save_root)) {
        games.emplace_back(GameName(title_id), title_id);
    }
    std::sort(games.begin(), games.end(), [](const auto& a, const auto& b) {
        return QString::localeAwareCompare(a.first, b.first) < 0;
    });

    for (const auto& [name, title_id] : games) {
        const auto state = SaveSlots::GetState(save_root, title_id);
        auto* game = new QTreeWidgetItem(tree);
        game->setText(0, name);
        game->setToolTip(0, QStringLiteral("%1").arg(title_id, 16, 16, QLatin1Char('0')).toUpper());
        game->setData(0, TitleRole, QVariant::fromValue<qulonglong>(title_id));

        auto shown = state.slot_names;
        const auto leftovers = SaveSlots::LeftoverSlots(save_root, title_id);
        shown.insert(shown.end(), leftovers.begin(), leftovers.end());
        for (const auto& slot : shown) {
            const bool leftover =
                std::find(leftovers.begin(), leftovers.end(), slot) != leftovers.end();
            u64 size = 0;
            for (const auto& dir : SaveSlots::GetSaveDirectories(save_root, title_id, slot)) {
                size += DirectorySize(dir.path);
            }
            auto* item = new QTreeWidgetItem(game);
            const auto slot_name = QString::fromStdString(slot);
            const bool active = slot == state.active;
            item->setText(0, active     ? tr("%1 (active)").arg(slot_name)
                             : leftover ? tr("%1 (left over from a failed deletion)").arg(slot_name)
                                        : slot_name);
            item->setText(1, size == 0 ? tr("Empty")
                                       : QString::fromStdString(
                                             FrontendCommon::DataManager::ReadableBytesSize(size)));
            item->setData(0, TitleRole, QVariant::fromValue<qulonglong>(title_id));
            item->setData(0, SlotRole, slot_name);
            if (active) {
                QFont font = item->font(0);
                font.setBold(true);
                item->setFont(0, font);
            }
        }
    }
    tree->expandAll();

    if (previous) {
        Select(previous->title_id, previous->slot);
    }
    emit tree->itemSelectionChanged();
}

std::optional<SaveSlotsWidget::Selection> SaveSlotsWidget::Selected() const {
    const auto* item = tree->currentItem();
    if (item == nullptr || !item->isSelected()) {
        return std::nullopt;
    }
    Selection selection{.title_id = item->data(0, TitleRole).toULongLong(),
                        .slot = item->data(0, SlotRole).toString().toStdString()};
    // A game stands for its active slot.
    if (selection.slot.empty()) {
        selection.slot = SaveSlots::GetState(SaveRoot(), selection.title_id).active;
    }
    return selection;
}

QString SaveSlotsWidget::GameName(u64 title_id) const {
    QString name = context.game_title ? context.game_title(title_id) : QString{};
    if (name.isEmpty()) {
        name = tr("Unknown game (%1)")
                   .arg(QStringLiteral("%1").arg(title_id, 16, 16, QLatin1Char('0')).toUpper());
    }
    return name;
}

bool SaveSlotsWidget::CheckStopped(u64 title_id) {
    if (title_id != context.running_title) {
        return true;
    }
    QMessageBox::information(
        this, tr("Save Slots"),
        tr("%1 is running. Stop it before changing its save slots.").arg(GameName(title_id)));
    return false;
}

void SaveSlotsWidget::Select(u64 title_id, const std::string& slot) {
    const auto name = QString::fromStdString(slot);
    for (int i = 0; i < tree->topLevelItemCount(); ++i) {
        auto* game = tree->topLevelItem(i);
        if (game->data(0, TitleRole).toULongLong() != title_id) {
            continue;
        }
        QTreeWidgetItem* target = game;
        for (int j = 0; j < game->childCount(); ++j) {
            if (game->child(j)->data(0, SlotRole).toString() == name) {
                target = game->child(j);
            }
        }
        tree->setCurrentItem(target);
        tree->scrollToItem(target);
        return;
    }
}

void SaveSlotsWidget::OpenFolder() {
    const auto selection = Selected();
    if (!selection) {
        return;
    }
    const auto dirs =
        SaveSlots::GetSaveDirectories(SaveRoot(), selection->title_id, selection->slot);
    // Prefer a profile's save over the device save, and an existing slot over its parent.
    std::optional<fs::path> folder;
    for (const bool device : {false, true}) {
        for (const auto& dir : dirs) {
            std::error_code ec;
            if (!folder && IsDeviceSave(dir.relative) == device && fs::exists(dir.path, ec)) {
                folder = dir.path;
            }
        }
    }
    if (!folder && !dirs.empty()) {
        folder = dirs.front().base;
    }
    if (!folder) {
        QMessageBox::information(this, tr("Open Folder"),
                                 tr("%1 has no save data yet.").arg(GameName(selection->title_id)));
        return;
    }
    const auto path = PathToQString(*folder);
    LOG_INFO(Frontend, "Opening save folder {}", path.toStdString());
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(path))) {
        QMessageBox::warning(this, tr("Open Folder"),
                             tr("No file manager could open the folder:\n%1").arg(path));
    }
}

void SaveSlotsWidget::NewSlot() {
    const auto selection = Selected();
    if (!selection || !CheckStopped(selection->title_id)) {
        return;
    }
    QMenu menu(this);
    auto* empty = menu.addAction(tr("Empty slot (the game starts a new save)"));
    auto* copy = menu.addAction(tr("Copy of %1").arg(QString::fromStdString(selection->slot)));
    const auto* chosen = menu.exec(create->mapToGlobal(QPoint(0, create->height())));
    if (chosen != empty && chosen != copy) {
        return;
    }

    std::string error;
    const auto created = SaveSlots::CreateSlot(
        SaveRoot(), selection->title_id,
        chosen == copy ? std::optional{selection->slot} : std::nullopt, &error);
    if (!created) {
        QMessageBox::warning(
            this, tr("Save Slots"),
            tr("The slot could not be created.\n\n%1").arg(QString::fromStdString(error)));
        return;
    }
    Refresh();
    Select(selection->title_id, *created);
    emit DataChanged();
}

void SaveSlotsWidget::ExportSlot() {
    const auto selection = Selected();
    if (!selection) {
        return;
    }
    const auto slot = QString::fromStdString(selection->slot);
    const QString suggested =
        QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation))
            .filePath(FileNamePart(GameName(selection->title_id)) + QStringLiteral(" - ") + slot +
                      QStringLiteral(".zip"));
    QString file = QFileDialog::getSaveFileName(this, tr("Export %1").arg(slot), suggested,
                                                tr("Zipped Archives (*.zip)"));
    if (file.isEmpty()) {
        return;
    }
    if (!file.endsWith(QStringLiteral(".zip"), Qt::CaseInsensitive)) {
        file += QStringLiteral(".zip");
        // The dialog only checked the name without the suffix.
        if (QFileInfo::exists(file) &&
            QMessageBox::question(this, tr("Export %1").arg(slot),
                                  tr("%1 already exists. Replace it?").arg(file)) !=
                QMessageBox::Yes) {
            return;
        }
    }

    std::string error;
    QApplication::setOverrideCursor(Qt::WaitCursor);
    const bool ok =
        SaveBackup::Export(selection->title_id, selection->slot, file.toStdU16String(), &error);
    QApplication::restoreOverrideCursor();
    if (ok) {
        QMessageBox::information(this, tr("Export %1").arg(slot), tr("Exported to:\n%1").arg(file));
    } else {
        QMessageBox::warning(
            this, tr("Export %1").arg(slot),
            tr("The slot could not be exported.\n\n%1").arg(QString::fromStdString(error)));
    }
}

void SaveSlotsWidget::ImportSlot() {
    const QString file = QFileDialog::getOpenFileName(
        this, tr("Import Save Backup"),
        QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation),
        tr("Zipped Archives (*.zip)"));
    if (file.isEmpty()) {
        return;
    }

    std::string error;
    QApplication::setOverrideCursor(Qt::WaitCursor);
    const auto info = SaveBackup::Inspect(file.toStdU16String(), &error);
    QApplication::restoreOverrideCursor();
    if (!info) {
        QMessageBox::warning(
            this, tr("Import Save Backup"),
            tr("The file could not be imported.\n\n%1").arg(QString::fromStdString(error)));
        return;
    }
    const u64 title_id = info->title_id;
    if (!CheckStopped(title_id)) {
        return;
    }

    // Offer the selected slot when it belongs to the backup's game.
    const auto save_root = SaveRoot();
    const auto selection = Selected();
    const auto existing = selection && selection->title_id == title_id
                              ? selection->slot
                              : SaveSlots::GetState(save_root, title_id).active;

    const auto game = GameName(title_id);
    QMessageBox question(QMessageBox::Question, tr("Import Save Backup"),
                         tr("Import this backup of %1 (made from %2)?")
                             .arg(game, QString::fromStdString(info->slot)),
                         QMessageBox::Cancel, this);
    question.setInformativeText(
        tr("Replacing a slot keeps a copy of it in the save backups folder first."));
    auto* replace = question.addButton(tr("Replace %1").arg(QString::fromStdString(existing)),
                                       QMessageBox::DestructiveRole);
    auto* new_slot = question.addButton(tr("Import into a new slot"), QMessageBox::AcceptRole);
    question.setDefaultButton(new_slot);
    question.exec();
    if (question.clickedButton() != replace && question.clickedButton() != new_slot) {
        return;
    }

    // A backup from another install holds profiles this one lacks.
    SaveBackup::RestoreOptions options;
    for (const auto& uuid : QtCommon::system->GetProfileManager().FindExistingProfileUUIDs()) {
        options.profiles.push_back(ProfileDirectory(uuid));
    }
    const bool foreign =
        std::any_of(info->profiles.begin(), info->profiles.end(), [&](const std::string& profile) {
            return std::find(options.profiles.begin(), options.profiles.end(), profile) ==
                   options.profiles.end();
        });
    if (foreign) {
        if (options.profiles.size() > 1) {
            QMessageBox::information(this, tr("Import Save Backup"),
                                     tr("This backup comes from another device. Choose the "
                                        "profile that gets its save."));
        }
        options.profile = GetProfileIDString();
        if (options.profile.empty()) {
            return;
        }
    }

    std::string slot = existing;
    if (question.clickedButton() == new_slot) {
        const auto created = SaveSlots::CreateSlot(save_root, title_id, std::nullopt, &error);
        if (!created) {
            QMessageBox::warning(
                this, tr("Import Save Backup"),
                tr("The slot could not be created.\n\n%1").arg(QString::fromStdString(error)));
            return;
        }
        slot = *created;
    }
    options.slot = slot;

    QApplication::setOverrideCursor(Qt::WaitCursor);
    const bool ok = SaveBackup::Restore(title_id, file.toStdU16String(), &error, options);
    if (!ok && question.clickedButton() == new_slot) {
        SaveSlots::DeleteSlot(save_root, title_id, slot);
        slot = existing;
    }
    QApplication::restoreOverrideCursor();
    Refresh();
    Select(title_id, slot);
    emit DataChanged();
    if (ok) {
        QMessageBox::information(
            this, tr("Import Save Backup"),
            tr("Imported into %1 of %2.").arg(QString::fromStdString(slot), game));
    } else {
        QMessageBox::warning(
            this, tr("Import Save Backup"),
            tr("The backup could not be imported.\n\n%1").arg(QString::fromStdString(error)));
    }
}

void SaveSlotsWidget::SetActive() {
    const auto selection = Selected();
    if (!selection || !CheckStopped(selection->title_id)) {
        return;
    }
    std::string error;
    if (!SaveSlots::SetActiveSlot(SaveRoot(), selection->title_id, selection->slot, &error)) {
        QMessageBox::warning(
            this, tr("Save Slots"),
            tr("The active slot could not be changed.\n\n%1").arg(QString::fromStdString(error)));
        return;
    }
    Refresh();
    emit DataChanged();
}

void SaveSlotsWidget::DeleteSlot() {
    const auto selection = Selected();
    if (!selection || !CheckStopped(selection->title_id)) {
        return;
    }
    const auto slot = QString::fromStdString(selection->slot);
    const auto answer = QMessageBox::question(
        this, tr("Delete %1").arg(slot),
        tr("Delete %1 of %2?\n\nA backup of it is kept in the save backups folder.")
            .arg(slot, GameName(selection->title_id)),
        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    if (answer != QMessageBox::Yes) {
        return;
    }

    std::string error;
    QApplication::setOverrideCursor(Qt::WaitCursor);
    // An empty slot has nothing to back up, which is fine.
    std::string backup_error;
    const auto dirs = SaveSlots::GetSaveDirectories(SaveRoot(), selection->title_id,
                                                    selection->slot, &backup_error);
    // Anything but a confirmed empty slot needs a backup, and an unreadable one fails it.
    const bool has_data =
        !backup_error.empty() || std::ranges::any_of(dirs, [](const SaveSlots::SaveDirectory& dir) {
            std::error_code ec;
            const bool exists = fs::exists(dir.path, ec);
            return ec || (exists && (!fs::is_empty(dir.path, ec) || ec));
        });
    const bool backed_up =
        !has_data || (backup_error.empty() &&
                      SaveBackup::Create(selection->title_id, &backup_error,
                                         QStringLiteral(" (before delete)"), selection->slot));
    const bool ok = backed_up &&
                    SaveSlots::DeleteSlot(SaveRoot(), selection->title_id, selection->slot, &error);
    QApplication::restoreOverrideCursor();
    if (!backed_up) {
        QMessageBox::warning(this, tr("Delete %1").arg(slot),
                             tr("The slot was not deleted because it could not be backed up "
                                "first.\n\n%1")
                                 .arg(QString::fromStdString(backup_error)));
        return;
    }
    Refresh();
    Select(selection->title_id, SaveSlots::GetState(SaveRoot(), selection->title_id).active);
    emit DataChanged();
    if (!ok) {
        QMessageBox::warning(
            this, tr("Delete %1").arg(slot),
            tr("The slot could not be deleted.\n\n%1").arg(QString::fromStdString(error)));
    }
}
