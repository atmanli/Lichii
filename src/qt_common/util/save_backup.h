// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <QDateTime>
#include <QString>

#include "common/common_types.h"

// Zip backups of one game's saves: every profile's and the device save of the active slot. They
// live in <data dir>/save_backups/<TITLE ID>/.
namespace QtCommon::SaveBackup {

struct Backup {
    std::filesystem::path path;
    QDateTime time;
    QString slot;
};

struct BackupInfo {
    u64 title_id{};
    /// The slot it was made from.
    std::string slot;
    /// Profile directories of the account saves it holds, without the device save.
    std::vector<std::string> profiles;
};

struct RestoreOptions {
    /// The slot to replace; the active one if unset.
    std::optional<std::string> slot;
    /// This install's profile directories (32 hex digits). A backup made on another install holds
    /// saves of profiles it does not have: those go to `profile`. Unset keeps the backup's
    /// profiles.
    std::vector<std::string> profiles;
    std::string profile;
};

std::filesystem::path BackupDirectory(u64 title_id);

/// Zips a slot, the active one by default, into BackupDirectory. Safe while the game is paused.
std::optional<std::filesystem::path> Create(u64 title_id, std::string* error = nullptr,
                                            const QString& suffix = {},
                                            const std::optional<std::string>& slot = {});

/// Zips a slot into the given file, in the same format as Create.
bool Export(u64 title_id, const std::string& slot, const std::filesystem::path& zip,
            std::string* error = nullptr);

/// Reads which game and slot a backup holds.
std::optional<BackupInfo> Inspect(const std::filesystem::path& zip, std::string* error = nullptr);

/// Newest first.
std::vector<Backup> List(u64 title_id);

/// Replaces a slot with a backup, after backing it up. The game must be stopped.
bool Restore(u64 title_id, const std::filesystem::path& backup, std::string* error = nullptr,
             const RestoreOptions& options = {});

} // namespace QtCommon::SaveBackup
