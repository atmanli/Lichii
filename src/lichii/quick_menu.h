// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <vector>

#include <QDialog>
#include <QStringList>
#include <QTimer>

class QLabel;
class QListWidget;

namespace Core::HID {
enum class ControllerTriggerType;
class EmulatedController;
class HIDCore;
} // namespace Core::HID

/// In-game menu drawn over the render window, driven by the controller, keyboard or touch.
class QuickMenu final : public QDialog {
    Q_OBJECT

public:
    enum class Action {
        ReturnToGame,
        PauseGame,
        Restart,
        ExitGame,
        CloseApp,
        SwitchSlot,
        NewEmptySlot,
        CopySlot,
        OpenSaveFolder,
        OpenBackupFolder,
        RestoreBackup,
    };

    struct BackupEntry {
        QString label;
        QString path;
    };

    struct Info {
        QString game_title;
        bool exit_locked{};
        QString active_slot;
        QStringList slot_names;
        /// Backs up the active slot and returns a message for the user.
        std::function<QString()> back_up;
        std::function<std::vector<BackupEntry>()> list_backups;
    };

    explicit QuickMenu(QWidget* parent, Core::HID::HIDCore& hid_core);
    ~QuickMenu() override;

    void Open(const Info& info);
    /// Closes as if Back were pressed on the main page.
    void Cancel();
    /// Closes without emitting anything, e.g. when emulation stopped underneath.
    void ForceClose();
    /// Shown, or closed but waiting for the buttons to be released before acting.
    bool IsActive() const;

signals:
    /// argument is the slot for SwitchSlot and the backup path for RestoreBackup.
    void ActionChosen(QuickMenu::Action action, const QString& argument);
    /// Closed with Back: the game should return to the state it had when the menu opened.
    void Dismissed();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void reject() override;

private:
    struct Entry {
        QString text;
        std::function<void()> on_select;
    };

    struct InputState {
        bool up{};
        bool down{};
        bool a{};
        bool b{};
        bool any{};
    };

    void ShowMain(int selected = 0);
    void ShowSaveData(int selected = 0, const QString& status = {});
    void ShowBackups(int selected = 0);
    void ShowConfirm(const QString& title, const QString& text, const QString& confirm_text,
                     std::function<void()> on_confirm, std::function<void()> on_cancel);
    void SetPage(const QString& title, const QString& subtitle, std::vector<Entry> new_entries,
                 int selected, std::function<void()> on_back);

    void Move(int delta);
    void Activate();
    void Back();
    void Finish(std::function<void()> action);
    void RunPending();

    void UpdateLayout();
    void RegisterControllers();
    void UnregisterControllers();
    InputState ReadInput() const;
    void OnControllerUpdate(Core::HID::ControllerTriggerType type);
    void HandleInput(const InputState& state);

    Info info;
    std::vector<Entry> entries;
    std::function<void()> back_action;
    std::function<void()> pending;

    QWidget* panel{};
    QLabel* title_label{};
    QLabel* subtitle_label{};
    QListWidget* list{};
    QLabel* hint_label{};

    QTimer repeat_timer;
    QTimer finish_timeout;
    int repeat_direction{};

    Core::HID::EmulatedController* player1{};
    Core::HID::EmulatedController* handheld{};
    int player1_callback{-1};
    int handheld_callback{-1};
    InputState last_input{};
};
