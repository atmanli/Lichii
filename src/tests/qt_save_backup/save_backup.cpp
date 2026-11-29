// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <quazip.h>
#include <quazipfile.h>
#include <quazipnewinfo.h>

#include "common/fs/path_util.h"
#include "core/file_sys/save_slots.h"
#include "qt_common/util/save_backup.h"

namespace {

namespace fs = std::filesystem;
namespace SaveSlots = FileSys::SaveSlots;
namespace SaveBackup = QtCommon::SaveBackup;

constexpr u64 TitleId = 0x0100ABCD12340000;

void WriteText(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream{path, std::ios::binary} << text;
}

std::string ReadText(const fs::path& path) {
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

} // Anonymous namespace

class SaveBackupTest : public QObject {
    Q_OBJECT

private:
    QTemporaryDir temp;
    fs::path root;
    fs::path account;

private slots:
    void init() {
        root = temp.path().toStdU16String();
        fs::remove_all(root);
        fs::create_directories(root / "nand");
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, root);
        Common::FS::SetEdenPath(Common::FS::EdenPath::SaveDir, root / "nand");
        // Never fall back to the real profile.
        QVERIFY(Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir) == root / "nand");
        QVERIFY(Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) == root);
        account = root / "nand/user/save/0000000000000000/00000000000022220000000000001111" /
                  "0100ABCD12340000";
    }

    void createAndRestoreWithoutSlots() {
        WriteText(account / "game.sav", "first");
        std::string error;
        const auto zip = SaveBackup::Create(TitleId, &error);
        QVERIFY2(zip.has_value(), error.c_str());

        const auto backups = SaveBackup::List(TitleId);
        QCOMPARE(backups.size(), std::size_t{1});
        QCOMPARE(backups.front().slot, QStringLiteral("Slot 1"));
        QVERIFY(backups.front().time.isValid());

        WriteText(account / "game.sav", "second");
        WriteText(account / "extra.sav", "extra");
        QVERIFY2(SaveBackup::Restore(TitleId, *zip, &error), error.c_str());
        QCOMPARE(ReadText(account / "game.sav"), std::string{"first"});
        QVERIFY(!fs::exists(account / "extra.sav"));
        // The replaced save was backed up first.
        QCOMPARE(SaveBackup::List(TitleId).size(), std::size_t{2});
    }

    void restoreTargetsActiveSlot() {
        WriteText(account / "game.sav", "slot one");
        const auto zip = SaveBackup::Create(TitleId);
        QVERIFY(zip.has_value());

        const auto save_root = root / "nand";
        QVERIFY(SaveSlots::CreateSlot(save_root, TitleId, std::nullopt).has_value());
        QVERIFY(SaveSlots::SetActiveSlot(save_root, TitleId, "Slot 2"));
        std::string error;
        QVERIFY2(SaveBackup::Restore(TitleId, *zip, &error), error.c_str());
        QCOMPARE(ReadText(account / "Slot 2/game.sav"), std::string{"slot one"});
        QCOMPARE(ReadText(account / "Slot 1/game.sav"), std::string{"slot one"});
        QCOMPARE(ReadText(account / SaveSlots::ActiveSlotMarker), std::string{"Slot 2\n"});
    }

    void rejectsOtherGames() {
        WriteText(account / "game.sav", "data");
        const auto zip = SaveBackup::Create(TitleId);
        QVERIFY(zip.has_value());
        std::string error;
        QVERIFY(!SaveBackup::Restore(TitleId + 0x1000, *zip, &error));
        QVERIFY(!error.empty());
    }

    void exportAndImportChosenSlots() {
        const auto save_root = root / "nand";
        WriteText(account / "game.sav", "one");
        QCOMPARE(SaveSlots::CreateSlot(save_root, TitleId, SaveSlots::FirstSlotName),
                 std::optional<std::string>{"Slot 2"});
        WriteText(account / "Slot 2/game.sav", "two");

        std::string error;
        const auto zip = root / "exported.zip";
        QVERIFY2(SaveBackup::Export(TitleId, "Slot 2", zip, &error), error.c_str());
        const auto info = SaveBackup::Inspect(zip, &error);
        QVERIFY2(info.has_value(), error.c_str());
        QCOMPARE(info->title_id, TitleId);
        QCOMPARE(info->slot, std::string{"Slot 2"});
        QCOMPARE(info->profiles, std::vector<std::string>{"00000000000022220000000000001111"});

        const auto slot = SaveSlots::CreateSlot(save_root, TitleId, std::nullopt);
        QCOMPARE(slot, std::optional<std::string>{"Slot 3"});
        QVERIFY2(SaveBackup::Restore(TitleId, zip, &error, {.slot = *slot}), error.c_str());
        QCOMPARE(ReadText(account / "Slot 3/game.sav"), std::string{"two"});
        QCOMPARE(ReadText(account / "Slot 1/game.sav"), std::string{"one"});
        QCOMPARE(SaveSlots::GetState(save_root, TitleId).active, std::string{"Slot 1"});

        QVERIFY(!SaveBackup::Restore(TitleId, zip, &error, {.slot = "Slot 9"}));
        QVERIFY(SaveSlots::CreateSlot(save_root, TitleId, std::nullopt).has_value());
        QVERIFY(!SaveBackup::Export(TitleId, "Slot 4", root / "empty.zip", &error));
    }

    void importMapsProfilesFromAnotherDevice() {
        const auto device = root / "nand/user/save/0000000000000000" /
                            "00000000000000000000000000000000/0100ABCD12340000";
        WriteText(account / "game.sav", "from another device");
        WriteText(device / "shared.sav", "device");
        const auto zip = root / "other_device.zip";
        std::string error;
        QVERIFY2(SaveBackup::Export(TitleId, "Slot 1", zip, &error), error.c_str());

        fs::remove_all(root / "nand/user");
        const std::string profile = "0000000000003333000000000000AAAA";
        QVERIFY2(SaveBackup::Restore(TitleId, zip, &error,
                                     {.slot = {}, .profiles = {profile}, .profile = profile}),
                 error.c_str());
        const auto mapped = root / "nand/user/save/0000000000000000" / profile / "0100ABCD12340000";
        QCOMPARE(ReadText(mapped / "game.sav"), std::string{"from another device"});
        QCOMPARE(ReadText(device / "shared.sav"), std::string{"device"});
        QVERIFY(!fs::exists(account));
    }

    void restoreStopsWithoutSafetyBackup() {
        WriteText(account / "game.sav", "old");
        const auto zip = root / "old.zip";
        QVERIFY(SaveBackup::Export(TitleId, "Slot 1", zip));
        WriteText(account / "game.sav", "current");
        // The backups folder cannot be created.
        WriteText(root / "save_backups", "not a directory");
        std::string error;
        QVERIFY(!SaveBackup::Restore(TitleId, zip, &error));
        QVERIFY(!error.empty());
        QCOMPARE(ReadText(account / "game.sav"), std::string{"current"});
    }

    void restoreReplacesDeviceSave() {
        const auto device = root / "nand/user/save/0000000000000000" /
                            "00000000000000000000000000000000/0100ABCD12340000";
        WriteText(account / "game.sav", "old");
        const auto zip = root / "old.zip";
        QVERIFY(SaveBackup::Export(TitleId, "Slot 1", zip));
        WriteText(device / "shared.sav", "newer device save");
        std::string error;
        QVERIFY2(SaveBackup::Restore(TitleId, zip, &error), error.c_str());
        QVERIFY(!fs::exists(device));
        QCOMPARE(ReadText(account / "game.sav"), std::string{"old"});
    }

    void rejectsSymbolicLinks() {
        const auto zip_path = root / "link.zip";
        QuaZip zip(QString::fromStdU16String(zip_path.u16string()));
        QVERIFY(zip.open(QuaZip::mdCreate));
        const auto add = [&zip](const QString& name, const QByteArray& data, quint32 mode) {
            QuaZipNewInfo info(name);
            info.externalAttr = mode << 16;
            QuaZipFile file(&zip);
            return file.open(QIODevice::WriteOnly, info) && file.write(data) == data.size();
        };
        QVERIFY(add(QStringLiteral("lichii_save_backup.txt"),
                    QByteArrayLiteral("title=0100ABCD12340000\nslot=Slot 1\n"), 0100644));
        QVERIFY(add(QStringLiteral("escape"), QByteArrayLiteral("/tmp"), 0120777));
        zip.close();
        std::string error;
        QVERIFY(!SaveBackup::Inspect(zip_path, &error).has_value());
        QVERIFY(!fs::exists(root / "escape"));
    }

    void restoreReportsFailedRemoval() {
        WriteText(account / "new.sav", "new");
        const auto zip = root / "new.zip";
        QVERIFY(SaveBackup::Export(TitleId, "Slot 1", zip));
        fs::remove(account / "new.sav");
        WriteText(account / "locked/stale.sav", "stale");
        fs::permissions(account / "locked", fs::perms::owner_read | fs::perms::owner_exec);
        const auto unlock =
            qScopeGuard([this] { fs::permissions(account / "locked", fs::perms::owner_all); });
        std::error_code ec;
        const bool removable = fs::remove(account / "locked/stale.sav", ec);
        if (!removable) { // Root removes anything.
            std::string error;
            QVERIFY(!SaveBackup::Restore(TitleId, zip, &error));
            QVERIFY(!error.empty());
            QVERIFY(!fs::exists(root / "nand/user/save_slots/.restore_0100ABCD12340000"));
            // The pre-restore backup holds the stale save.
            QVERIFY(!SaveBackup::List(TitleId).empty());
        }
    }

    void restoreMarksNewSaveDirectories() {
        const auto save_root = root / "nand";
        const auto other = root / "nand/user/save/0000000000000000" /
                           "00000000000044440000000000003333/0100ABCD12340000";
        WriteText(other / "b.sav", "b");
        const auto zip = root / "b.zip";
        QVERIFY(SaveBackup::Export(TitleId, "Slot 1", zip));
        fs::remove_all(other);

        WriteText(account / "a.sav", "a");
        const auto slot = SaveSlots::CreateSlot(save_root, TitleId, std::nullopt);
        QVERIFY(slot.has_value());
        std::string error;
        QVERIFY2(SaveBackup::Restore(TitleId, zip, &error, {.slot = *slot}), error.c_str());
        QVERIFY(fs::exists(other / SaveSlots::ActiveSlotMarker));
        QVERIFY2(SaveSlots::SetActiveSlot(save_root, TitleId, *slot, &error), error.c_str());
        QCOMPARE(ReadText(other / *slot / "b.sav"), std::string{"b"});
    }

    void restoreSettlesUnmarkedSaveDirectories() {
        const auto save_root = root / "nand";
        const auto other = root / "nand/user/save/0000000000000000" /
                           "00000000000044440000000000003333/0100ABCD12340000";
        WriteText(other / "b.sav", "b");
        const auto zip = root / "b.zip";
        QVERIFY(SaveBackup::Export(TitleId, "Slot 1", zip));
        fs::remove_all(other);

        WriteText(account / "a.sav", "a");
        const auto slot = SaveSlots::CreateSlot(save_root, TitleId, std::nullopt);
        QVERIFY(slot.has_value());
        // Game data of a profile that appeared since, in a directory named like a slot.
        WriteText(other / "Slot 3/data.bin", "game data");
        std::string error;
        QVERIFY2(SaveBackup::Restore(TitleId, zip, &error, {.slot = *slot}), error.c_str());
        QCOMPARE(ReadText(other / "Slot 1/Slot 3/data.bin"), std::string{"game data"});
        QCOMPARE(ReadText(other / *slot / "b.sav"), std::string{"b"});
    }

    void noSaveData() {
        std::string error;
        QVERIFY(!SaveBackup::Create(TitleId, &error).has_value());
        QVERIFY(!error.empty());
    }
};

QTEST_GUILESS_MAIN(SaveBackupTest)
#include "save_backup.moc"
