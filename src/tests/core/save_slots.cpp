// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <fstream>
#include <random>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "core/file_sys/save_slots.h"
#include "core/file_sys/savedata_factory.h"
#include "core/file_sys/vfs/vfs_real.h"

namespace {

namespace fs = std::filesystem;
using namespace FileSys;

constexpr u64 TitleId = 0x0100ABCD12340000;

struct TempRoot {
    TempRoot() {
        path = fs::temp_directory_path() /
               fmt::format("lichii_save_slots_{:016x}", std::random_device{}());
        fs::create_directories(path);
    }
    ~TempRoot() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    fs::path path;
};

void WriteText(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream{path, std::ios::binary} << text;
}

std::string ReadText(const fs::path& path) {
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

std::string FullPath(const fs::path& root, SaveDataType type, u128 user) {
    RealVfsFilesystem vfs;
    const auto dir = vfs.OpenDirectory(Common::FS::PathToUTF8String(root), OpenMode::Read);
    return SaveDataFactory::GetFullPath(0, dir, SaveDataSpaceId::User, type, TitleId, user, 0);
}

} // Anonymous namespace

TEST_CASE("Save slots migrate, create and switch", "[core][save_slots]") {
    TempRoot root;
    const u128 user{0x1111, 0x2222};
    const auto account =
        root.path / "user/save/0000000000000000/00000000000022220000000000001111/0100ABCD12340000";
    const auto device =
        root.path / "user/save/0000000000000000/00000000000000000000000000000000/0100ABCD12340000";
    WriteText(account / "game.sav", "account save");
    WriteText(device / "shared.sav", "device save");

    // Without a state file the single save layout is kept.
    CHECK_FALSE(SaveSlots::GetState(root.path, TitleId).enabled);
    CHECK(FullPath(root.path, SaveDataType::Account, user) ==
          "/user/save/0000000000000000/00000000000022220000000000001111/0100ABCD12340000");

    REQUIRE(SaveSlots::Enable(root.path, TitleId));
    CHECK(ReadText(account / "Slot 1/game.sav") == "account save");
    CHECK(ReadText(device / "Slot 1/shared.sav") == "device save");
    CHECK_FALSE(fs::exists(account / "game.sav"));
    CHECK(FullPath(root.path, SaveDataType::Account, user) ==
          "/user/save/0000000000000000/00000000000022220000000000001111/0100ABCD12340000/Slot 1");
    // Enabling again does not nest the slots.
    REQUIRE(SaveSlots::Enable(root.path, TitleId));
    CHECK_FALSE(fs::exists(account / "Slot 1/Slot 1"));

    const auto empty = SaveSlots::CreateSlot(root.path, TitleId, std::nullopt);
    REQUIRE(empty == "Slot 2");
    CHECK_FALSE(fs::exists(account / "Slot 2"));

    const auto copy = SaveSlots::CreateSlot(root.path, TitleId, SaveSlots::FirstSlotName);
    REQUIRE(copy == "Slot 3");
    CHECK(ReadText(account / "Slot 3/game.sav") == "account save");

    REQUIRE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 2"));
    const auto state = SaveSlots::GetState(root.path, TitleId);
    CHECK(state.enabled);
    CHECK(state.active == "Slot 2");
    CHECK(state.slot_names == std::vector<std::string>{"Slot 1", "Slot 2", "Slot 3"});
    CHECK(FullPath(root.path, SaveDataType::Device, {}) ==
          "/user/save/0000000000000000/00000000000000000000000000000000/0100ABCD12340000/Slot 2");

    CHECK_FALSE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 9"));
    CHECK_FALSE(SaveSlots::SetActiveSlot(root.path, TitleId, "../escape"));
}

TEST_CASE("Save slots recover an interrupted migration", "[core][save_slots]") {
    TempRoot root;
    const auto account =
        root.path / "user/save/0000000000000000/00000000000022220000000000001111/0100ABCD12340000";
    auto migrating = account;
    migrating += ".lichii_migrating";
    WriteText(migrating / "game.sav", "old save");

    REQUIRE(SaveSlots::Enable(root.path, TitleId));
    CHECK(ReadText(account / "Slot 1/game.sav") == "old save");
    CHECK_FALSE(fs::exists(migrating));
}

TEST_CASE("Save slots work for a title without saves", "[core][save_slots]") {
    TempRoot root;
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, SaveSlots::FirstSlotName) == "Slot 2");
    REQUIRE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 2"));
    CHECK(FullPath(root.path, SaveDataType::Account, u128{1, 2}).ends_with("/Slot 2"));
}

TEST_CASE("Save slots recover their state from copied directories", "[core][save_slots]") {
    TempRoot root;
    const auto account =
        root.path / "user/save/0000000000000000/00000000000022220000000000001111/0100ABCD12340000";
    WriteText(account / "game.sav", "one");
    REQUIRE(SaveSlots::Enable(root.path, TitleId));
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, SaveSlots::FirstSlotName) == "Slot 2");
    REQUIRE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 2"));
    CHECK(ReadText(account / SaveSlots::ActiveSlotMarker) == "Slot 2\n");

    // An export of the profile's saves carries the directories but not the state file.
    fs::remove(root.path / "user/save_slots/0100ABCD12340000");
    CHECK_FALSE(SaveSlots::GetState(root.path, TitleId).enabled);
    REQUIRE(SaveSlots::RecoverState(root.path, TitleId));
    const auto state = SaveSlots::GetState(root.path, TitleId);
    CHECK(state.active == "Slot 2");
    CHECK(state.slot_names == std::vector<std::string>{"Slot 1", "Slot 2"});

    // Enabling never nests slots, even without a state file.
    fs::remove(root.path / "user/save_slots/0100ABCD12340000");
    REQUIRE(SaveSlots::Enable(root.path, TitleId));
    CHECK_FALSE(fs::exists(account / "Slot 1/Slot 1"));
    CHECK(SaveSlots::GetState(root.path, TitleId).active == "Slot 2");
}

TEST_CASE("Save slots leave single saves alone when recovering", "[core][save_slots]") {
    TempRoot root;
    const auto account =
        root.path / "user/save/0000000000000000/00000000000022220000000000001111/0100ABCD12340000";
    WriteText(account / "Slot 1/inner.sav", "game data");
    WriteText(account / "game.sav", "root file");
    CHECK_FALSE(SaveSlots::RecoverState(root.path, TitleId));
    CHECK_FALSE(SaveSlots::GetState(root.path, TitleId).enabled);

    const auto dirs = SaveSlots::GetSaveDirectories(root.path, TitleId);
    REQUIRE(dirs.size() == 1);
    CHECK(dirs.front().path == account);
    CHECK(dirs.front().relative.generic_string() ==
          "user/save/0000000000000000/00000000000022220000000000001111/0100ABCD12340000");
}

TEST_CASE("Save slots copy any slot and list titles", "[core][save_slots]") {
    TempRoot root;
    const auto account =
        root.path / "user/save/0000000000000000/00000000000022220000000000001111/0100ABCD12340000";
    WriteText(account / "game.sav", "one");
    WriteText(root.path / "user/save/0000000000000000/00000000000022220000000000001111/" /
                  "0100000000001000/other.sav",
              "other game");
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, std::nullopt) == "Slot 2");
    WriteText(account / "Slot 2/game.sav", "two");

    // Copies come from the named slot, not the active one.
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, "Slot 2") == "Slot 3");
    CHECK(ReadText(account / "Slot 3/game.sav") == "two");
    CHECK(SaveSlots::GetState(root.path, TitleId).active == "Slot 1");
    CHECK_FALSE(SaveSlots::CreateSlot(root.path, TitleId, "Slot 9").has_value());

    const auto dirs = SaveSlots::GetSaveDirectories(root.path, TitleId, "Slot 3");
    REQUIRE(dirs.size() == 1);
    CHECK(dirs.front().path == account / "Slot 3");

    CHECK(SaveSlots::ListTitles(root.path) == std::vector<u64>{0x0100000000001000, TitleId});
}

TEST_CASE("Save slots delete inactive slots only", "[core][save_slots]") {
    TempRoot root;
    const auto account =
        root.path / "user/save/0000000000000000/00000000000022220000000000001111/0100ABCD12340000";
    WriteText(account / "game.sav", "one");
    CHECK_FALSE(SaveSlots::DeleteSlot(root.path, TitleId, "Slot 1"));
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, SaveSlots::FirstSlotName) == "Slot 2");
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, std::nullopt) == "Slot 3");

    CHECK_FALSE(SaveSlots::DeleteSlot(root.path, TitleId, "Slot 1"));
    CHECK_FALSE(SaveSlots::DeleteSlot(root.path, TitleId, "Slot 9"));
    REQUIRE(SaveSlots::DeleteSlot(root.path, TitleId, "Slot 2"));
    CHECK_FALSE(fs::exists(account / "Slot 2"));
    CHECK(ReadText(account / "Slot 1/game.sav") == "one");
    CHECK(SaveSlots::GetState(root.path, TitleId).slot_names ==
          std::vector<std::string>{"Slot 1", "Slot 3"});
    // An empty slot has no directory but can still be deleted.
    REQUIRE(SaveSlots::DeleteSlot(root.path, TitleId, "Slot 3"));
    CHECK(SaveSlots::GetState(root.path, TitleId).slot_names == std::vector<std::string>{"Slot 1"});
}

namespace {
fs::path Profile(const fs::path& root, std::string_view user) {
    return root / "user/save/0000000000000000" / user / "0100ABCD12340000";
}
} // Anonymous namespace

TEST_CASE("Save slots resume a migration interrupted at every step", "[core][save_slots]") {
    constexpr std::string_view UserA = "00000000000022220000000000001111";
    constexpr std::string_view UserB = "00000000000044440000000000003333";
    // Profile A finished each step below; profile B has not started.
    for (int step = 0; step < 5; ++step) {
        TempRoot root;
        const auto a = Profile(root.path, UserA);
        const auto b = Profile(root.path, UserB);
        WriteText(b / "b.sav", "b");
        auto migrating = a;
        migrating += ".lichii_migrating";
        auto staged = a;
        staged += ".lichii_new";
        switch (step) {
        case 0: // Renamed away.
            WriteText(migrating / "a.sav", "a");
            break;
        case 1: // Staging directory created.
            WriteText(migrating / "a.sav", "a");
            fs::create_directories(staged);
            break;
        case 2: // Moved into the slot, marker not written.
            WriteText(staged / "Slot 1/a.sav", "a");
            break;
        case 3: // Marker written, final rename not done.
            WriteText(staged / "Slot 1/a.sav", "a");
            WriteText(staged / SaveSlots::ActiveSlotMarker, "Slot 1\n");
            break;
        case 4: // Done.
            WriteText(a / "Slot 1/a.sav", "a");
            WriteText(a / SaveSlots::ActiveSlotMarker, "Slot 1\n");
            break;
        }
        CAPTURE(step);
        REQUIRE(SaveSlots::RecoverState(root.path, TitleId));
        CHECK(ReadText(a / "Slot 1/a.sav") == "a");
        CHECK(ReadText(b / "Slot 1/b.sav") == "b");
        CHECK_FALSE(fs::exists(a / "Slot 1/Slot 1"));
        CHECK_FALSE(fs::exists(migrating));
        CHECK_FALSE(fs::exists(staged));
        CHECK(SaveSlots::GetState(root.path, TitleId).enabled);
    }
}

TEST_CASE("Save slots need a marker to recognize a slot layout", "[core][save_slots]") {
    TempRoot root;
    const auto account = Profile(root.path, "00000000000022220000000000001111");
    // A game's own save that happens to hold only a "Slot 1" directory.
    WriteText(account / "Slot 1/game.sav", "game data");
    CHECK_FALSE(SaveSlots::RecoverState(root.path, TitleId));
    REQUIRE(SaveSlots::Enable(root.path, TitleId));
    CHECK(ReadText(account / "Slot 1/Slot 1/game.sav") == "game data");
    CHECK(FullPath(root.path, SaveDataType::Account, u128{0x1111, 0x2222})
              .ends_with("0100ABCD12340000/Slot 1"));
}

TEST_CASE("Save slots take in imported saves", "[core][save_slots]") {
    TempRoot root;
    const auto a = Profile(root.path, "00000000000022220000000000001111");
    const auto b = Profile(root.path, "00000000000044440000000000003333");

    SECTION("A slotted import next to an ordinary save") {
        WriteText(a / "Slot 2/a.sav", "a");
        WriteText(a / SaveSlots::ActiveSlotMarker, "Slot 2\n");
        WriteText(b / "b.sav", "b");
        REQUIRE(SaveSlots::RecoverState(root.path, TitleId));
        CHECK(SaveSlots::GetState(root.path, TitleId).active == "Slot 2");
        CHECK(ReadText(b / "Slot 2/b.sav") == "b");
    }
    SECTION("An ordinary import into a title using slots") {
        WriteText(a / "a.sav", "a");
        REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, std::nullopt) == "Slot 2");
        REQUIRE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 2"));
        fs::remove_all(a);
        WriteText(a / "imported.sav", "imported");
        REQUIRE(SaveSlots::RecoverState(root.path, TitleId));
        CHECK(ReadText(a / "Slot 2/imported.sav") == "imported");
    }
    SECTION("An ordinary import whose only directory looks like another slot") {
        WriteText(a / "a.sav", "a");
        REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, std::nullopt) == "Slot 2");
        REQUIRE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 2"));
        fs::remove_all(a);
        WriteText(a / "Slot 1/game.sav", "imported");
        REQUIRE(SaveSlots::RecoverState(root.path, TitleId));
        CHECK(ReadText(a / "Slot 2/Slot 1/game.sav") == "imported");
    }
    SECTION("A new profile's first save under slots is left alone") {
        WriteText(a / "a.sav", "a");
        REQUIRE(SaveSlots::Enable(root.path, TitleId));
        WriteText(b / "Slot 1/b.sav", "b");
        CHECK_FALSE(SaveSlots::RecoverState(root.path, TitleId));
        CHECK(ReadText(b / "Slot 1/b.sav") == "b");
    }
}

TEST_CASE("Save slots retry failed deletions and skip their leftovers", "[core][save_slots]") {
    TempRoot root;
    const auto account = Profile(root.path, "00000000000022220000000000001111");
    WriteText(account / "game.sav", "one");
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, SaveSlots::FirstSlotName) == "Slot 2");
    // As if a deletion forgot Slot 2 but could not remove its files.
    REQUIRE(SaveSlots::DeleteSlot(root.path, TitleId, "Slot 2"));
    WriteText(account / "Slot 2/stray.sav", "stray");
    CHECK(SaveSlots::LeftoverSlots(root.path, TitleId) == std::vector<std::string>{"Slot 2"});
    CHECK(SaveSlots::CreateSlot(root.path, TitleId, std::nullopt) == "Slot 3");
    REQUIRE(SaveSlots::DeleteSlot(root.path, TitleId, "Slot 2"));
    CHECK_FALSE(fs::exists(account / "Slot 2"));
    CHECK(SaveSlots::LeftoverSlots(root.path, TitleId).empty());
}

TEST_CASE("Save slots stay off for the masked layout", "[core][save_slots]") {
    TempRoot root;
    WriteText(root.path / "user/save/device/0100ABCD12340000/0/shared.sav", "device");
    CHECK_FALSE(SaveSlots::Enable(root.path, TitleId));
    CHECK_FALSE(SaveSlots::GetState(root.path, TitleId).enabled);
}

TEST_CASE("Save slots move loose entries without nesting slots", "[core][save_slots]") {
    TempRoot root;
    const auto a = Profile(root.path, "00000000000022220000000000001111");
    const auto b = Profile(root.path, "00000000000044440000000000003333");
    WriteText(a / "a.sav", "a");
    REQUIRE(SaveSlots::Enable(root.path, TitleId));

    SECTION("Next to the slots of a marked base") {
        WriteText(a / "imported.sav", "imported");
        REQUIRE(SaveSlots::RecoverState(root.path, TitleId));
        CHECK(ReadText(a / "Slot 1/imported.sav") == "imported");
        CHECK(ReadText(a / "Slot 1/a.sav") == "a");
    }
    SECTION("Next to the slots of a new profile's base") {
        WriteText(b / "Slot 1/old.sav", "old");
        WriteText(b / "imported.sav", "imported");
        REQUIRE(SaveSlots::RecoverState(root.path, TitleId));
        CHECK(ReadText(b / "Slot 1/old.sav") == "old");
        CHECK(ReadText(b / "Slot 1/imported.sav") == "imported");
        CHECK_FALSE(fs::exists(b / "Slot 1/Slot 1"));
    }
    SECTION("A name taken in the slot stops the move") {
        WriteText(a / "a.sav", "loose copy");
        CHECK_FALSE(SaveSlots::Enable(root.path, TitleId));
        CHECK(ReadText(a / "a.sav") == "loose copy");
        CHECK(ReadText(a / "Slot 1/a.sav") == "a");
    }
}

TEST_CASE("Save slots only treat marked directories as slots when deleting", "[core][save_slots]") {
    TempRoot root;
    const auto a = Profile(root.path, "00000000000022220000000000001111");
    WriteText(a / "a.sav", "a");
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, std::nullopt) == "Slot 2");
    // A new profile's base: unmarked, so its "Slot 7" is game data.
    const auto b = Profile(root.path, "00000000000044440000000000003333");
    WriteText(b / "Slot 1/b.sav", "b");
    WriteText(b / "Slot 7/data.bin", "game data");
    CHECK(SaveSlots::LeftoverSlots(root.path, TitleId).empty());
    CHECK_FALSE(SaveSlots::DeleteSlot(root.path, TitleId, "Slot 7"));
    CHECK(ReadText(b / "Slot 7/data.bin") == "game data");
}

TEST_CASE("Save slots stop on unreadable directories", "[core][save_slots]") {
    TempRoot root;
    const auto a = Profile(root.path, "00000000000022220000000000001111");
    WriteText(a / "a.sav", "a");
    REQUIRE(SaveSlots::Enable(root.path, TitleId));
    WriteText(a / "loose.sav", "loose");
    const auto user = a.parent_path();
    fs::permissions(user, fs::perms::none);
    std::error_code ec;
    const bool readable = fs::exists(a / "Slot 1", ec) && !ec;
    if (!readable) { // Root reads everything.
        std::string error;
        CHECK_FALSE(SaveSlots::Enable(root.path, TitleId, &error));
        CHECK_FALSE(error.empty());
        CHECK(SaveSlots::GetSaveDirectories(root.path, TitleId, std::nullopt, &error).empty());
        CHECK_FALSE(SaveSlots::DeleteSlot(root.path, TitleId, "Slot 1", &error));
    }
    fs::permissions(user, fs::perms::owner_all);
    CHECK(ReadText(a / "loose.sav") == "loose");
}

TEST_CASE("Save slots take in an import named like the active slot", "[core][save_slots]") {
    TempRoot root;
    constexpr std::string_view User = "00000000000022220000000000001111";
    const auto a = Profile(root.path, User);
    WriteText(a / "a.sav", "a");
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, std::nullopt) == "Slot 2");
    REQUIRE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 2"));
    fs::remove_all(a);
    WriteText(a / "Slot 2/game.sav", "imported");
    // Looks like a new profile's save on disk; only the import knows better.
    CHECK_FALSE(SaveSlots::RecoverState(root.path, TitleId));
    REQUIRE(SaveSlots::RecoverImportedSave(root.path, TitleId, std::string{User}));
    CHECK(ReadText(a / "Slot 2/Slot 2/game.sav") == "imported");
    // A slotted export carries its markers and stays as it is.
    CHECK_FALSE(SaveSlots::RecoverImportedSave(root.path, TitleId, std::string{User}));
    CHECK(ReadText(a / "Slot 2/Slot 2/game.sav") == "imported");
}

TEST_CASE("Save slots keep the old slot when a marker cannot be written", "[core][save_slots]") {
    TempRoot root;
    const auto a = Profile(root.path, "00000000000022220000000000001111");
    const auto b = Profile(root.path, "00000000000044440000000000003333");
    WriteText(a / "a.sav", "a");
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, std::nullopt) == "Slot 2");
    // A new profile's save whose marker cannot be written.
    WriteText(b / "Slot 1/b.sav", "b");
    fs::create_directories(b / SaveSlots::ActiveSlotMarker);

    CHECK_FALSE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 2"));
    CHECK(SaveSlots::GetState(root.path, TitleId).active == "Slot 1");
    SaveSlots::RecoverState(root.path, TitleId);
    CHECK(ReadText(b / "Slot 1/b.sav") == "b");
    CHECK_FALSE(fs::exists(b / "Slot 2"));
}

TEST_CASE("Save slots handle markers that cannot be read or are half written",
          "[core][save_slots]") {
    TempRoot root;
    const auto a = Profile(root.path, "00000000000022220000000000001111");
    WriteText(a / "a.sav", "a");
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, SaveSlots::FirstSlotName) == "Slot 2");

    SECTION("An interrupted marker write is not a loose save") {
        WriteText(a / (std::string(SaveSlots::ActiveSlotMarker) + ".tmp"), "Slot");
        CHECK_FALSE(SaveSlots::RecoverState(root.path, TitleId));
        CHECK_FALSE(fs::exists(a / "Slot 1" / (std::string(SaveSlots::ActiveSlotMarker) + ".tmp")));
    }
    SECTION("An unreadable marker still marks the base") {
        fs::permissions(a / SaveSlots::ActiveSlotMarker, fs::perms::none);
        REQUIRE(SaveSlots::DeleteSlot(root.path, TitleId, "Slot 2"));
        CHECK_FALSE(fs::exists(a / "Slot 2"));
        CHECK(ReadText(a / "Slot 1/a.sav") == "a");
        fs::permissions(a / SaveSlots::ActiveSlotMarker, fs::perms::owner_all);
    }
    SECTION("A failed state write puts the markers back") {
        fs::create_directories(root.path / "user/save_slots/0100ABCD12340000.tmp");
        CHECK_FALSE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 2"));
        CHECK(SaveSlots::GetState(root.path, TitleId).active == "Slot 1");
        CHECK(ReadText(a / SaveSlots::ActiveSlotMarker) == "Slot 1\n");
    }
}

TEST_CASE("Save slots keep imported slots and recorded active slots", "[core][save_slots]") {
    TempRoot root;
    constexpr std::string_view UserA = "00000000000022220000000000001111";
    constexpr std::string_view UserB = "00000000000044440000000000003333";
    const auto a = Profile(root.path, UserA);
    const auto b = Profile(root.path, UserB);

    SECTION("A slotted import registers its slots") {
        WriteText(a / "a.sav", "a");
        REQUIRE(SaveSlots::Enable(root.path, TitleId));
        WriteText(b / "Slot 2/b.sav", "b");
        WriteText(b / SaveSlots::ActiveSlotMarker, "Slot 2\n");
        CHECK(SaveSlots::LeftoverSlots(root.path, TitleId) == std::vector<std::string>{"Slot 2"});
        REQUIRE(SaveSlots::RecoverImportedSave(root.path, TitleId, std::string{UserB}));
        CHECK(SaveSlots::GetState(root.path, TitleId).slot_names ==
              std::vector<std::string>{"Slot 1", "Slot 2"});
        CHECK(SaveSlots::LeftoverSlots(root.path, TitleId).empty());
        REQUIRE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 2"));
        CHECK(ReadText(b / "Slot 2/b.sav") == "b");
    }
    SECTION("A marker without a slot name stops recovery") {
        WriteText(a / "Slot 2/a.sav", "a");
        WriteText(a / SaveSlots::ActiveSlotMarker, "");
        std::string error;
        CHECK_FALSE(SaveSlots::Enable(root.path, TitleId, &error));
        CHECK_FALSE(error.empty());
        CHECK_FALSE(SaveSlots::GetState(root.path, TitleId).enabled);
        CHECK(ReadText(a / SaveSlots::ActiveSlotMarker).empty());
    }
    SECTION("A marker that cannot be written leaves the switch undone") {
        WriteText(a / "a.sav", "a");
        WriteText(b / "b.sav", "b");
        REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, std::nullopt) == "Slot 2");
        // One base's marker turns into a directory, so writing it fails.
        fs::remove(b / SaveSlots::ActiveSlotMarker);
        fs::create_directories(b / SaveSlots::ActiveSlotMarker);
        CHECK_FALSE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 2"));
        CHECK(ReadText(a / SaveSlots::ActiveSlotMarker) == "Slot 1\n");
        CHECK(SaveSlots::GetState(root.path, TitleId).active == "Slot 1");
    }
}

TEST_CASE("Save slots reject names Lichii does not create", "[core][save_slots]") {
    TempRoot root;
    const auto a = Profile(root.path, "00000000000022220000000000001111");
    WriteText(a / "Slot 2/a.sav", "a");
    WriteText(a / "B/b.sav", "b");
    WriteText(a / SaveSlots::ActiveSlotMarker, "B\n");
    // A marker without a valid name stops recovery instead of guessing.
    CHECK_FALSE(SaveSlots::RecoverState(root.path, TitleId));
    CHECK_FALSE(SaveSlots::GetState(root.path, TitleId).enabled);
    CHECK(ReadText(a / "B/b.sav") == "b");

    WriteText(root.path / "user/save_slots/0100ABCD12340000", "B\nSlot 2\n");
    CHECK_FALSE(SaveSlots::GetState(root.path, TitleId).enabled);
}

TEST_CASE("Save slots sort huge slot numbers", "[core][save_slots]") {
    TempRoot root;
    const auto a = Profile(root.path, "00000000000022220000000000001111");
    WriteText(a / "Slot 99999999999999999999/x.sav", "x");
    WriteText(a / "Slot 2147483647/y.sav", "y");
    WriteText(a / "Slot 10/z.sav", "z");
    WriteText(a / SaveSlots::ActiveSlotMarker, "Slot 10\n");
    REQUIRE(SaveSlots::RecoverState(root.path, TitleId));
    CHECK(SaveSlots::GetState(root.path, TitleId).slot_names ==
          std::vector<std::string>{"Slot 10", "Slot 2147483647", "Slot 99999999999999999999"});
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, std::nullopt) == "Slot 2147483648");
}

TEST_CASE("Save slots keep a new profile's first save through export and import",
          "[core][save_slots]") {
    TempRoot root;
    constexpr std::string_view UserA = "00000000000022220000000000001111";
    constexpr std::string_view UserB = "00000000000044440000000000003333";
    WriteText(Profile(root.path, UserA) / "a.sav", "a");
    REQUIRE(SaveSlots::CreateSlot(root.path, TitleId, std::nullopt) == "Slot 2");
    REQUIRE(SaveSlots::SetActiveSlot(root.path, TitleId, "Slot 2"));
    // Profile B's first save, written by the game: unmarked.
    const auto b = Profile(root.path, UserB);
    WriteText(b / "Slot 2/game.sav", "b");

    // The profile export marks the slotted saves first.
    REQUIRE(SaveSlots::Enable(root.path, TitleId));
    CHECK(fs::exists(b / SaveSlots::ActiveSlotMarker));
    TempRoot exported;
    fs::copy(b, exported.path / "save", fs::copy_options::recursive);

    // The import replaces the profile's saves with the archive's.
    fs::remove_all(b);
    fs::copy(exported.path / "save", b, fs::copy_options::recursive);
    SaveSlots::RecoverImportedSave(root.path, TitleId, std::string{UserB});
    CHECK(ReadText(b / "Slot 2/game.sav") == "b");
    CHECK_FALSE(fs::exists(b / "Slot 2/Slot 2"));
}

TEST_CASE("Save slots report a save directory that cannot be marked", "[core][save_slots]") {
    TempRoot root;
    const auto a = Profile(root.path, "00000000000022220000000000001111");
    WriteText(a / "a.sav", "a");
    REQUIRE(SaveSlots::Enable(root.path, TitleId));
    // A new profile's first save in a directory that is readable but not writable.
    const auto b = Profile(root.path, "00000000000044440000000000003333");
    WriteText(b / "Slot 1/b.sav", "b");
    fs::permissions(b, fs::perms::owner_read | fs::perms::owner_exec);
    std::error_code ec;
    const bool writable = std::ofstream{b / "probe"}.good();
    fs::remove(b / "probe", ec);
    if (!writable) { // Root writes anywhere.
        std::string error;
        CHECK_FALSE(SaveSlots::Enable(root.path, TitleId, &error));
        CHECK_FALSE(error.empty());
    }
    fs::permissions(b, fs::perms::owner_all);
    CHECK(ReadText(b / "Slot 1/b.sav") == "b");
}

TEST_CASE("Save slots report failed import recovery apart from nothing to do",
          "[core][save_slots]") {
    TempRoot root;
    constexpr std::string_view UserB = "00000000000044440000000000003333";
    WriteText(Profile(root.path, "00000000000022220000000000001111") / "a.sav", "a");
    REQUIRE(SaveSlots::Enable(root.path, TitleId));
    std::string error;
    CHECK_FALSE(SaveSlots::RecoverImportedSave(root.path, TitleId, std::string{UserB}, &error));
    CHECK(error.empty());

    // A slotted import whose new slot cannot be registered.
    const auto b = Profile(root.path, UserB);
    WriteText(b / "Slot 2/b.sav", "b");
    WriteText(b / SaveSlots::ActiveSlotMarker, "Slot 2\n");
    fs::create_directories(root.path / "user/save_slots/0100ABCD12340000.tmp");
    CHECK_FALSE(SaveSlots::RecoverImportedSave(root.path, TitleId, std::string{UserB}, &error));
    CHECK_FALSE(error.empty());
}

TEST_CASE("Save slots report a marker that cannot be written after moving loose saves",
          "[core][save_slots]") {
    TempRoot root;
    constexpr std::string_view UserB = "00000000000044440000000000003333";
    WriteText(Profile(root.path, "00000000000022220000000000001111") / "a.sav", "a");
    REQUIRE(SaveSlots::Enable(root.path, TitleId));
    const auto b = Profile(root.path, UserB);
    WriteText(b / "Slot 1/b.sav", "b");
    WriteText(b / SaveSlots::ActiveSlotMarker, "Slot 1\n");
    WriteText(b / "loose.sav", "loose");
    // The marker's temporary file is taken, so rewriting the marker fails.
    fs::create_directories(b / (std::string(SaveSlots::ActiveSlotMarker) + ".tmp"));
    std::string error;
    CHECK_FALSE(SaveSlots::RecoverImportedSave(root.path, TitleId, std::string{UserB}, &error));
    CHECK_FALSE(error.empty());
    CHECK(ReadText(b / "Slot 1/loose.sav") == "loose");
}
