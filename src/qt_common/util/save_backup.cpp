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

bool IsEmptyDirectory(const fs::path& path) {
    std::error_code ec;
    return fs::is_empty(path, ec) || ec;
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
    for (const auto& dir : SaveSlots::GetSaveDirectories(save_root, title_id, slot)) {
        if (IsEmptyDirectory(dir.path)) {
            continue;
        }
        std::error_code ec;
        const auto target = staging.path / dir.relative;
        fs::create_directories(target.parent_path(), ec);
        fs::copy(dir.path, target, fs::copy_options::recursive, ec);
        if (ec) {
            return Fail(error, fmt::format("Could not copy {}: {}",
                                           Common::FS::PathToUTF8String(dir.path), ec.message()));
        }
        has_data = true;
    }
    if (!has_data) {
        return Fail(error, fmt::format("{} has no save data yet.", slot));
    }
    std::ofstream{staging.path / InfoFileName, std::ios::binary}
        << fmt::format("title={:016X}\nslot={}\n", title_id, slot);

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
            if (const auto profile = ProfileOf(save.relative); profile && !IsDeviceProfile(*profile)) {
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
    Create(title_id, nullptr, QStringLiteral(" (before restore)"), slot);

    for (const auto& [source, relative] : copies) {
        const auto base = save_root / relative;
        const auto target = state.enabled ? base / slot : base;
        std::error_code ec;
        fs::remove_all(target, ec);
        fs::create_directories(target.parent_path(), ec);
        fs::copy(source, target, fs::copy_options::recursive, ec);
        if (ec) {
            return Fail(error, fmt::format("Could not restore {}: {}",
                                           Common::FS::PathToUTF8String(target), ec.message()));
        }
    }
    LOG_INFO(Frontend, "Restored {} of {:016X} from {}", slot, title_id,
             Common::FS::PathToUTF8String(backup));
    return true;
}

} // namespace QtCommon::SaveBackup
