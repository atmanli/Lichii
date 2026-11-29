// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QPainter>
#include <QScroller>
#include <QVBoxLayout>

#include "common/settings_input.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "lichii/quick_menu.h"

namespace {
constexpr int RepeatDelayMs = 400;
constexpr int RepeatIntervalMs = 110;
// Fallback if a button release never arrives (e.g. the controller was unplugged).
constexpr int FinishTimeoutMs = 1500;
} // Anonymous namespace

QuickMenu::QuickMenu(QWidget* parent, Core::HID::HIDCore& hid_core) : QDialog(parent) {
    setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint | Qt::WindowTitleHint |
                   Qt::WindowSystemMenuHint | Qt::CustomizeWindowHint);
    setWindowModality(Qt::NonModal);
    setAttribute(Qt::WA_TranslucentBackground);

    player1 = hid_core.GetEmulatedController(Core::HID::NpadIdType::Player1);
    handheld = hid_core.GetEmulatedController(Core::HID::NpadIdType::Handheld);

    panel = new QWidget(this);
    panel->setObjectName(QStringLiteral("quick_menu_panel"));
    panel->setAttribute(Qt::WA_StyledBackground);

    title_label = new QLabel(panel);
    title_label->setObjectName(QStringLiteral("quick_menu_title"));
    title_label->setWordWrap(true);
    subtitle_label = new QLabel(panel);
    subtitle_label->setObjectName(QStringLiteral("quick_menu_subtitle"));
    subtitle_label->setWordWrap(true);

    list = new QListWidget(panel);
    list->setObjectName(QStringLiteral("quick_menu_list"));
    list->setFocusPolicy(Qt::NoFocus);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    QScroller::grabGesture(list->viewport(), QScroller::TouchGesture);
    connect(list, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        list->setCurrentItem(item);
        Activate();
    });

    hint_label = new QLabel(tr("Ⓐ Select    Ⓑ Back"), panel);
    hint_label->setObjectName(QStringLiteral("quick_menu_hint"));
    hint_label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);

    auto* layout = new QVBoxLayout(panel);
    layout->addWidget(title_label);
    layout->addWidget(subtitle_label);
    layout->addWidget(list, 1);
    layout->addWidget(hint_label);

    repeat_timer.setSingleShot(false);
    connect(&repeat_timer, &QTimer::timeout, this, [this] {
        repeat_timer.setInterval(RepeatIntervalMs);
        Move(repeat_direction);
    });
    finish_timeout.setSingleShot(true);
    connect(&finish_timeout, &QTimer::timeout, this, &QuickMenu::RunPending);

    // The dialog is a separate window: follow the render window while open.
    parent->installEventFilter(this);
    parent->window()->installEventFilter(this);
}

bool QuickMenu::eventFilter(QObject* watched, QEvent* event) {
    if (isVisible() && (event->type() == QEvent::Resize || event->type() == QEvent::Move)) {
        UpdateLayout();
    }
    return QDialog::eventFilter(watched, event);
}

QuickMenu::~QuickMenu() {
    UnregisterControllers();
}

void QuickMenu::Open(const Info& new_info) {
    info = new_info;
    pending = {};
    finish_timeout.stop();
    repeat_timer.stop();
    RegisterControllers();
    UpdateLayout();
    ShowMain();
    show();
    raise();
    activateWindow();
    setFocus();
}

void QuickMenu::Cancel() {
    if (isVisible() && !pending) {
        Finish([this] { emit Dismissed(); });
    }
}

void QuickMenu::ForceClose() {
    pending = {};
    finish_timeout.stop();
    repeat_timer.stop();
    UnregisterControllers();
    hide();
}

bool QuickMenu::IsActive() const {
    return isVisible() || static_cast<bool>(pending);
}

void QuickMenu::ShowMain(int selected) {
    const QString save_text =
        info.slot_names.size() > 1 ? tr("Save data (%1)").arg(info.active_slot) : tr("Save data");
    const QString locked_note =
        info.exit_locked
            ? tr("\n\nThe game reports that it is busy, possibly saving. Quitting now could lose "
                 "or damage the save.")
            : QString{};

    std::vector<Entry> items;
    items.push_back({tr("Return to game"),
                     [this] { Finish([this] { emit ActionChosen(Action::ReturnToGame, {}); }); }});
    items.push_back({tr("Pause game"),
                     [this] { Finish([this] { emit ActionChosen(Action::PauseGame, {}); }); }});
    items.push_back({tr("Restart game"), [this, locked_note] {
                         ShowConfirm(
                             tr("Restart the game?"),
                             tr("Progress since your last save will be lost.") + locked_note,
                             tr("Restart"),
                             [this] { Finish([this] { emit ActionChosen(Action::Restart, {}); }); },
                             [this] { ShowMain(2); });
                     }});
    items.push_back({save_text, [this] { ShowSaveData(); }});
    items.push_back(
        {tr("Exit to game list"), [this, locked_note] {
             ShowConfirm(
                 tr("Exit the game?"),
                 tr("Progress since your last save will be lost.") + locked_note, tr("Exit game"),
                 [this] { Finish([this] { emit ActionChosen(Action::ExitGame, {}); }); },
                 [this] { ShowMain(4); });
         }});
    items.push_back(
        {tr("Close Lichii"), [this, locked_note] {
             ShowConfirm(
                 tr("Close Lichii?"),
                 tr("Progress since your last save will be lost.") + locked_note,
                 tr("Close Lichii"),
                 [this] { Finish([this] { emit ActionChosen(Action::CloseApp, {}); }); },
                 [this] { ShowMain(5); });
         }});

    SetPage(info.game_title.isEmpty() ? tr("Paused") : info.game_title, tr("Game paused"),
            std::move(items), selected, [this] { Finish([this] { emit Dismissed(); }); });
}

void QuickMenu::ShowSaveData(int selected, const QString& status) {
    const QString& active = info.active_slot;
    std::vector<Entry> items;
    for (int i = 0; i < info.slot_names.size(); ++i) {
        const QString slot = info.slot_names[i];
        if (slot == active) {
            items.push_back({tr("%1  (in use)").arg(slot), [] {}});
            continue;
        }
        items.push_back(
            {slot, [this, slot, i] {
                 ShowConfirm(
                     tr("Switch to %1?").arg(slot),
                     tr("The game restarts using the save in %1. Progress "
                        "since your last save in %2 will be lost.")
                         .arg(slot, info.active_slot),
                     tr("Switch and restart"),
                     [this, slot] {
                         Finish([this, slot] { emit ActionChosen(Action::SwitchSlot, slot); });
                     },
                     [this, i] { ShowSaveData(i); });
             }});
    }

    const int first = static_cast<int>(items.size());
    items.push_back(
        {tr("New empty slot"), [this, first] {
             ShowConfirm(
                 tr("Create a new empty slot?"),
                 tr("The game restarts with no save, as if played for the "
                    "first time. %1 is kept and you can switch back to it "
                    "at any time.")
                     .arg(info.active_slot),
                 tr("Create and restart"),
                 [this] { Finish([this] { emit ActionChosen(Action::NewEmptySlot, {}); }); },
                 [this, first] { ShowSaveData(first); });
         }});
    items.push_back(
        {tr("New slot from %1").arg(active), [this, first] {
             ShowConfirm(
                 tr("Copy %1 to a new slot?").arg(info.active_slot),
                 tr("The game restarts on a copy of the save in %1. "
                    "Progress since your last save will be lost.")
                     .arg(info.active_slot),
                 tr("Copy and restart"),
                 [this] { Finish([this] { emit ActionChosen(Action::CopySlot, {}); }); },
                 [this, first] { ShowSaveData(first + 1); });
         }});
    items.push_back({tr("Back up %1 now").arg(active), [this, first] {
                         const QString result = info.back_up ? info.back_up() : QString{};
                         ShowSaveData(first + 2, result);
                     }});
    items.push_back({tr("Restore a backup"), [this] { ShowBackups(); }});
    items.push_back({tr("Open save folder"), [this] {
                         Finish([this] { emit ActionChosen(Action::OpenSaveFolder, {}); });
                     }});
    items.push_back({tr("Open backups folder"), [this] {
                         Finish([this] { emit ActionChosen(Action::OpenBackupFolder, {}); });
                     }});
    items.push_back({tr("Back"), [this] { ShowMain(3); }});

    const QString subtitle =
        status.isEmpty()
            ? tr("Using %1. Switching slots or restoring a backup restarts the game.").arg(active)
            : status;
    SetPage(tr("Save data"), subtitle, std::move(items), selected, [this] { ShowMain(3); });
}

void QuickMenu::ShowBackups(int selected) {
    // Where "Restore a backup" sits on the save data page.
    const int return_index = static_cast<int>(info.slot_names.size()) + 3;
    const auto backups = info.list_backups ? info.list_backups() : std::vector<BackupEntry>{};

    std::vector<Entry> items;
    for (int i = 0; i < static_cast<int>(backups.size()); ++i) {
        const auto backup = backups[i];
        items.push_back(
            {backup.label, [this, backup, i] {
                 ShowConfirm(
                     tr("Restore this backup?"),
                     tr("%1\n\nThe game restarts and the save in %2 is replaced by this backup. "
                        "The current save is backed up first.")
                         .arg(backup.label, info.active_slot),
                     tr("Restore and restart"),
                     [this, path = backup.path] {
                         Finish([this, path] { emit ActionChosen(Action::RestoreBackup, path); });
                     },
                     [this, i] { ShowBackups(i); });
             }});
    }
    if (backups.empty()) {
        items.push_back({tr("No backups yet"), [] {}});
    }
    items.push_back({tr("Back"), [this, return_index] { ShowSaveData(return_index); }});

    SetPage(tr("Restore a backup"),
            tr("Backups are listed newest first. Restoring replaces the save in %1.")
                .arg(info.active_slot),
            std::move(items), selected, [this, return_index] { ShowSaveData(return_index); });
}

void QuickMenu::ShowConfirm(const QString& title, const QString& text, const QString& confirm_text,
                            std::function<void()> on_confirm, std::function<void()> on_cancel) {
    std::vector<Entry> items;
    items.push_back({tr("Cancel"), on_cancel});
    items.push_back({confirm_text, std::move(on_confirm)});
    SetPage(title, text, std::move(items), 0, std::move(on_cancel));
}

void QuickMenu::SetPage(const QString& title, const QString& subtitle,
                        std::vector<Entry> new_entries, int selected,
                        std::function<void()> on_back) {
    entries = std::move(new_entries);
    back_action = std::move(on_back);
    title_label->setText(title);
    subtitle_label->setText(subtitle);
    subtitle_label->setVisible(!subtitle.isEmpty());
    list->clear();
    for (const auto& entry : entries) {
        list->addItem(entry.text);
    }
    list->setCurrentRow(std::clamp(selected, 0, static_cast<int>(entries.size()) - 1));
    list->scrollToItem(list->currentItem());
}

void QuickMenu::Move(int delta) {
    const int count = list->count();
    if (count == 0) {
        return;
    }
    list->setCurrentRow((list->currentRow() + delta + count) % count);
}

void QuickMenu::Activate() {
    const int row = list->currentRow();
    if (pending || row < 0 || row >= static_cast<int>(entries.size())) {
        return;
    }
    // Copy: the handler may replace the entries.
    const auto handler = entries[row].on_select;
    if (handler) {
        handler();
    }
}

void QuickMenu::Back() {
    if (pending) {
        return;
    }
    const auto handler = back_action;
    if (handler) {
        handler();
    }
}

void QuickMenu::Finish(std::function<void()> action) {
    pending = std::move(action);
    repeat_timer.stop();
    hide();
    // Resuming while a button is still down would pass that press to the game.
    if (!last_input.any) {
        RunPending();
        return;
    }
    finish_timeout.start(FinishTimeoutMs);
}

void QuickMenu::RunPending() {
    finish_timeout.stop();
    UnregisterControllers();
    const auto action = std::move(pending);
    pending = {};
    if (action) {
        action();
    }
}

void QuickMenu::reject() {
    Back();
}

void QuickMenu::keyPressEvent(QKeyEvent* event) {
    switch (event->key()) {
    case Qt::Key_Up:
        Move(-1);
        break;
    case Qt::Key_Down:
    case Qt::Key_Tab:
        Move(1);
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        Activate();
        break;
    case Qt::Key_Escape:
    case Qt::Key_Backspace:
        Back();
        break;
    default:
        QDialog::keyPressEvent(event);
        return;
    }
    event->accept();
}

void QuickMenu::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.fillRect(rect(), QColor(0, 0, 0, 170));
}

void QuickMenu::UpdateLayout() {
    QWidget* const parent = parentWidget();
    const QRect area{parent->mapToGlobal(QPoint{0, 0}), parent->size()};
    setGeometry(area);

    const int height = area.height();
    const int width = area.width();
    const int item_px = std::clamp(height * 32 / 1000, 15, 44);
    const int title_px = item_px * 13 / 10;
    const int panel_width = std::clamp(width * 42 / 100, std::min(width - 32, 380), 900);
    const int panel_height = std::min(height - 32, std::max(height * 82 / 100, 320));
    panel->setGeometry((width - panel_width) / 2, (height - panel_height) / 2, panel_width,
                       panel_height);

    const int pad = item_px;
    panel->layout()->setContentsMargins(pad, pad, pad, pad * 2 / 3);
    panel->layout()->setSpacing(item_px / 2);

    panel->setStyleSheet(QStringLiteral(R"(
        QWidget#quick_menu_panel {
            background-color: rgba(28, 26, 34, 245);
            border: 1px solid rgba(255, 255, 255, 40);
            border-radius: %1px;
        }
        QLabel#quick_menu_title { color: #ffffff; font-size: %2px; font-weight: 600; }
        QLabel#quick_menu_subtitle { color: #c9c4d3; font-size: %3px; }
        QLabel#quick_menu_hint { color: #9a94a6; font-size: %4px; }
        QListWidget#quick_menu_list {
            background: transparent;
            border: none;
            outline: none;
            color: #ece9f1;
            font-size: %5px;
        }
        QListWidget#quick_menu_list::item {
            padding: %6px %7px;
            margin: 2px 0px;
            border-radius: %8px;
        }
        QListWidget#quick_menu_list::item:selected {
            background-color: #f45a85;
            color: #ffffff;
        }
        QListWidget#quick_menu_list::item:hover:!selected {
            background-color: rgba(255, 255, 255, 20);
        }
    )")
                             .arg(item_px * 2 / 3)
                             .arg(title_px)
                             .arg(item_px * 8 / 10)
                             .arg(item_px * 7 / 10)
                             .arg(item_px)
                             .arg(item_px / 2)
                             .arg(item_px * 3 / 4)
                             .arg(item_px / 3));
}

void QuickMenu::RegisterControllers() {
    if (player1_callback >= 0) {
        return;
    }
    const Core::HID::ControllerUpdateCallback callback{
        .on_change = [this](Core::HID::ControllerTriggerType type) { OnControllerUpdate(type); },
        .is_npad_service = false,
    };
    player1_callback = player1->SetCallback(callback);
    handheld_callback = handheld->SetCallback(callback);
    // The buttons that opened the menu may still be held; only fresh presses count.
    last_input = ReadInput();
}

void QuickMenu::UnregisterControllers() {
    if (player1_callback < 0) {
        return;
    }
    player1->DeleteCallback(player1_callback);
    handheld->DeleteCallback(handheld_callback);
    player1_callback = -1;
    handheld_callback = -1;
}

QuickMenu::InputState QuickMenu::ReadInput() const {
    const auto p1_buttons = player1->GetButtonsValues();
    const auto hh_buttons = handheld->GetButtonsValues();
    const auto pressed = [&](std::size_t index) {
        return p1_buttons[index].value || hh_buttons[index].value;
    };
    const auto p1_left = player1->GetSticksValues()[Settings::NativeAnalog::LStick];
    const auto hh_left = handheld->GetSticksValues()[Settings::NativeAnalog::LStick];

    InputState state{
        .up = pressed(Settings::NativeButton::DUp) || p1_left.up || hh_left.up,
        .down = pressed(Settings::NativeButton::DDown) || p1_left.down || hh_left.down,
        .a = pressed(Settings::NativeButton::A),
        .b = pressed(Settings::NativeButton::B),
        .any = false,
    };
    for (std::size_t i = 0; i < p1_buttons.size(); ++i) {
        state.any = state.any || pressed(i);
    }
    return state;
}

// Runs on the input thread.
void QuickMenu::OnControllerUpdate(Core::HID::ControllerTriggerType type) {
    if (type != Core::HID::ControllerTriggerType::Button &&
        type != Core::HID::ControllerTriggerType::Stick) {
        return;
    }
    QMetaObject::invokeMethod(
        this, [this, state = ReadInput()] { HandleInput(state); }, Qt::QueuedConnection);
}

void QuickMenu::HandleInput(const InputState& state) {
    const InputState previous = last_input;
    last_input = state;

    if (pending) {
        if (!state.any) {
            RunPending();
        }
        return;
    }
    if (!isVisible()) {
        return;
    }

    if (state.up != previous.up || state.down != previous.down) {
        repeat_timer.stop();
        repeat_direction = state.up ? -1 : (state.down ? 1 : 0);
        if (repeat_direction != 0) {
            Move(repeat_direction);
            repeat_timer.start(RepeatDelayMs);
        }
    }
    if (state.a && !previous.a) {
        Activate();
    } else if (state.b && !previous.b) {
        Back();
    }
}
