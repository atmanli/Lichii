// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QCheckBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QLockFile>
#include <QSaveFile>
#include <QtConcurrent/QtConcurrentRun>

#include "common/settings.h"
#include "lichii/configuration/graphics_panel_widgets.h"
#include "lichii/configuration/lsfg4_panel.h"
#include "lichii/configuration/lsfg4_steam.h"
#include "lichii/configuration/shared_widget.h"
#include "lichii/spotlight/confirm.h"
#include "lichii/spotlight/settings_page.h"
#include "qt_common/abstract/file_picker.h"
#include "video_core/frame_gen/lossless_dll.h"

namespace {

using GraphicsPanel::Tone;
using VideoCore::FrameGen::LosslessStatus;
using VideoCore::FrameGen::ReadLsfg4Model;

struct ScanResult {
    LosslessStatus installed;
    QString source;
    bool found = false;
    bool identical = false;
};

ScanResult FindModel(const QString& destination) {
    std::vector<u8> installed;
    ScanResult result{ReadLsfg4Model(QFileInfo(destination).filesystemFilePath(), installed), {}};
    for (const QString& path : Lsfg4::FindSteamModels(Lsfg4::SteamRoots())) {
        result.found = true;
        std::vector<u8> candidate;
        if (ReadLsfg4Model(QFileInfo(path).filesystemFilePath(), candidate) == LosslessStatus::Ok) {
            result.source = path;
            result.identical = result.installed == LosslessStatus::Ok && installed == candidate;
            break;
        }
    }
    return result;
}

} // namespace

Lsfg4Panel::Lsfg4Panel(QWidget* parent)
    : QWidget(parent),
      destination(QFileInfo(VideoCore::FrameGen::GetLosslessDllPath()).filePath()) {
    using Spotlight::PillButton;
    GraphicsPanel::RuntimeCard card(this, tr("LSFG 4.0 model"),
                                    tr("Shared by all games. Requires Vulkan and SDR output."),
                                    QStringLiteral("lightning"));
    status = card.status;
    requirements = new GraphicsPanel::Notice;
    requirements->hide();
    card.body->addWidget(requirements);
    steam = new PillButton(tr("Import from Steam"), QStringLiteral("download-simple"),
                           PillButton::Kind::Accent, 34);
    browse =
        new PillButton(tr("Browse…"), QStringLiteral("folder-open"), PillButton::Kind::Control, 34);
    card.actions->addWidget(steam);
    card.actions->addWidget(browse);
    card.actions->addStretch();
    connect(steam, &QAbstractButton::clicked, this, [this] {
        if (steam_path.isEmpty()) {
            Scan();
        } else {
            Import(steam_path);
        }
    });
    connect(browse, &QAbstractButton::clicked, this, [this] {
        const auto path = QtCommon::FilePicker::ChooseOpenFile(
            this, tr("Import Lossless.dll"),
            steam_path.isEmpty() ? QString{} : QFileInfo(steam_path).absolutePath(),
            tr("DLL files (*.dll *.DLL);;All files (*)"));
        if (!path.isEmpty()) {
            Import(path);
        }
    });
}

void Lsfg4Panel::SetRequirements(Settings::RendererBackend backend, Settings::HdrMode hdr,
                                 bool locked_) {
    locked = locked_;
    QString warning;
    if (locked) {
        warning = tr("Stop emulation before changing the model.");
    } else if (backend != Settings::RendererBackend::Vulkan) {
        warning = tr("Select Vulkan to use LSFG 4.0.");
    } else if (hdr == Settings::HdrMode::On) {
        warning = tr("Turn HDR off to use LSFG 4.0.");
    } else if (hdr == Settings::HdrMode::Auto) {
        warning = tr("Auto HDR can enable HDR output. Turn HDR off to ensure SDR.");
    }
    requirements->SetMessage(warning, Tone::Warning);
    requirements->setVisible(!warning.isEmpty());
    steam->setEnabled(!locked && !scanning && !identical);
    browse->setEnabled(!locked && !scanning);
}

void Lsfg4Panel::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    Scan();
}

void Lsfg4Panel::Scan() {
    if (scanning) {
        return;
    }
    scanning = true;
    steam->setEnabled(false);
    browse->setEnabled(false);
    status->SetMessage(tr("Checking the installed model and Steam libraries…"));
    auto* watcher = new QFutureWatcher<ScanResult>(this);
    connect(watcher, &QFutureWatcher<ScanResult>::finished, this, [this, watcher] {
        const auto result = watcher->result();
        watcher->deleteLater();
        scanning = false;
        steam_path = result.source;
        steam->setToolTip(QDir::toNativeSeparators(steam_path).toHtmlEscaped());
        steam->setText(steam_path.isEmpty() ? tr("Scan Steam again") : tr("Import from Steam"));
        identical = result.identical;
        steam->setEnabled(!locked && !identical);
        browse->setEnabled(!locked);
        if (result.installed == LosslessStatus::Ok) {
            status->SetMessage(tr("LSFG 4.0 model ready."), Tone::Ready, destination);
        } else if (!steam_path.isEmpty()) {
            status->SetMessage(
                tr("Found a compatible Lossless.dll in Steam. Import it to use LSFG 4.0."),
                Tone::Info, steam_path);
        } else if (result.installed == LosslessStatus::UnreadableFile) {
            status->SetMessage(tr("Cannot read the installed Lossless.dll. Choose another file."),
                               Tone::Error);
        } else if (result.found || result.installed == LosslessStatus::MissingShaders) {
            status->SetMessage(tr("No supported 4.0 model in Lossless.dll. Update Lossless Scaling "
                                  "in Steam or choose another file."),
                               Tone::Warning);
        } else {
            status->SetMessage(tr("Model missing. Install Lossless Scaling in Steam or browse to "
                                  "your Lossless.dll."),
                               Tone::Warning);
        }
    });
    watcher->setFuture(QtConcurrent::run(FindModel, destination));
}

void Lsfg4Panel::Import(const QString& path) {
    // Validate the exact bytes being saved, even if Steam updated the file since the scan.
    std::vector<u8> bytes;
    const auto result = ReadLsfg4Model(QFileInfo(path).filesystemFilePath(), bytes);
    if (result != LosslessStatus::Ok) {
        status->SetMessage(result == LosslessStatus::MissingShaders
                               ? tr("This file has no supported LSFG 4.0 model. Choose "
                                    "Lossless.dll from the latest Steam release.")
                               : tr("Cannot read this file. Choose a readable Lossless.dll."),
                           Tone::Error);
        return;
    }
    // Keep inspection, confirmation, backup and replacement together across instances.
    if (!QDir().mkpath(QFileInfo(destination).absolutePath())) {
        status->SetMessage(tr("Could not create the model folder. Check folder permissions."),
                           Tone::Error);
        return;
    }
    QLockFile lock(destination + QStringLiteral(".lock"));
    lock.setStaleLockTime(0); // The replacement dialog may stay open indefinitely.
    if (!lock.tryLock(0)) {
        status->SetMessage(lock.error() == QLockFile::LockFailedError
                               ? tr("Another import is in progress. Try again when it finishes.")
                               : tr("Could not lock the model file. Check folder permissions."),
                           Tone::Error);
        return;
    }
    const QFileInfo target(destination);
    if (target.isSymLink()) {
        status->SetMessage(
            tr("The installed Lossless.dll is a link. Replace it manually in the user folder."),
            Tone::Error);
        return;
    }
    if (target.exists()) {
        std::vector<u8> existing;
        if (ReadLsfg4Model(target.filesystemFilePath(), existing) == LosslessStatus::Ok &&
            existing == bytes) {
            status->SetMessage(tr("This LSFG 4.0 model is already installed."), Tone::Ready,
                               destination);
            return;
        }
        Spotlight::ConfirmDialog confirm(
            this, tr("Replace Lossless.dll?"),
            tr("All games and the original LSFG use this file. A backup will be saved in the same "
               "folder. This change takes effect immediately."),
            tr("Replace"), QStringLiteral("download-simple"));
        if (confirm.exec() != QDialog::Accepted) {
            return;
        }
        QString backup = destination + QStringLiteral(".bak");
        for (int i = 1; QFileInfo::exists(backup); ++i) {
            backup = destination + QStringLiteral(".bak.%1").arg(i);
        }
        if (!target.isFile() || !QFile::copy(destination, backup)) {
            status->SetMessage(tr("Could not back up Lossless.dll. The existing file was kept."),
                               Tone::Error);
            return;
        }
    }
    QSaveFile output(destination);
    const auto size = static_cast<qint64>(bytes.size());
    if (!output.open(QIODevice::WriteOnly) ||
        output.write(reinterpret_cast<const char*>(bytes.data()), size) != size ||
        !output.commit()) {
        status->SetMessage(tr("Could not save Lossless.dll. Check the user folder permissions."),
                           Tone::Error, output.errorString());
        return;
    }
    Scan();
}

void Lsfg4Panel::AddToSettings(Spotlight::SettingsPage* page, int category, QWidget* graphics,
                               bool locked) {
    using Spotlight::SettingsPage;
    const auto& values = Settings::values;
    const auto* enabled = SettingsPage::Editor(graphics, values.frame_gen);
    const auto* type = SettingsPage::Editor(graphics, values.frame_gen_type);
    if (!enabled || !enabled->checkbox || !type || !type->combobox) {
        return;
    }
    auto* panel = new Lsfg4Panel(page);
    if (!page->AddAdvancedWidget(category, QStringLiteral("lsfg4_model"), panel,
                                 tr("LSFG 4.0 model Lossless.dll Steam import"))) {
        return;
    }
    const auto* renderer = SettingsPage::Editor(graphics, values.renderer_backend);
    const auto* hdr = SettingsPage::Editor(graphics, values.hdr_mode);
    const auto update = [=] {
        const bool visible =
            enabled->checkbox->isChecked() && type->combobox->currentData().toUInt() ==
                                                  static_cast<u32>(Settings::FrameGenType::Lsfg4);
        panel->SetRequirements(
            renderer && renderer->combobox
                ? static_cast<Settings::RendererBackend>(renderer->combobox->currentData().toUInt())
                : Settings::values.renderer_backend.GetValue(),
            hdr && hdr->combobox
                ? static_cast<Settings::HdrMode>(hdr->combobox->currentData().toUInt())
                : Settings::values.hdr_mode.GetValue(),
            locked);
        page->SetAdvancedWidgetVisible(category, panel, visible);
    };
    connect(enabled->checkbox, &QCheckBox::toggled, panel, update);
    for (const auto* editor : {type, renderer, hdr}) {
        if (editor && editor->combobox) {
            connect(editor->combobox, &QComboBox::currentIndexChanged, panel, update);
        }
    }
    update();
}

void Lsfg4Panel::OpenDialog(QWidget* parent) {
    QDialog dialog(parent);
    auto* root = GraphicsPanel::DialogLayout(&dialog, tr("Frame generation"), 520);
    auto* panel = new Lsfg4Panel(&dialog);
    panel->SetRequirements(Settings::values.renderer_backend.GetValue(),
                           Settings::values.hdr_mode.GetValue(), false);
    root->addWidget(panel);
    GraphicsPanel::DialogButtons(root, &dialog, tr("Close"), {});
    dialog.exec();
}
