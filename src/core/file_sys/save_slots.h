// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "core/file_sys/vfs/vfs_types.h"

// Multiple save slots per title. A title uses slots once its state file
// `<save root>/user/save_slots/<TITLE ID>` exists. Its first line names the active slot and the
// other lines list every slot. Each account or device save directory of that title then holds
// one subdirectory per slot (`Slot 1`, `Slot 2`, ...), and the active one is what the game sees.
// Titles without a state file keep the single save layout.
namespace FileSys::SaveSlots {

constexpr const char* FirstSlotName = "Slot 1";
/// Kept in each save directory that holds slots, so a copy of it still knows its active slot.
constexpr const char* ActiveSlotMarker = ".lichii_active_slot";

/// Path of the state file, relative to the save root.
std::string StatePath(u64 title_id);

/// The active slot of a title that uses slots, read through the VFS save root.
std::optional<std::string> GetActiveSlot(const VirtualDir& save_root, u64 title_id);

struct State {
    bool enabled{};
    std::string active;
    std::vector<std::string> slot_names;
};

// The functions below work on the real save root and must only run while the title is stopped.

State GetState(const std::filesystem::path& save_root, u64 title_id);

/// Moves the title's existing saves into `Slot 1` and starts using slots. Also finishes an
/// interrupted move and moves saves that appeared outside the slots, e.g. from an import, into the
/// active slot. Fails for titles whose saves use the masked newer layout.
bool Enable(const std::filesystem::path& save_root, u64 title_id, std::string* error = nullptr);

/// Adds a slot and returns its name. With copy_from, that slot's saves are copied into it;
/// otherwise the slot starts empty and the game creates a new save in it.
std::optional<std::string> CreateSlot(const std::filesystem::path& save_root, u64 title_id,
                                      const std::optional<std::string>& copy_from,
                                      std::string* error = nullptr);

bool SetActiveSlot(const std::filesystem::path& save_root, u64 title_id, const std::string& slot,
                   std::string* error = nullptr);

/// Removes a slot and its saves. The active slot and the last slot cannot be removed. Also cleans
/// up after a deletion that failed once the state had forgotten the slot.
bool DeleteSlot(const std::filesystem::path& save_root, u64 title_id, const std::string& slot,
                std::string* error = nullptr);

/// Marks a save directory of a title using slots, e.g. one a restore creates, so its slots are not
/// taken for game data. The title's slot changes keep the value current.
bool MarkSaveDirectory(const std::filesystem::path& base, const std::string& active);

/// Slot directories a failed deletion left on disk after the state forgot them.
std::vector<std::string> LeftoverSlots(const std::filesystem::path& save_root, u64 title_id);

/// After a profile's saves were imported: an unmarked save directory of that profile is an ordinary
/// save, even if its only directory is named like the active slot, and moves whole into the active
/// slot. The slots of a marked one join the title's slots. Then runs RecoverState. `profile` is the
/// profile's directory name (32 hex digits).
bool RecoverImportedSave(const std::filesystem::path& save_root, u64 title_id,
                         const std::string& profile, std::string* error = nullptr);

/// Runs Enable when the save directories need it: an interrupted move, directories with slot
/// markers but no state file (an import or a copy from another install), or saves outside the
/// slots of a title using them. Returns true if it changed anything. A failure sets `error`, which
/// tells it from "nothing to do".
bool RecoverState(const std::filesystem::path& save_root, u64 title_id,
                  std::string* error = nullptr);

struct SaveDirectory {
    /// The account or device save directory of the title.
    std::filesystem::path base;
    /// base, relative to the save root.
    std::filesystem::path relative;
    /// The slot's saves: the slot inside base, or base itself without slots.
    std::filesystem::path path;
};

/// The title's existing account and device save directories in the legacy layout, for the given
/// slot or the active one. Empty, with `error` set, if the save root cannot be listed.
std::vector<SaveDirectory> GetSaveDirectories(const std::filesystem::path& save_root, u64 title_id,
                                              const std::optional<std::string>& slot = {},
                                              std::string* error = nullptr);

/// Titles with saves or slots, read from directory names.
std::vector<u64> ListTitles(const std::filesystem::path& save_root);

} // namespace FileSys::SaveSlots
