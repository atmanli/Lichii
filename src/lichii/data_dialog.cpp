// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/file_sys/save_slots.h"
#include "data_dialog.h"
#include "frontend_common/data_manager.h"
#include "qt_common/qt_string_lookup.h"
#include "qt_common/util/content.h"
#include "ui_data_dialog.h"
#include "util/util.h"

#include <QDesktopServices>
#include <QFileDialog>
#include <QFrame>
#include <QFutureWatcher>
#include <QMessageBox>
#include <QProgressDialog>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#include <algorithm>
#include <charconv>
#include <functional>

#include <fmt/format.h>

#include <core/frontend/applets/profile_select.h>

#include <applets/qt_profile_select.h>

DataDialog::DataDialog(SaveSlotsWidget::Context save_slots, QWidget* parent)
    : QDialog(parent), ui(std::make_unique<Ui::DataDialog>()) {
    ui->setupUi(this);

    // TODO: Should we make this a single widget that pulls data from a model?
#define WIDGET(label, name)                                                                        \
    ui->pages->addTab(new DataWidget(FrontendCommon::DataManager::DataDir::name,                   \
                                     QtCommon::StringLookup::DataManager##name##Tooltip,           \
                                     QStringLiteral(#name), this),                                 \
                      label);

    WIDGET(tr("Shaders"), Shaders)
    WIDGET(tr("User NAND"), UserNand)
    WIDGET(tr("System NAND"), SysNand)
    WIDGET(tr("Mods"), Mods)

#undef WIDGET

    // The whole profile on top, each game's slots below.
    auto* saves = new QWidget(this);
    auto* layout = new QVBoxLayout(saves);
    auto* profile = new DataWidget(FrontendCommon::DataManager::DataDir::Saves,
                                   QtCommon::StringLookup::DataManagerSavesTooltip,
                                   QStringLiteral("Saves"), saves);
    auto* slots_widget = new SaveSlotsWidget(std::move(save_slots), saves);
    layout->addWidget(profile);
    auto* line = new QFrame(saves);
    line->setFrameShape(QFrame::HLine);
    line->setFrameShadow(QFrame::Sunken);
    layout->addWidget(line);
    layout->addWidget(slots_widget, 1);
    connect(profile, &DataWidget::DataChanged, slots_widget, &SaveSlotsWidget::Refresh);
    connect(slots_widget, &SaveSlotsWidget::DataChanged, profile, &DataWidget::scan);
    ui->pages->addTab(saves, tr("Saves"));

    resize(std::max(width(), 560), std::max(height(), 560));
}

DataDialog::~DataDialog() = default;

DataWidget::DataWidget(FrontendCommon::DataManager::DataDir data_dir,
                       QtCommon::StringLookup::StringKey tooltip, const QString& exportName,
                       QWidget* parent)
    : QWidget(parent), ui(std::make_unique<Ui::DataWidget>()), m_dir(data_dir),
      m_exportName(exportName) {
    ui->setupUi(this);

    ui->tooltip->setText(QtCommon::StringLookup::Lookup(tooltip));

    ui->clear->setIcon(QIcon::fromTheme(QStringLiteral("user-trash")));
    ui->open->setIcon(QIcon::fromTheme(QStringLiteral("folder")));
    ui->upload->setIcon(QIcon::fromTheme(QStringLiteral("upload")));
    ui->download->setIcon(QIcon::fromTheme(QStringLiteral("download")));

    connect(ui->clear, &QPushButton::clicked, this, &DataWidget::clear);
    connect(ui->open, &QPushButton::clicked, this, &DataWidget::open);
    connect(ui->upload, &QPushButton::clicked, this, &DataWidget::upload);
    connect(ui->download, &QPushButton::clicked, this, &DataWidget::download);

    scan();
}

void DataWidget::clear() {
    std::optional<std::string> user_id = selectProfile();
    if (!user_id)
        return;
    QtCommon::Content::ClearDataDir(m_dir, user_id.value());
    scan();
    emit DataChanged();
}

void DataWidget::open() {
    std::optional<std::string> user_id = selectProfile();
    if (!user_id)
        return;
    const auto path =
        QString::fromStdString(FrontendCommon::DataManager::GetDataDirString(m_dir, *user_id));
    LOG_INFO(Frontend, "Opening data folder {}", path.toStdString());
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(path))) {
        QMessageBox::warning(this, tr("Open Folder"),
                             tr("No file manager could open the folder:\n%1").arg(path));
    }
}

void DataWidget::upload() {
    std::optional<std::string> user_id = selectProfile();
    if (!user_id)
        return;
    if (m_dir == FrontendCommon::DataManager::DataDir::Saves) {
        std::string error;
        if (!MarkSaveSlots(*user_id, &error)) {
            QMessageBox::warning(this, tr("Export"),
                                 tr("The saves were not exported: their save slots could not be "
                                    "marked, and an import would misplace them.\n\n%1")
                                     .arg(QString::fromStdString(error)));
            return;
        }
    }
    QtCommon::Content::ExportDataDir(m_dir, user_id.value(), m_exportName);
}

void DataWidget::download() {
    std::optional<std::string> user_id = selectProfile();
    if (!user_id)
        return;
    QtCommon::Content::ImportDataDir(m_dir, *user_id, [this, user_id = *user_id] {
        std::string error;
        if (m_dir == FrontendCommon::DataManager::DataDir::Saves &&
            !RecoverSaveSlots(user_id, &error)) {
            QMessageBox::warning(this, tr("Import"),
                                 tr("The saves were imported, but their save slots could not be "
                                    "checked. Import them again to retry.\n\n%1")
                                     .arg(QString::fromStdString(error)));
        }
        scan();
        emit DataChanged();
    });
}

bool DataWidget::ForEachTitle(const std::string& user_id, const std::function<void(u64)>& visit,
                              std::string* error) const {
    namespace fs = std::filesystem;
    const auto dir = FrontendCommon::DataManager::GetDataDir(m_dir, user_id);
    std::error_code ec;
    fs::directory_iterator it{dir, ec};
    // A profile without saves has no directory.
    if (ec == std::errc::no_such_file_or_directory) {
        return true;
    }
    for (const fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
        const auto name = Common::FS::PathToUTF8String(it->path().filename());
        u64 title_id{};
        const auto [ptr, error] =
            std::from_chars(name.data(), name.data() + name.size(), title_id, 16);
        if (name.size() == 16 && error == std::errc{} && ptr == name.data() + name.size()) {
            visit(title_id);
        }
    }
    if (ec && error) {
        *error =
            fmt::format("Could not list {}: {}", Common::FS::PathToUTF8String(dir), ec.message());
    }
    return !ec;
}

// Imported saves need slot state on this install, or moving into the active slot.
bool DataWidget::RecoverSaveSlots(const std::string& user_id, std::string* error) {
    const auto save_root = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);
    // Keep going after a failed title and report the first failure.
    std::string recover_error;
    const bool listed = ForEachTitle(
        user_id,
        [&](u64 title_id) {
            std::string title_error;
            FileSys::SaveSlots::RecoverImportedSave(save_root, title_id, user_id, &title_error);
            if (!title_error.empty() && recover_error.empty()) {
                recover_error = std::move(title_error);
            }
        },
        error);
    if (listed && !recover_error.empty() && error) {
        *error = recover_error;
    }
    return listed && recover_error.empty();
}

// A profile's first save under slots has no marker yet. The export must carry one, or the
// import cannot tell its slot from game data.
bool DataWidget::MarkSaveSlots(const std::string& user_id, std::string* error) {
    const auto save_root = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);
    bool ok = true;
    const bool listed = ForEachTitle(
        user_id,
        [&](u64 title_id) {
            if (ok && FileSys::SaveSlots::GetState(save_root, title_id).enabled) {
                ok = FileSys::SaveSlots::Enable(save_root, title_id, error);
            }
        },
        error);
    return listed && ok;
}

void DataWidget::scan() {
    ui->size->setText(tr("Calculating..."));

    QFutureWatcher<u64>* watcher = new QFutureWatcher<u64>(this);

    connect(watcher, &QFutureWatcher<u64>::finished, this, [=, this]() {
        u64 size = watcher->result();
        ui->size->setText(
            QString::fromStdString(FrontendCommon::DataManager::ReadableBytesSize(size)));
        watcher->deleteLater();
    });

    watcher->setFuture(
        QtConcurrent::run([this]() { return FrontendCommon::DataManager::DataDirSize(m_dir); }));
}

std::optional<std::string> DataWidget::selectProfile() {
    std::string user_id{};
    if (m_dir == FrontendCommon::DataManager::DataDir::Saves) {
        user_id = GetProfileIDString();
        if (user_id.empty())
            return std::nullopt;
    }

    return user_id;
}
