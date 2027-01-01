// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The NVIDIA DLSS panel on Linux, where DLSS is one file besides NVIDIA's driver. Windows needs
// NVIDIA Streamline's files too (nvidia_dlss_panel.cpp).

#if defined(EGLANTINE_STREAMLINE) && defined(__linux__)

#include "common/httplib.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <system_error>

#include <QApplication>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QSaveFile>
#include <QUrl>
#include <fmt/format.h>

#include "common/common_types.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/net/ca_store.h"
#include "common/scope_exit.h"
#include "lichii/configuration/graphics_panel_widgets.h"
#include "lichii/configuration/nvidia_dlss_panel.h"
#include "lichii/configuration/runtime_fetch.h"
#include "video_core/vulkan_common/streamline.h"

namespace {

namespace Streamline = Vulkan::Streamline;

constexpr const char* PROJECT_PAGE = "https://github.com/NVIDIA/DLSS";
constexpr const char* DOWNLOAD_HOST = "https://raw.githubusercontent.com";
// The commit of NVIDIA's 310.9.16 release
constexpr const char* DOWNLOAD_PATH = "/NVIDIA/DLSS/9981c6350dc58c0ce21f024fd65e31e851c31689/";
constexpr const char* LICENSE_ENTRY = "LICENSE.txt";
constexpr const char* LICENSE_FILE = "NVIDIA-DLSS-LICENSE.txt";
// The licence text has about 27 KB.
constexpr u64 LICENSE_LIMIT = 1 << 20;
constexpr const char* MODEL_ENTRY = "lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so.310.9.16";
constexpr const char* MODEL_FILE = "libnvidia-ngx-dlss.so.310.9.16";
constexpr u64 MODEL_SIZE = 59481944;
constexpr const char* MODEL_SHA256 =
    "30982c937afed85c96b8d313323de9a650a2eec6de1bb0f714b21750f4ce98f6";

QString Tr(const char* text) {
    return QCoreApplication::translate("NvidiaDlssPanel", text);
}

QString PathText(const std::filesystem::path& path) {
    return QString::fromStdString(Common::FS::PathToUTF8String(path));
}

QString UnusableFolder(const std::filesystem::path& folder) {
    return Tr("NVIDIA's driver can't open this folder, because its path has letters outside ASCII, "
              "such as é: %1\nMove Lichii's user folder, or put NVIDIA's file in another folder "
              "and set EDEN_STREAMLINE_DIR to it.")
        .arg(PathText(folder));
}

/// GETs one file of NVIDIA's repository, of `limit` bytes at most. `progress` gets the bytes
/// received so far and returns false to cancel. Empty with `error` set on failure.
std::optional<std::string> Fetch(const char* entry, u64 limit, std::string& error,
                                 const std::function<bool(u64)>& progress) {
    httplib::Client client{DOWNLOAD_HOST};
    client.set_connection_timeout(30);
    client.set_read_timeout(30);
    Common::Net::ConfigureCaStore(client);
    return GraphicsPanel::FetchResponsive(client, fmt::format("{}{}", DOWNLOAD_PATH, entry), error,
                                          progress, limit);
}

/// Whether the request behind `dialog` goes on: until the dialog is dismissed. A cancelled request
/// still has to end, and the dialog shows again for that time, so that the window behind it
/// stays blocked and nothing starts a second download.
bool GoOn(GraphicsPanel::RuntimeProgress& dialog) {
    if (!dialog.WasCanceled()) {
        return true;
    }
    dialog.show();
    return false;
}

bool Save(const std::filesystem::path& path, const std::string& contents, std::string& error) {
    QSaveFile file(PathText(path));
    const auto size = static_cast<qint64>(contents.size());
    if (!file.open(QIODevice::WriteOnly) || file.write(contents.data(), size) != size ||
        !file.commit()) {
        error = fmt::format("could not save {}: {}", Common::FS::PathToUTF8String(path),
                            file.errorString().toStdString());
        return false;
    }
    return true;
}

} // Anonymous namespace

NvidiaDlssPanel::NvidiaDlssPanel(QWidget* parent) : QWidget(parent) {
    using namespace GraphicsPanel;
    RuntimeCard card(this, Tr("NVIDIA DLSS"), Tr("Linux · NVIDIA driver"),
                     QStringLiteral("graphics-card"));
    status = card.status;
    auto* options = new QVBoxLayout;
    options->setObjectName(QStringLiteral("dlssRuntimeOptions"));
    options->setSpacing(8);
    card.body->addLayout(options);
    card.ProjectLink(Tr("DLSS project"), QUrl(QString::fromLatin1(PROJECT_PAGE)))
        ->setToolTip(Tr("NVIDIA's DLSS repository on GitHub. The file is in "
                        "lib/Linux_x86_64/rel."));
    auto* folder_button = new PillButton(Tr("Open Folder"), QStringLiteral("folder-open"),
                                         PillButton::Kind::Control, 34);
    card.actions->addWidget(folder_button);
    card.actions->addStretch();
    download_button = new PillButton(Tr("Download"), QStringLiteral("download-simple"),
                                     PillButton::Kind::Accent, 34);
    download_button->setToolTip(Tr("Download from NVIDIA (59 MB)"));
    card.actions->addWidget(download_button);
    connect(download_button, &QAbstractButton::clicked, this, [this] { Download(); });
    connect(folder_button, &QAbstractButton::clicked, this, [] {
        const std::filesystem::path folder = Streamline::FindDlssFiles().folder;
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        QDesktopServices::openUrl(QUrl::fromLocalFile(PathText(folder)));
    });
    Refresh();
}

void NvidiaDlssPanel::showEvent(QShowEvent* event) {
    Refresh();
    QWidget::showEvent(event);
}

void NvidiaDlssPanel::Refresh() {
    using GraphicsPanel::Tone;
    const Streamline::DlssFiles files = Streamline::FindDlssFiles();
    const bool ready = !files.model.empty() && !files.unusable_folder;
    if (files.unusable_folder) {
        status->SetMessage(Tr("NVIDIA's driver can't open the DLSS folder."), Tone::Warning,
                           UnusableFolder(files.folder));
    } else {
        const QString details =
            ready
                ? Tr("Found DLSS %1. NVIDIA's driver starts it with the game, and the log says "
                     "why if it can't. DLSS and the settings below apply only when a game uses "
                     "its own DLSS, and in The Legend of Zelda: Ocarina of Time. While DLSS runs, "
                     "the status bar shows DLSS, its mode and its preset.")
                      .arg(QString::fromStdString(files.model_version))
                : Tr("One file needed: NVIDIA DLSS (%1). Until then, games use AMD FSR 3.1 "
                     "or their own upscaler.")
                      .arg(QString::fromLatin1(MODEL_FILE));
        status->SetMessage(
            ready ? Tr("Installed · DLSS file found") : Tr("NVIDIA DLSS file missing."),
            ready ? Tone::Ready : Tone::Warning,
            details + QLatin1Char('\n') + Tr("Folder: %1").arg(PathText(files.folder)));
    }
    download_button->setEnabled(!ready);
}

void NvidiaDlssPanel::SetFrameGenWanted(bool wanted) {
    // Linux has no DLSS Frame Generation (HAS_DLSSG), so there are no files to list for it.
    frame_gen_wanted = wanted;
}

void NvidiaDlssPanel::Download() {
    // A click that was waiting behind Cancel arrives while the cancelled request still ends.
    static bool downloading{};
    if (downloading) {
        return;
    }
    downloading = true;
    SCOPE_EXIT {
        downloading = false;
    };
    if (const Streamline::DlssFiles files = Streamline::FindDlssFiles(); files.unusable_folder) {
        GraphicsPanel::ShowResult(this, Tr("NVIDIA DLSS"), UnusableFolder(files.folder),
                                  GraphicsPanel::Tone::Error);
        return;
    }
    const std::filesystem::path folder = Streamline::UserFolder();
    const auto fail = [this](const std::string& error) {
        LOG_ERROR(Frontend, "NVIDIA DLSS download failed: {}", error);
        GraphicsPanel::ShowResult(
            this, Tr("NVIDIA DLSS"),
            Tr("Could not download NVIDIA's files: %1").arg(QString::fromStdString(error)),
            GraphicsPanel::Tone::Error);
        Refresh();
    };

    std::string error;
    std::optional<std::string> licence;
    {
        GraphicsPanel::RuntimeProgress busy(this, Tr("NVIDIA DLSS"),
                                            Tr("Contacting NVIDIA's download..."));
        busy.show();
        QApplication::processEvents();
        licence = Fetch(LICENSE_ENTRY, LICENSE_LIMIT, error, [&busy](u64) { return GoOn(busy); });
        if (busy.WasCanceled()) {
            return;
        }
    }
    if (!licence || licence->empty()) {
        fail(error.empty() ? "could not retrieve NVIDIA's licence text" : error);
        return;
    }
    if (!GraphicsPanel::ConfirmDownload(
            this, Tr("Download NVIDIA DLSS"),
            Tr("Lichii will download %1 from NVIDIA's DLSS repository on GitHub into %2.\n\n"
               "The file is NVIDIA's, under NVIDIA's licence terms below.")
                .arg(QString::fromLatin1(MODEL_FILE), PathText(folder)),
            QString::fromStdString(*licence), Tr("Cancel"), Tr("Accept and Download"))) {
        return;
    }

    GraphicsPanel::RuntimeProgress progress(this, Tr("NVIDIA DLSS"),
                                            Tr("Downloading NVIDIA's DLSS files..."), Tr("Cancel"));
    progress.show();
    QApplication::processEvents();
    const std::optional<std::string> model =
        Fetch(MODEL_ENTRY, MODEL_SIZE, error, [&progress](u64 received) {
            progress.SetValue(static_cast<int>(received * 1000 / MODEL_SIZE));
            return GoOn(progress);
        });
    if (progress.WasCanceled()) {
        return;
    }
    progress.close();
    if (!model) {
        fail(error);
        return;
    }
    if (model->size() != MODEL_SIZE ||
        QCryptographicHash::hash(QByteArrayView{*model}, QCryptographicHash::Sha256).toHex() !=
            QByteArrayView{MODEL_SHA256}) {
        fail(fmt::format("{} is not the file NVIDIA released", MODEL_FILE));
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (!Save(folder / LICENSE_FILE, *licence, error) ||
        !Save(folder / MODEL_FILE, *model, error)) {
        fail(error);
        return;
    }
    LOG_INFO(Frontend, "Downloaded {} from NVIDIA's DLSS repository",
             Common::FS::PathToUTF8String(folder / MODEL_FILE));
    Refresh();
    GraphicsPanel::ShowResult(this, Tr("NVIDIA DLSS"),
                              Tr("NVIDIA's DLSS file is installed in %1. NVIDIA's driver decides at "
                                 "the next game start whether DLSS runs on this PC.")
                                  .arg(PathText(folder)),
                              GraphicsPanel::Tone::Ready);
}

#endif
