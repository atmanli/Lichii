// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iterator>
#include <system_error>
#include <tuple>
#include <utility>

#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/file_sys/save_slots.h"
#include "core/file_sys/vfs/vfs.h"

namespace FileSys::SaveSlots {

namespace {

namespace fs = std::filesystem;

constexpr std::size_t MaxSlotNameLength = 64;
constexpr const char* SlotPrefix = "Slot ";

/// Lichii only creates "Slot N" names. Rejecting others in state files and markers keeps every
/// slot recognizable from its directory name alone, even when the state file is lost.
bool IsValidSlotName(std::string_view name) {
    const std::string_view prefix{"Slot "};
    return name.size() <= MaxSlotNameLength && name.size() > prefix.size() &&
           name.starts_with(prefix) &&
           std::all_of(name.begin() + prefix.size(), name.end(),
                       [](char c) { return c >= '0' && c <= '9'; });
}

std::vector<std::string> SplitLines(std::string_view text) {
    std::vector<std::string> lines;
    while (!text.empty()) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        lines.emplace_back(line);
        if (end == std::string_view::npos) {
            break;
        }
        text.remove_prefix(end + 1);
    }
    return lines;
}

std::optional<State> ParseState(std::string_view text) {
    const auto lines = SplitLines(text);
    if (lines.empty() || !IsValidSlotName(lines.front())) {
        return std::nullopt;
    }
    State state{.enabled = true, .active = lines.front(), .slot_names = {}};
    for (std::size_t i = 1; i < lines.size(); ++i) {
        if (IsValidSlotName(lines[i]) && std::find(state.slot_names.begin(), state.slot_names.end(),
                                                   lines[i]) == state.slot_names.end()) {
            state.slot_names.push_back(lines[i]);
        }
    }
    if (std::find(state.slot_names.begin(), state.slot_names.end(), state.active) ==
        state.slot_names.end()) {
        state.slot_names.insert(state.slot_names.begin(), state.active);
    }
    return state;
}

fs::path StateFile(const fs::path& save_root, u64 title_id) {
    return save_root / "user" / "save_slots" / fmt::format("{:016X}", title_id);
}

bool WriteState(const fs::path& save_root, u64 title_id, const State& state, std::string* error) {
    const auto path = StateFile(save_root, title_id);
    auto temp = path;
    temp += ".tmp";
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << state.active << '\n';
        for (const auto& slot : state.slot_names) {
            out << slot << '\n';
        }
        out.flush();
        if (!out) {
            if (error) {
                *error = fmt::format("Could not write {}", Common::FS::PathToUTF8String(temp));
            }
            return false;
        }
    }
    fs::rename(temp, path, ec);
    if (ec) {
        if (error) {
            *error = fmt::format("Could not replace {}: {}", Common::FS::PathToUTF8String(path),
                                 ec.message());
        }
        return false;
    }
    return true;
}

fs::path WithSuffix(const fs::path& base, const char* suffix) {
    auto path = base;
    path += suffix;
    return path;
}

// A directory moves into slots in steps that each leave a recognizable layout:
// base -> base.lichii_migrating -> base.lichii_new/<slot> plus its marker -> base.
// The marker is written before the last rename, so a base with a marker is fully migrated.
fs::path MigratingPath(const fs::path& base) {
    return WithSuffix(base, ".lichii_migrating");
}

fs::path StagedPath(const fs::path& base) {
    return WithSuffix(base, ".lichii_new");
}

bool Exists(const fs::path& path) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(path, ec));
}

bool IsInterrupted(const fs::path& base) {
    return Exists(MigratingPath(base)) || Exists(StagedPath(base));
}

/// Like Exists, but reports errors other than a missing path.
std::optional<bool> CheckedExists(const fs::path& path, std::error_code& ec) {
    const auto status = fs::symlink_status(path, ec);
    if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) {
        ec.clear();
        return false;
    }
    if (ec) {
        return std::nullopt;
    }
    return fs::exists(status);
}

/// Every account and device save directory of the title in the legacy layout, which keys them by
/// the full title id like the slot state.
std::optional<std::vector<fs::path>> ListSaveDirectories(const fs::path& save_root, u64 title_id,
                                                         std::string* error) {
    std::vector<fs::path> out;
    const auto title = fmt::format("{:016X}", title_id);
    const auto users = save_root / "user" / "save" / "0000000000000000";
    std::error_code ec;
    fs::directory_iterator it{users, ec};
    if (ec == std::errc::no_such_file_or_directory) {
        return out;
    }
    fs::path failed = users;
    for (const fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().native().size() != 0x20) {
            continue;
        }
        const auto base = it->path() / title;
        bool found = false;
        for (const auto& path : {base, MigratingPath(base), StagedPath(base)}) {
            std::error_code check;
            const auto exists = CheckedExists(path, check);
            if (!exists) {
                ec = check;
                failed = path;
                break;
            }
            found |= *exists;
        }
        if (ec) {
            break;
        }
        if (found) {
            out.push_back(base);
        }
    }
    if (ec) {
        if (error) {
            *error = fmt::format("Could not read {}: {}", Common::FS::PathToUTF8String(failed),
                                 ec.message());
        }
        return std::nullopt;
    }
    return out;
}

std::vector<fs::path> SaveDirectories(const fs::path& save_root, u64 title_id) {
    return ListSaveDirectories(save_root, title_id, nullptr).value_or(std::vector<fs::path>{});
}

/// The newer layout masks the low byte of the title id, so sibling titles could share a directory
/// while keeping separate slot state. Lichii never creates it; slots stay off for such titles.
bool HasMaskedLayout(const fs::path& save_root, u64 title_id) {
    const auto save = save_root / "user" / "save";
    const auto title = fmt::format("{:016X}", title_id & ~0xFFULL);
    if (Exists(save / "device" / title / "0")) {
        return true;
    }
    std::error_code ec;
    for (fs::directory_iterator it{save / "account", ec}, end; !ec && it != end; it.increment(ec)) {
        if (Exists(it->path() / title / "0")) {
            return true;
        }
    }
    return false;
}

bool IsSlotDirectoryName(std::string_view name) {
    const std::string_view prefix{SlotPrefix};
    if (!name.starts_with(prefix) || name.size() == prefix.size()) {
        return false;
    }
    return std::all_of(name.begin() + prefix.size(), name.end(),
                       [](char c) { return c >= '0' && c <= '9'; });
}

/// Only for names IsSlotDirectoryName accepts.
int SlotNumber(std::string_view name) {
    int value{};
    const auto number = name.substr(std::char_traits<char>::length(SlotPrefix));
    std::from_chars(number.data(), number.data() + number.size(), value);
    return value;
}

/// Orders "Slot N" names by number, then any other valid name by text. Numbers compare as digit
/// strings, so no length overflows.
bool SlotOrder(const std::string& a, const std::string& b) {
    const auto key = [](const std::string& name) {
        const bool slot = IsSlotDirectoryName(name);
        std::string_view digits;
        if (slot) {
            digits = std::string_view{name}.substr(std::char_traits<char>::length(SlotPrefix));
            digits.remove_prefix(std::min(digits.find_first_not_of('0'), digits.size()));
        }
        return std::tuple{!slot, digits.size(), digits, std::string_view{name}};
    };
    return key(a) < key(b);
}

std::optional<std::string> ReadMarker(const fs::path& base) {
    std::ifstream in{base / ActiveSlotMarker, std::ios::binary};
    std::string line;
    if (!in || !std::getline(in, line)) {
        return std::nullopt;
    }
    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    if (!IsValidSlotName(line)) {
        return std::nullopt;
    }
    return line;
}

fs::path MarkerTempPath(const fs::path& base) {
    return WithSuffix(base / ActiveSlotMarker, ".tmp");
}

bool IsMarkerName(const std::string& name) {
    return name == ActiveSlotMarker || name == std::string(ActiveSlotMarker) + ".tmp";
}

/// Whether the base has a marker. Its content may still be unreadable.
std::optional<bool> IsMarked(const fs::path& base, std::error_code& ec) {
    return CheckedExists(base / ActiveSlotMarker, ec);
}

/// Replaces the marker atomically, so an interrupted write keeps the previous one.
bool WriteMarker(const fs::path& base, const std::string& active) {
    const auto temp = MarkerTempPath(base);
    {
        std::ofstream out{temp, std::ios::binary | std::ios::trunc};
        out << active << '\n';
        out.flush();
        if (!out) {
            return false;
        }
    }
    std::error_code ec;
    fs::rename(temp, base / ActiveSlotMarker, ec);
    return !ec;
}

/// Markers tell slots from game data in each base, so every base must get one.
bool WriteMarkers(const fs::path& save_root, u64 title_id, const std::string& active,
                  std::string* error) {
    const auto bases = ListSaveDirectories(save_root, title_id, error);
    if (!bases) {
        return false;
    }
    for (const auto& base : *bases) {
        if (Exists(base) && !WriteMarker(base, active)) {
            if (error) {
                *error = fmt::format("Could not write the slot marker of {}",
                                     Common::FS::PathToUTF8String(base));
            }
            return false;
        }
    }
    return true;
}

void SetError(std::string* error, std::string message) {
    LOG_ERROR(Service_FS, "Save slots: {}", message);
    if (error) {
        *error = std::move(message);
    }
}

/// The slot directories in a migrated base.
std::vector<std::string> SlotDirectories(const fs::path& base) {
    std::vector<std::string> out;
    std::error_code ec;
    for (fs::directory_iterator it{base, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = Common::FS::PathToUTF8String(it->path().filename());
        std::error_code type_ec;
        if (it->is_directory(type_ec) && !type_ec && IsSlotDirectoryName(name)) {
            out.push_back(name);
        }
    }
    return out;
}

enum class Migration {
    None,
    /// An ordinary save: the whole base moves into the active slot.
    Whole,
    /// A base with slots and loose entries next to them, e.g. copied in by hand.
    Loose,
    /// The base could not be read.
    Unreadable,
};

/// Slot changes mark every base, so an unmarked base of a title using slots was created by the
/// game since and only holds the active slot. Anything else in it was put there.
bool IsSlotEntry(const std::string& name, bool marked, const State& state) {
    if (!marked) {
        return name == state.active;
    }
    return IsSlotDirectoryName(name) || name == state.active ||
           std::find(state.slot_names.begin(), state.slot_names.end(), name) !=
               state.slot_names.end();
}

Migration GetMigration(const fs::path& base, const State& state) {
    if (IsInterrupted(base)) {
        return Migration::Whole;
    }
    if (!Exists(base)) {
        return Migration::None;
    }
    std::error_code ec;
    const auto is_marked = IsMarked(base, ec);
    if (!is_marked) {
        return Migration::Unreadable;
    }
    const bool marked = *is_marked;
    // Only a marker or the state file prove that slot directories are ours.
    if (!marked && !state.enabled) {
        return Migration::Whole;
    }
    bool has_slot = false;
    bool has_loose = false;
    for (fs::directory_iterator it{base, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = Common::FS::PathToUTF8String(it->path().filename());
        if (IsMarkerName(name)) {
            continue;
        }
        // Checked before increment() clears it.
        std::error_code type_ec;
        const bool directory = it->is_directory(type_ec);
        if (type_ec) {
            return Migration::Unreadable;
        }
        if (directory && IsSlotEntry(name, marked, state)) {
            has_slot = true;
        } else {
            has_loose = true;
        }
    }
    if (ec) {
        return Migration::Unreadable;
    }
    if (!has_loose) {
        return Migration::None;
    }
    return marked || has_slot ? Migration::Loose : Migration::Whole;
}

/// Moves the entries next to a base's slots into `slot`, leaving the slots in place.
bool MoveLooseEntries(const fs::path& base, const std::string& slot, const State& state,
                      std::string* error) {
    std::error_code ec;
    const bool marked = IsMarked(base, ec).value_or(false);
    std::vector<fs::path> loose;
    for (fs::directory_iterator it{base, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = Common::FS::PathToUTF8String(it->path().filename());
        std::error_code type_ec;
        const bool directory = it->is_directory(type_ec);
        if (type_ec) {
            SetError(error,
                     fmt::format("Could not read {}: {}", Common::FS::PathToUTF8String(it->path()),
                                 type_ec.message()));
            return false;
        }
        if (!IsMarkerName(name) && !(directory && IsSlotEntry(name, marked, state))) {
            loose.push_back(it->path());
        }
    }
    const auto target = base / slot;
    if (!ec) {
        fs::create_directories(target, ec);
    }
    if (ec) {
        SetError(error, fmt::format("Could not move the loose saves of {}: {}",
                                    Common::FS::PathToUTF8String(base), ec.message()));
        return false;
    }
    for (const auto& entry : loose) {
        const auto destination = target / entry.filename();
        if (Exists(destination)) {
            SetError(error, fmt::format("{} is next to the slots and also in {}",
                                        Common::FS::PathToUTF8String(entry), slot));
            return false;
        }
        fs::rename(entry, destination, ec);
        if (ec) {
            SetError(error, fmt::format("Could not move {} into {}: {}",
                                        Common::FS::PathToUTF8String(entry), slot, ec.message()));
            return false;
        }
    }
    LOG_INFO(Service_FS, "Moved {} loose entries of {} into {}", loose.size(),
             Common::FS::PathToUTF8String(base), slot);
    if (!WriteMarker(base, slot)) {
        SetError(error, fmt::format("Could not write the slot marker of {}",
                                    Common::FS::PathToUTF8String(base)));
        return false;
    }
    return true;
}

/// Moves a base's save into `slot`, resuming an interrupted move.
bool MigrateBase(const fs::path& base, const std::string& slot, std::string* error) {
    const auto migrating = MigratingPath(base);
    const auto staged = StagedPath(base);
    const auto fail = [&](const std::string& what, const std::error_code& ec) {
        SetError(error, fmt::format("Could not {} {}: {}", what, Common::FS::PathToUTF8String(base),
                                    ec.message()));
        return false;
    };
    std::error_code ec;
    if (IsInterrupted(base) && Exists(base)) {
        // Only an empty directory may stand in the way of a resumed move.
        if (!fs::is_empty(base, ec) || ec) {
            SetError(error, fmt::format("{} holds saves next to an interrupted move into slots",
                                        Common::FS::PathToUTF8String(base)));
            return false;
        }
        fs::remove(base, ec);
        if (ec) {
            return fail("clear", ec);
        }
    }
    if (!IsInterrupted(base)) {
        fs::rename(base, migrating, ec);
        if (ec) {
            return fail("move", ec);
        }
    }
    if (Exists(migrating)) {
        fs::create_directories(staged, ec);
        if (Exists(staged / slot)) {
            SetError(error,
                     fmt::format("{} already exists", Common::FS::PathToUTF8String(staged / slot)));
            return false;
        }
        fs::rename(migrating, staged / slot, ec);
        if (ec) {
            return fail("move", ec);
        }
    }
    if (!WriteMarker(staged, slot)) {
        SetError(error, fmt::format("Could not write the slot marker of {}",
                                    Common::FS::PathToUTF8String(base)));
        return false;
    }
    fs::rename(staged, base, ec);
    if (ec) {
        return fail("finish moving", ec);
    }
    LOG_INFO(Service_FS, "Moved save {} into {}", Common::FS::PathToUTF8String(base), slot);
    return true;
}

} // Anonymous namespace

std::string StatePath(u64 title_id) {
    return fmt::format("/user/save_slots/{:016X}", title_id);
}

std::optional<std::string> GetActiveSlot(const VirtualDir& save_root, u64 title_id) {
    if (save_root == nullptr || title_id == 0) {
        return std::nullopt;
    }
    const auto file = save_root->GetFileRelative(StatePath(title_id));
    if (file == nullptr) {
        return std::nullopt;
    }
    const auto bytes = file->ReadAllBytes();
    const auto state =
        ParseState(std::string_view{reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    if (!state) {
        LOG_WARNING(Service_FS, "Ignoring invalid save slot state for {:016X}", title_id);
        return std::nullopt;
    }
    return state->active;
}

State GetState(const fs::path& save_root, u64 title_id) {
    std::ifstream in(StateFile(save_root, title_id), std::ios::binary);
    if (!in) {
        return State{.enabled = false, .active = FirstSlotName, .slot_names = {FirstSlotName}};
    }
    const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    if (auto state = ParseState(text)) {
        return *state;
    }
    return State{.enabled = false, .active = FirstSlotName, .slot_names = {FirstSlotName}};
}

bool Enable(const fs::path& save_root, u64 title_id, std::string* error) {
    if (title_id == 0) {
        SetError(error, "No title id");
        return false;
    }
    if (HasMaskedLayout(save_root, title_id)) {
        SetError(error, "This game's saves use a layout that save slots do not support.");
        return false;
    }
    auto state = GetState(save_root, title_id);
    const auto listed = ListSaveDirectories(save_root, title_id, error);
    if (!listed) {
        return false;
    }
    const auto& bases = *listed;
    if (!state.enabled) {
        // Migrated directories, e.g. from an import, know the active slot.
        state.slot_names.clear();
        bool found = false;
        for (const auto& base : bases) {
            std::error_code ec;
            if (found || !Exists(base) || IsInterrupted(base) ||
                !IsMarked(base, ec).value_or(true)) {
                continue;
            }
            // Falling back to Slot 1 would overwrite the active slot this marker records.
            const auto marker = ReadMarker(base);
            if (!marker) {
                SetError(error, fmt::format("The slot marker of {} cannot be read",
                                            Common::FS::PathToUTF8String(base)));
                return false;
            }
            state.active = *marker;
            found = true;
        }
    }

    for (const auto& base : bases) {
        const auto migration = GetMigration(base, state);
        if (migration == Migration::Unreadable) {
            SetError(error, fmt::format("Could not read {}", Common::FS::PathToUTF8String(base)));
            return false;
        }
        if ((migration == Migration::Whole && !MigrateBase(base, state.active, error)) ||
            (migration == Migration::Loose &&
             !MoveLooseEntries(base, state.active, state, error))) {
            return false;
        }
    }

    if (!state.enabled) {
        for (const auto& base : bases) {
            for (auto& name : SlotDirectories(base)) {
                if (std::find(state.slot_names.begin(), state.slot_names.end(), name) ==
                    state.slot_names.end()) {
                    state.slot_names.push_back(std::move(name));
                }
            }
        }
        if (std::find(state.slot_names.begin(), state.slot_names.end(), state.active) ==
            state.slot_names.end()) {
            state.slot_names.push_back(state.active);
        }
        std::sort(state.slot_names.begin(), state.slot_names.end(), SlotOrder);
    }
    // Markers first: with markers but no state, RecoverState finishes the job.
    if (!WriteMarkers(save_root, title_id, state.active, error)) {
        return false;
    }
    if (!state.enabled) {
        state.enabled = true;
        if (!WriteState(save_root, title_id, state, error)) {
            return false;
        }
        LOG_INFO(Service_FS, "Save slots on for {:016X}, active slot {}", title_id, state.active);
    }
    return true;
}

std::optional<std::string> CreateSlot(const fs::path& save_root, u64 title_id,
                                      const std::optional<std::string>& copy_from,
                                      std::string* error) {
    if (!Enable(save_root, title_id, error)) {
        return std::nullopt;
    }
    auto state = GetState(save_root, title_id);
    if (copy_from && std::find(state.slot_names.begin(), state.slot_names.end(), *copy_from) ==
                         state.slot_names.end()) {
        SetError(error, fmt::format("Unknown save slot {}", *copy_from));
        return std::nullopt;
    }

    const auto listed = ListSaveDirectories(save_root, title_id, error);
    if (!listed) {
        return std::nullopt;
    }
    const auto& bases = *listed;
    // Hand-edited numbers may not fit an int: count up from the highest one that does.
    long long number = 0;
    for (const auto& slot : state.slot_names) {
        if (IsSlotDirectoryName(slot)) {
            number = std::max<long long>(number, SlotNumber(slot));
        }
    }
    // Skip names already listed or left on disk by a failed deletion.
    std::string name;
    do {
        name = fmt::format("{}{}", SlotPrefix, ++number);
    } while (std::find(state.slot_names.begin(), state.slot_names.end(), name) !=
                 state.slot_names.end() ||
             std::any_of(bases.begin(), bases.end(),
                         [&](const fs::path& base) { return Exists(base / name); }));

    std::vector<fs::path> created;
    const auto undo = [&created] {
        for (const auto& target : created) {
            std::error_code ec;
            fs::remove_all(target, ec);
        }
    };
    for (const auto& base : bases) {
        // An empty slot has no directory, so the game goes through its normal new save path.
        if (!copy_from || !Exists(base / *copy_from)) {
            continue;
        }
        const auto source = base / *copy_from;
        const auto target = base / name;
        std::error_code ec;
        created.push_back(target);
        fs::copy(source, target, fs::copy_options::recursive, ec);
        if (ec) {
            SetError(error, fmt::format("Could not copy {} to {}: {}",
                                        Common::FS::PathToUTF8String(source),
                                        Common::FS::PathToUTF8String(target), ec.message()));
            undo();
            return std::nullopt;
        }
    }

    state.slot_names.push_back(name);
    if (!WriteState(save_root, title_id, state, error)) {
        undo();
        return std::nullopt;
    }
    LOG_INFO(Service_FS, "Created save slot {} for {:016X}", name, title_id);
    return name;
}

bool SetActiveSlot(const fs::path& save_root, u64 title_id, const std::string& slot,
                   std::string* error) {
    if (!Enable(save_root, title_id, error)) {
        return false;
    }
    auto state = GetState(save_root, title_id);
    if (std::find(state.slot_names.begin(), state.slot_names.end(), slot) ==
        state.slot_names.end()) {
        SetError(error, fmt::format("Unknown save slot {}", slot));
        return false;
    }
    const auto previous = state.active;
    state.active = slot;
    if (!WriteMarkers(save_root, title_id, slot, error) ||
        !WriteState(save_root, title_id, state, error)) {
        // Markers and state must agree, or a copy without the state recovers the wrong slot.
        std::string rollback;
        if (!WriteMarkers(save_root, title_id, previous, &rollback)) {
            SetError(error, fmt::format("{}; restoring the slot markers failed too: {}",
                                        error ? *error : std::string{}, rollback));
        }
        return false;
    }
    LOG_INFO(Service_FS, "Active save slot for {:016X} is now {}", title_id, slot);
    return true;
}

bool DeleteSlot(const fs::path& save_root, u64 title_id, const std::string& slot,
                std::string* error) {
    auto state = GetState(save_root, title_id);
    const auto listed = ListSaveDirectories(save_root, title_id, error);
    if (!listed) {
        return false;
    }
    // Slot directories in an unmarked base are game data.
    std::vector<fs::path> bases;
    for (const auto& base : *listed) {
        std::error_code ec;
        const auto marked = CheckedExists(base / ActiveSlotMarker, ec);
        if (!marked) {
            SetError(error, fmt::format("Could not read the slot marker of {}: {}",
                                        Common::FS::PathToUTF8String(base), ec.message()));
            return false;
        }
        if (*marked) {
            bases.push_back(base);
        }
    }
    const auto it = std::find(state.slot_names.begin(), state.slot_names.end(), slot);
    // A slot the state already forgot can still be deleted, to finish a failed deletion.
    const bool leftover = it == state.slot_names.end() && IsValidSlotName(slot) &&
                          std::any_of(bases.begin(), bases.end(),
                                      [&](const fs::path& base) { return Exists(base / slot); });
    if (!state.enabled || (it == state.slot_names.end() && !leftover)) {
        SetError(error, fmt::format("Unknown save slot {}", slot));
        return false;
    }
    if (slot == state.active) {
        SetError(error, "The active slot cannot be deleted. Make another slot active first.");
        return false;
    }
    if (!leftover) {
        if (state.slot_names.size() == 1) {
            SetError(error, "The last slot cannot be deleted.");
            return false;
        }
        // Forget the slot first: a failed removal then leaves stray files, not a broken slot.
        state.slot_names.erase(it);
        if (!WriteState(save_root, title_id, state, error)) {
            return false;
        }
    }
    for (const auto& base : bases) {
        std::error_code ec;
        fs::remove_all(base / slot, ec);
        if (ec) {
            SetError(error, fmt::format("Could not remove {}: {}",
                                        Common::FS::PathToUTF8String(base / slot), ec.message()));
            return false;
        }
    }
    LOG_INFO(Service_FS, "Deleted save slot {} of {:016X}", slot, title_id);
    return true;
}

bool MarkSaveDirectory(const fs::path& base, const std::string& active) {
    std::error_code ec;
    fs::create_directories(base, ec);
    return !ec && WriteMarker(base, active);
}

std::vector<std::string> LeftoverSlots(const fs::path& save_root, u64 title_id) {
    const auto state = GetState(save_root, title_id);
    std::vector<std::string> out;
    if (!state.enabled) {
        return out;
    }
    for (const auto& base : SaveDirectories(save_root, title_id)) {
        std::error_code ec;
        if (!IsMarked(base, ec).value_or(false)) {
            continue;
        }
        for (auto& name : SlotDirectories(base)) {
            if (std::find(state.slot_names.begin(), state.slot_names.end(), name) ==
                    state.slot_names.end() &&
                std::find(out.begin(), out.end(), name) == out.end()) {
                out.push_back(std::move(name));
            }
        }
    }
    std::sort(out.begin(), out.end(), SlotOrder);
    return out;
}

bool RecoverState(const fs::path& save_root, u64 title_id, std::string* error) {
    if (title_id == 0) {
        return false;
    }
    const auto state = GetState(save_root, title_id);
    std::string list_error;
    const auto listed = ListSaveDirectories(save_root, title_id, &list_error);
    if (!listed) {
        SetError(error, list_error);
        return false;
    }
    const auto& bases = *listed;
    // Only markers prove a layout is ours: a game's own save may hold a "Slot 1" directory.
    const bool needed = std::any_of(bases.begin(), bases.end(), [&](const fs::path& base) {
        if (state.enabled || IsInterrupted(base)) {
            return GetMigration(base, state) != Migration::None;
        }
        // A marker that cannot be inspected goes to Enable, which reports it.
        std::error_code ec;
        return Exists(base) && IsMarked(base, ec).value_or(true);
    });
    if (!needed) {
        return false;
    }
    if (!Enable(save_root, title_id, error)) {
        return false;
    }
    LOG_INFO(Service_FS, "Recovered the save slots of {:016X}", title_id);
    return true;
}

bool RecoverImportedSave(const fs::path& save_root, u64 title_id, const std::string& profile,
                         std::string* error) {
    const auto base = save_root / "user" / "save" / "0000000000000000" / profile /
                      fmt::format("{:016X}", title_id);
    const auto state = GetState(save_root, title_id);
    bool changed = false;
    std::error_code ec;
    const auto marked = IsMarked(base, ec);
    if (!marked) {
        SetError(error, fmt::format("Could not inspect {}: {}", Common::FS::PathToUTF8String(base),
                                    ec.message()));
        return false;
    }
    if (title_id == 0 || !state.enabled || profile.size() != 0x20 || !Exists(base) ||
        IsInterrupted(base)) {
        return RecoverState(save_root, title_id, error);
    }
    if (!*marked) {
        if (!MigrateBase(base, state.active, error)) {
            return false;
        }
        changed = true;
    } else {
        // A slotted export brings its own slots: make them selectable. Only the import can tell
        // them from the leftovers of a failed deletion.
        auto registered = state;
        for (auto& name : SlotDirectories(base)) {
            if (std::find(registered.slot_names.begin(), registered.slot_names.end(), name) ==
                registered.slot_names.end()) {
                registered.slot_names.push_back(std::move(name));
            }
        }
        if (registered.slot_names.size() != state.slot_names.size()) {
            std::sort(registered.slot_names.begin(), registered.slot_names.end(), SlotOrder);
            if (!WriteState(save_root, title_id, registered, error)) {
                return false;
            }
            changed = true;
        }
    }
    return RecoverState(save_root, title_id, error) || changed;
}

std::vector<SaveDirectory> GetSaveDirectories(const fs::path& save_root, u64 title_id,
                                              const std::optional<std::string>& slot,
                                              std::string* error) {
    const auto state = GetState(save_root, title_id);
    const auto& name = slot ? *slot : state.active;
    std::vector<SaveDirectory> out;
    for (const auto& base :
         ListSaveDirectories(save_root, title_id, error).value_or(std::vector<fs::path>{})) {
        if (!Exists(base)) {
            continue;
        }
        out.push_back(SaveDirectory{
            .base = base,
            .relative = base.lexically_relative(save_root),
            .path = state.enabled ? base / name : base,
        });
    }
    return out;
}

std::vector<u64> ListTitles(const fs::path& save_root) {
    std::vector<u64> out;
    const auto add = [&out](const fs::path& path) {
        const auto name = Common::FS::PathToUTF8String(path.filename());
        u64 title_id{};
        const auto [ptr, ec] =
            std::from_chars(name.data(), name.data() + name.size(), title_id, 16);
        if (name.size() == 16 && ec == std::errc{} && ptr == name.data() + name.size() &&
            title_id != 0 && std::find(out.begin(), out.end(), title_id) == out.end()) {
            out.push_back(title_id);
        }
    };
    const auto each = [](const fs::path& dir, const auto& visit) {
        std::error_code ec;
        for (fs::directory_iterator it{dir, ec}, end; !ec && it != end; it.increment(ec)) {
            visit(it->path());
        }
    };
    const auto save = save_root / "user" / "save";
    each(save / "0000000000000000", [&](const fs::path& user) { each(user, add); });
    each(save_root / "user" / "save_slots", add);
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace FileSys::SaveSlots
