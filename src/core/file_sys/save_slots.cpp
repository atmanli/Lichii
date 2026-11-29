// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <charconv>
#include <fstream>
#include <system_error>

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
constexpr const char* MigratingSuffix = ".lichii_migrating";

bool IsValidSlotName(std::string_view name) {
    if (name.empty() || name.size() > MaxSlotNameLength || name.front() == '.' ||
        name.front() == ' ' || name.back() == ' ' || name.back() == '.') {
        return false;
    }
    return std::none_of(name.begin(), name.end(), [](char c) {
        return static_cast<unsigned char>(c) < 0x20 || c == '/' || c == '\\' || c == ':' ||
               c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|';
    });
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

fs::path MigratingPath(const fs::path& base) {
    auto path = base;
    path += MigratingSuffix;
    return path;
}

bool Exists(const fs::path& path) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(path, ec));
}

/// Every account and device save directory of the title, in both layouts GetFullPath can pick.
std::vector<fs::path> SaveDirectories(const fs::path& save_root, u64 title_id) {
    std::vector<fs::path> out;
    const auto add = [&out](const fs::path& base) {
        if (Exists(base) || Exists(MigratingPath(base))) {
            out.push_back(base);
        }
    };
    const auto save = save_root / "user" / "save";
    const auto title = fmt::format("{:016X}", title_id);
    const auto future_title = fmt::format("{:016X}", title_id & ~0xFFULL);

    std::error_code ec;
    for (fs::directory_iterator it{save / "0000000000000000", ec}, end; !ec && it != end;
         it.increment(ec)) {
        if (it->path().filename().native().size() == 0x20) {
            add(it->path() / title);
        }
    }
    ec.clear();
    for (fs::directory_iterator it{save / "account", ec}, end; !ec && it != end; it.increment(ec)) {
        add(it->path() / future_title / "0");
    }
    add(save / "device" / future_title / "0");
    return out;
}

bool IsSlotDirectoryName(std::string_view name) {
    const std::string_view prefix{SlotPrefix};
    if (!name.starts_with(prefix) || name.size() == prefix.size()) {
        return false;
    }
    return std::all_of(name.begin() + prefix.size(), name.end(),
                       [](char c) { return c >= '0' && c <= '9'; });
}

int SlotNumber(std::string_view name) {
    int value{};
    const auto number = name.substr(std::char_traits<char>::length(SlotPrefix));
    std::from_chars(number.data(), number.data() + number.size(), value);
    return value;
}

/// Best effort: the state file stays the source of truth.
void WriteMarkers(const fs::path& save_root, u64 title_id, const std::string& active) {
    for (const auto& base : SaveDirectories(save_root, title_id)) {
        if (Exists(base)) {
            std::ofstream{base / ActiveSlotMarker, std::ios::binary | std::ios::trunc} << active
                                                                                       << '\n';
        }
    }
}

void SetError(std::string* error, std::string message) {
    LOG_ERROR(Service_FS, "Save slots: {}", message);
    if (error) {
        *error = std::move(message);
    }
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
    if (RecoverState(save_root, title_id) || GetState(save_root, title_id).enabled) {
        return true;
    }

    for (const auto& base : SaveDirectories(save_root, title_id)) {
        const auto migrating = MigratingPath(base);
        const auto slot = base / FirstSlotName;
        std::error_code ec;
        // A leftover from an interrupted migration holds the whole old save.
        if (!Exists(migrating)) {
            fs::rename(base, migrating, ec);
            if (ec) {
                SetError(error, fmt::format("Could not move {}: {}",
                                            Common::FS::PathToUTF8String(base), ec.message()));
                return false;
            }
        }
        fs::create_directories(base, ec);
        if (Exists(slot)) {
            SetError(error, fmt::format("{} already exists", Common::FS::PathToUTF8String(slot)));
            return false;
        }
        fs::rename(migrating, slot, ec);
        if (ec) {
            SetError(error, fmt::format("Could not move {} into {}: {}",
                                        Common::FS::PathToUTF8String(migrating),
                                        Common::FS::PathToUTF8String(slot), ec.message()));
            return false;
        }
        LOG_INFO(Service_FS, "Moved save {} into {}", Common::FS::PathToUTF8String(base),
                 FirstSlotName);
    }

    if (!WriteState(save_root, title_id,
                    State{.enabled = true, .active = FirstSlotName, .slot_names = {FirstSlotName}},
                    error)) {
        return false;
    }
    WriteMarkers(save_root, title_id, FirstSlotName);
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

    int highest = 0;
    for (const auto& slot : state.slot_names) {
        if (IsSlotDirectoryName(slot)) {
            highest = std::max(highest, SlotNumber(slot));
        }
    }
    const auto name = fmt::format("{}{}", SlotPrefix, highest + 1);

    for (const auto& base : SaveDirectories(save_root, title_id)) {
        const auto target = base / name;
        std::error_code ec;
        if (Exists(target)) {
            SetError(error, fmt::format("{} already exists", Common::FS::PathToUTF8String(target)));
            return std::nullopt;
        }
        // An empty slot has no directory, so the game goes through its normal new save path.
        if (!copy_from || !Exists(base / *copy_from)) {
            continue;
        }
        const auto source = base / *copy_from;
        fs::copy(source, target, fs::copy_options::recursive, ec);
        if (ec) {
            SetError(error, fmt::format("Could not copy {} to {}: {}",
                                        Common::FS::PathToUTF8String(source),
                                        Common::FS::PathToUTF8String(target), ec.message()));
            fs::remove_all(target, ec);
            return std::nullopt;
        }
    }

    state.slot_names.push_back(name);
    if (!WriteState(save_root, title_id, state, error)) {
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
    state.active = slot;
    if (!WriteState(save_root, title_id, state, error)) {
        return false;
    }
    WriteMarkers(save_root, title_id, slot);
    LOG_INFO(Service_FS, "Active save slot for {:016X} is now {}", title_id, slot);
    return true;
}

bool DeleteSlot(const fs::path& save_root, u64 title_id, const std::string& slot,
                std::string* error) {
    auto state = GetState(save_root, title_id);
    const auto it = std::find(state.slot_names.begin(), state.slot_names.end(), slot);
    if (!state.enabled || it == state.slot_names.end()) {
        SetError(error, fmt::format("Unknown save slot {}", slot));
        return false;
    }
    if (slot == state.active) {
        SetError(error, "The active slot cannot be deleted. Make another slot active first.");
        return false;
    }
    if (state.slot_names.size() == 1) {
        SetError(error, "The last slot cannot be deleted.");
        return false;
    }
    // Forget the slot first: a failed removal then leaves stray files, not a broken slot.
    state.slot_names.erase(it);
    if (!WriteState(save_root, title_id, state, error)) {
        return false;
    }
    for (const auto& base : SaveDirectories(save_root, title_id)) {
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

bool RecoverState(const fs::path& save_root, u64 title_id) {
    if (title_id == 0 || GetState(save_root, title_id).enabled) {
        return false;
    }
    const auto bases = SaveDirectories(save_root, title_id);
    if (bases.empty()) {
        return false;
    }

    std::vector<std::string> names;
    std::string marked;
    for (const auto& base : bases) {
        if (Exists(MigratingPath(base))) {
            return false;
        }
        bool has_slot = false;
        std::error_code ec;
        for (fs::directory_iterator it{base, ec}, end; !ec && it != end; it.increment(ec)) {
            const auto name = Common::FS::PathToUTF8String(it->path().filename());
            if (name == ActiveSlotMarker) {
                std::ifstream in{it->path(), std::ios::binary};
                std::string line;
                std::getline(in, line);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (IsValidSlotName(line)) {
                    marked = line;
                }
                continue;
            }
            // Anything else is a single save layout that must not be touched.
            if (!it->is_directory(ec) || !IsSlotDirectoryName(name)) {
                return false;
            }
            has_slot = true;
            if (std::find(names.begin(), names.end(), name) == names.end()) {
                names.push_back(name);
            }
        }
        if (ec || !has_slot) {
            return false;
        }
    }

    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
        return SlotNumber(a) < SlotNumber(b);
    });
    std::string active = names.front();
    if (!marked.empty()) {
        active = marked;
    } else if (std::find(names.begin(), names.end(), FirstSlotName) != names.end()) {
        active = FirstSlotName;
    }
    if (std::find(names.begin(), names.end(), active) == names.end()) {
        names.push_back(active);
    }
    if (!WriteState(save_root, title_id,
                    State{.enabled = true, .active = active, .slot_names = std::move(names)},
                    nullptr)) {
        return false;
    }
    LOG_INFO(Service_FS, "Recovered save slot state for {:016X}, active slot {}", title_id, active);
    return true;
}

std::vector<SaveDirectory> GetSaveDirectories(const fs::path& save_root, u64 title_id,
                                              const std::optional<std::string>& slot) {
    const auto state = GetState(save_root, title_id);
    const auto& name = slot ? *slot : state.active;
    std::vector<SaveDirectory> out;
    for (const auto& base : SaveDirectories(save_root, title_id)) {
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
        const auto [ptr, ec] = std::from_chars(name.data(), name.data() + name.size(), title_id, 16);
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
    each(save / "account", [&](const fs::path& user) { each(user, add); });
    each(save / "device", add);
    each(save_root / "user" / "save_slots", add);
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace FileSys::SaveSlots
