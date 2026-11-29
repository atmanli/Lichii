// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <charconv>
#include <fstream>
#include <random>
#include <system_error>

#include <QFileInfo>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/file_sys/save_slots.h"
#include "qt_common/util/compress.h"
#include "qt_common/util/save_backup.h"

namespace QtCommon::SaveBackup {

namespace {

namespace fs = std::filesystem;
namespace SaveSlots = FileSys::SaveSlots;

constexpr const char* InfoFileName = "lichii_save_backup.txt";
const QString TimeFormat = QStringLiteral("yyyy-MM-dd HH-mm-ss");

struct TempDirectory {
    TempDirectory() {
        path =
            fs::temp_directory_path() / fmt::format("lichii_save_backup_{:016x}",
                                                    std::random_device{}() * 0x9E3779B97F4A7C15ULL);
        std::error_code ec;
        fs::create_directories(path, ec);
    }
    ~TempDirectory() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    fs::path path;
};

bool Fail(std::string* error, std::string message) {
    LOG_ERROR(Frontend, "Save backup: {}", message);
    if (error) {
        *error = std::move(message);
    }
    return false;
}

QString PathToQString(const fs::path& path) {
    return QString::fromStdString(Common::FS::PathToUTF8String(path));
}

/// Whether a save directory holds data. A missing directory is an empty slot; other errors fail.
std::optional<bool> HasData(const fs::path& path, std::string* error) {
    std::error_code ec;
    if (!fs::exists(path, ec) && !ec) {
        return false;
    }
    const bool empty = !ec && fs::is_empty(path, ec);
    if (ec) {
        Fail(error, fmt::format("Could not read {}: {}", Common::FS::PathToUTF8String(path),
                                ec.message()));
        return std::nullopt;
    }
    return !empty;
}

/// Saves never hold links, and the extractor would follow one out of the staging directory.
bool HasSymbolicLinks(const fs::path& zip_path) {
    QuaZip zip(PathToQString(zip_path));
    if (!zip.open(QuaZip::mdUnzip)) {
        return false;
    }
    const auto entries = zip.getFileInfoList64();
    return std::any_of(entries.begin(), entries.end(),
                       [](const QuaZipFileInfo64& entry) { return entry.isSymbolicLink(); });
}

std::optional<BackupInfo> ReadInfo(const fs::path& info_file) {
    std::ifstream in{info_file, std::ios::binary};
    std::string line;
    std::optional<BackupInfo> info;
    std::string slot;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.starts_with("title=")) {
            u64 title{};
            const auto* const begin = line.data() + 6;
            const auto* const end = line.data() + line.size();
            const auto [ptr, ec] = std::from_chars(begin, end, title, 16);
            if (ec == std::errc{} && ptr != begin) {
                info = BackupInfo{.title_id = title, .slot = {}, .profiles = {}};
            }
        } else if (line.starts_with("slot=")) {
            slot = line.substr(5);
        }
    }
    if (info) {
        info->slot = std::move(slot);
    }
    return info;
}

/// Extracts a backup and reads its info file.
std::optional<BackupInfo> Extract(const fs::path& zip, const fs::path& destination,
                                  std::string* error) {
    if (HasSymbolicLinks(zip)) {
        Fail(error, "This file is not a Lichii save backup.");
        return std::nullopt;
    }
    if (Compress::extractDir(PathToQString(zip), PathToQString(destination),
                             [](std::size_t, std::size_t) { return true; })
            .isEmpty()) {
        Fail(error, "The backup could not be read.");
        return std::nullopt;
    }
    auto info = ReadInfo(destination / InfoFileName);
    if (!info) {
        Fail(error, "This file is not a Lichii save backup.");
    }
    return info;
}

/// Legacy account saves sit in user/save/0000000000000000/<profile>/<title>.
std::optional<std::string> ProfileOf(const fs::path& relative) {
    std::vector<std::string> parts;
    for (const auto& part : relative) {
        parts.push_back(Common::FS::PathToUTF8String(part));
    }
    if (parts.size() == 5 && parts[0] == "user" && parts[1] == "save" &&
        parts[2] == "0000000000000000" && parts[3].size() == 32) {
        return parts[3];
    }
    return std::nullopt;
}

/// Copies a save tree. Directories get default permissions: fs::copy keeps a read-only
/// directory read-only and then cannot copy its files.
void CopyTree(const fs::path& from, const fs::path& to, std::error_code& ec) {
    fs::create_directories(to, ec);
    for (fs::recursive_directory_iterator it{from, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto destination = to / it->path().lexically_relative(from);
        std::error_code type_ec;
        if (it->is_directory(type_ec)) {
            fs::create_directories(destination, ec);
        } else if (!type_ec) {
            fs::copy_file(it->path(), destination, fs::copy_options::overwrite_existing, ec);
        }
        if (!ec && type_ec) {
            ec = type_ec;
        }
        if (ec) {
            return;
        }
    }
}

bool IsDeviceProfile(const std::string& profile) {
    return std::all_of(profile.begin(), profile.end(), [](char c) { return c == '0'; });
}

} // Anonymous namespace

fs::path BackupDirectory(u64 title_id) {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "save_backups" /
           fmt::format("{:016X}", title_id);
}

bool Export(u64 title_id, const std::string& slot, const fs::path& zip, std::string* error) {
    const auto save_root = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);

    TempDirectory staging;
    bool has_data = false;
    std::string list_error;
    const auto dirs = SaveSlots::GetSaveDirectories(save_root, title_id, slot, &list_error);
    if (!list_error.empty()) {
        return Fail(error, list_error);
    }
    for (const auto& dir : dirs) {
        const auto data = HasData(dir.path, error);
        if (!data) {
            return false;
        }
        if (!*data) {
            continue;
        }
        std::error_code ec;
        const auto target = staging.path / dir.relative;
        fs::create_directories(target.parent_path(), ec);
        CopyTree(dir.path, target, ec);
        if (ec) {
            return Fail(error, fmt::format("Could not copy {}: {}",
                                           Common::FS::PathToUTF8String(dir.path), ec.message()));
        }
        has_data = true;
    }
    if (!has_data) {
        return Fail(error, fmt::format("{} has no save data yet.", slot));
    }
    {
        std::ofstream info{staging.path / InfoFileName, std::ios::binary};
        info << fmt::format("title={:016X}\nslot={}\n", title_id, slot);
        info.flush();
        if (!info) {
            return Fail(error, "Could not write the backup's description.");
        }
    }

    if (!Compress::compressDir(PathToQString(zip), PathToQString(staging.path), Compress::Options(),
                               [](std::size_t, std::size_t) { return true; })) {
        return Fail(error, fmt::format("Could not write {}", Common::FS::PathToUTF8String(zip)));
    }
    LOG_INFO(Frontend, "Backed up {} of {:016X} to {}", slot, title_id,
             Common::FS::PathToUTF8String(zip));
    return true;
}

std::optional<fs::path> Create(u64 title_id, std::string* error, const QString& suffix,
                               const std::optional<std::string>& slot) {
    const auto save_root = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);
    const auto name = slot ? *slot : SaveSlots::GetState(save_root, title_id).active;

    const auto directory = BackupDirectory(title_id);
    std::error_code ec;
    fs::create_directories(directory, ec);
    const QString base_name = QDateTime::currentDateTime().toString(TimeFormat) +
                              QStringLiteral(" - ") + QString::fromStdString(name) + suffix;
    fs::path zip = directory / QString(base_name + QStringLiteral(".zip")).toStdU16String();
    for (int i = 2; fs::exists(zip); ++i) {
        zip = directory / QString(base_name + QStringLiteral(" (%1).zip").arg(i)).toStdU16String();
    }
    if (!Export(title_id, name, zip, error)) {
        return std::nullopt;
    }
    return zip;
}

std::optional<BackupInfo> Inspect(const fs::path& zip, std::string* error) {
    TempDirectory staging;
    auto info = Extract(zip, staging.path, error);
    if (info) {
        for (const auto& save : SaveSlots::GetSaveDirectories(staging.path, info->title_id)) {
            if (const auto profile = ProfileOf(save.relative);
                profile && !IsDeviceProfile(*profile)) {
                info->profiles.push_back(*profile);
            }
        }
    }
    return info;
}

std::vector<Backup> List(u64 title_id) {
    std::vector<Backup> out;
    std::error_code ec;
    for (fs::directory_iterator it{BackupDirectory(title_id), ec}, end; !ec && it != end;
         it.increment(ec)) {
        if (!it->is_regular_file(ec) || it->path().extension() != ".zip") {
            continue;
        }
        const QString name = QString::fromStdU16String(it->path().stem().u16string());
        Backup backup{.path = it->path(), .time = {}, .slot = name};
        backup.time = QDateTime::fromString(name.left(TimeFormat.size()), TimeFormat);
        if (backup.time.isValid() &&
            name.mid(TimeFormat.size()).startsWith(QStringLiteral(" - "))) {
            backup.slot = name.mid(TimeFormat.size() + 3);
        } else {
            backup.time = QFileInfo(PathToQString(it->path())).lastModified();
        }
        out.push_back(std::move(backup));
    }
    std::sort(out.begin(), out.end(),
              [](const Backup& a, const Backup& b) { return a.time > b.time; });
    return out;
}

bool Restore(u64 title_id, const fs::path& backup, std::string* error,
             const RestoreOptions& options) {
    TempDirectory staging;
    const auto info = Extract(backup, staging.path, error);
    if (!info) {
        return false;
    }
    if (info->title_id != title_id) {
        return Fail(error,
                    fmt::format("This backup belongs to another game ({:016X}).", info->title_id));
    }
    const auto saves = SaveSlots::GetSaveDirectories(staging.path, title_id);
    if (saves.empty()) {
        return Fail(error, "The backup holds no saves.");
    }

    const auto save_root = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);
    // Settle the existing directories first: game data in an unmarked one moves into the active
    // slot, and every one gets a marker, so marking a new one below cannot adopt stray data.
    if (SaveSlots::GetState(save_root, title_id).enabled) {
        std::string enable_error;
        if (!SaveSlots::Enable(save_root, title_id, &enable_error)) {
            return Fail(error, enable_error);
        }
    }
    const auto state = SaveSlots::GetState(save_root, title_id);
    const auto slot = options.slot.value_or(state.active);
    if (std::find(state.slot_names.begin(), state.slot_names.end(), slot) ==
        state.slot_names.end()) {
        return Fail(error, fmt::format("Unknown save slot {}", slot));
    }

    // Where each save goes. Profiles this install lacks map to the chosen one.
    std::vector<std::pair<fs::path, fs::path>> copies;
    for (const auto& save : saves) {
        auto relative = save.relative;
        const auto profile = ProfileOf(relative);
        if (profile && !IsDeviceProfile(*profile) && !options.profiles.empty() &&
            !options.profile.empty() &&
            std::find(options.profiles.begin(), options.profiles.end(), *profile) ==
                options.profiles.end()) {
            relative = relative.parent_path().parent_path() / options.profile / relative.filename();
        }
        const auto taken = std::find_if(copies.begin(), copies.end(),
                                        [&](const auto& copy) { return copy.second == relative; });
        if (taken != copies.end()) {
            return Fail(error, "The backup holds saves of several profiles that are not on this "
                               "device, so they cannot all go to the chosen profile.");
        }
        copies.emplace_back(save.base, std::move(relative));
    }

    // Keep what is being replaced. A slot without saves yet has nothing to keep.
    std::string list_error;
    const auto existing = SaveSlots::GetSaveDirectories(save_root, title_id, slot, &list_error);
    if (!list_error.empty()) {
        return Fail(error, list_error);
    }
    bool populated = false;
    for (const auto& dir : existing) {
        const auto data = HasData(dir.path, error);
        if (!data) {
            return false;
        }
        populated |= *data;
    }
    std::string backup_error;
    if (populated && !Create(title_id, &backup_error, QStringLiteral(" (before restore)"), slot)) {
        return Fail(error, fmt::format("Nothing was restored because the current saves could not "
                                       "be backed up first: {}",
                                       backup_error));
    }

    // Copy everything next to the saves first, so a failed copy changes nothing. The staging
    // directory sits outside the save directories, where migration never looks.
    const auto restoring =
        save_root / "user" / "save_slots" / fmt::format(".restore_{:016X}", title_id);
    struct Replacement {
        fs::path staged;
        fs::path target;
    };
    std::vector<Replacement> replacements;
    std::error_code ec;
    fs::remove_all(restoring, ec);
    if (!ec) {
        fs::create_directories(restoring, ec);
    }
    if (ec) {
        return Fail(error, fmt::format("Could not prepare {}: {}",
                                       Common::FS::PathToUTF8String(restoring), ec.message()));
    }
    const auto discard_staging = [&restoring] {
        std::error_code ignored;
        fs::remove_all(restoring, ignored);
    };
    for (const auto& [source, relative] : copies) {
        const auto base = save_root / relative;
        Replacement replacement{.staged = restoring / std::to_string(replacements.size()),
                                .target = state.enabled ? base / slot : base};
        CopyTree(source, replacement.staged, ec);
        if (ec) {
            discard_staging();
            return Fail(error, fmt::format("Nothing was restored: could not copy {}: {}",
                                           Common::FS::PathToUTF8String(source), ec.message()));
        }
        replacements.push_back(std::move(replacement));
    }

    // Each step is checked, so a failure is never reported as success. The backup made above
    // keeps what a partial replacement removed.
    const auto replace_failed = [&](const fs::path& path, const std::error_code& failure) {
        discard_staging();
        return Fail(error, fmt::format("The restore stopped at {}: {}. The previous saves are in "
                                       "the save backups folder.",
                                       Common::FS::PathToUTF8String(path), failure.message()));
    };
    // The device save is shared by every profile: a backup without one leaves none.
    for (const auto& dir : existing) {
        const auto profile = ProfileOf(dir.relative);
        const bool device = profile && IsDeviceProfile(*profile);
        const bool restored = std::any_of(copies.begin(), copies.end(), [&](const auto& copy) {
            return copy.second == dir.relative;
        });
        if (device && !restored) {
            fs::remove_all(dir.path, ec);
            if (ec) {
                return replace_failed(dir.path, ec);
            }
        }
    }
    for (const auto& replacement : replacements) {
        // Only a base the restore creates can still lack a marker here.
        const auto base = replacement.target.parent_path();
        if (state.enabled && !fs::exists(base / SaveSlots::ActiveSlotMarker, ec) && !ec &&
            !SaveSlots::MarkSaveDirectory(base, state.active)) {
            return replace_failed(base, std::make_error_code(std::errc::io_error));
        }
        if (ec) {
            return replace_failed(base, ec);
        }
        fs::remove_all(replacement.target, ec);
        if (!ec) {
            fs::create_directories(replacement.target.parent_path(), ec);
        }
        if (!ec) {
            fs::rename(replacement.staged, replacement.target, ec);
        }
        if (ec) {
            return replace_failed(replacement.target, ec);
        }
    }
    discard_staging();
    LOG_INFO(Frontend, "Restored {} of {:016X} from {}", slot, title_id,
             Common::FS::PathToUTF8String(backup));
    return true;
}

} // namespace QtCommon::SaveBackup
