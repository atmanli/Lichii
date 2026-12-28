// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <QCursor>
#include <QInputMethod>
#include <QKeyEvent>
#include <QLocale>
#include <QSignalBlocker>
#include <QStyle>

#include "common/logging.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "core/core.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/frontend/input_interpreter.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_types.h"
#include "ui_qt_software_keyboard.h"
#include "lichii/applets/keyboard_layouts.h"
#include "lichii/applets/qt_software_keyboard.h"
#include "lichii/main_window.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/util/controller_navigation.h"
#include "lichii/util/overlay_dialog.h"
#include "lichii/spotlight/theme.h"

namespace {

using namespace Service::AM::Frontend;

} // Anonymous namespace

QtSoftwareKeyboardDialog::QtSoftwareKeyboardDialog(
    QWidget* parent, Core::System& system_, bool is_inline_,
    Core::Frontend::KeyboardInitializeParameters initialize_parameters_)
    : QDialog(parent), ui{std::make_unique<Ui::QtSoftwareKeyboardDialog>()}, system{system_},
      is_inline{is_inline_},
      inline_ime{is_inline_ &&
                 Settings::values.swkbd_applet_mode.GetValue() == Settings::AppletMode::SystemIme},
      initialize_parameters{std::move(initialize_parameters_)} {
    ui->setupUi(this);

    if (Spotlight::IsBigPictureActive()) {
        setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint);
        layout()->setSizeConstraint(QLayout::SetNoConstraint);
    } else {
        setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint | Qt::WindowTitleHint |
                       Qt::WindowSystemMenuHint | Qt::CustomizeWindowHint);
    }
    setWindowModality(Qt::WindowModal);
    setAttribute(Qt::WA_DeleteOnClose);
    setAttribute(Qt::WA_TranslucentBackground);

    keyboard_buttons = {{
        {{
            {
                ui->button_1,
                ui->button_2,
                ui->button_3,
                ui->button_4,
                ui->button_5,
                ui->button_6,
                ui->button_7,
                ui->button_8,
                ui->button_9,
                ui->button_0,
                ui->button_minus,
                ui->button_backspace,
            },
            {
                ui->button_q,
                ui->button_w,
                ui->button_e,
                ui->button_r,
                ui->button_t,
                ui->button_y,
                ui->button_u,
                ui->button_i,
                ui->button_o,
                ui->button_p,
                ui->button_slash,
                ui->button_return,
            },
            {
                ui->button_a,
                ui->button_s,
                ui->button_d,
                ui->button_f,
                ui->button_g,
                ui->button_h,
                ui->button_j,
                ui->button_k,
                ui->button_l,
                ui->button_colon,
                ui->button_apostrophe,
                ui->button_return,
            },
            {
                ui->button_z,
                ui->button_x,
                ui->button_c,
                ui->button_v,
                ui->button_b,
                ui->button_n,
                ui->button_m,
                ui->button_comma,
                ui->button_dot,
                ui->button_question,
                ui->button_exclamation,
                ui->button_ok,
            },
            {
                ui->button_shift,
                ui->button_shift,
                ui->button_language,
                ui->button_language,
                ui->button_space,
                ui->button_space,
                ui->button_space,
                ui->button_space,
                ui->button_space,
                ui->button_space,
                ui->button_space,
                ui->button_ok,
            },
        }},
        {{
            {
                ui->button_hash,
                ui->button_left_bracket,
                ui->button_right_bracket,
                ui->button_dollar,
                ui->button_percent,
                ui->button_circumflex,
                ui->button_ampersand,
                ui->button_asterisk,
                ui->button_left_parenthesis,
                ui->button_right_parenthesis,
                ui->button_underscore,
                ui->button_backspace_shift,
            },
            {
                ui->button_q_shift,
                ui->button_w_shift,
                ui->button_e_shift,
                ui->button_r_shift,
                ui->button_t_shift,
                ui->button_y_shift,
                ui->button_u_shift,
                ui->button_i_shift,
                ui->button_o_shift,
                ui->button_p_shift,
                ui->button_at,
                ui->button_return_shift,
            },
            {
                ui->button_a_shift,
                ui->button_s_shift,
                ui->button_d_shift,
                ui->button_f_shift,
                ui->button_g_shift,
                ui->button_h_shift,
                ui->button_j_shift,
                ui->button_k_shift,
                ui->button_l_shift,
                ui->button_semicolon,
                ui->button_quotation,
                ui->button_return_shift,
            },
            {
                ui->button_z_shift,
                ui->button_x_shift,
                ui->button_c_shift,
                ui->button_v_shift,
                ui->button_b_shift,
                ui->button_n_shift,
                ui->button_m_shift,
                ui->button_less_than,
                ui->button_greater_than,
                ui->button_plus,
                ui->button_equal,
                ui->button_ok_shift,
            },
            {
                ui->button_shift_shift,
                ui->button_shift_shift,
                ui->button_language_shift,
                ui->button_language_shift,
                ui->button_space_shift,
                ui->button_space_shift,
                ui->button_space_shift,
                ui->button_space_shift,
                ui->button_space_shift,
                ui->button_space_shift,
                ui->button_space_shift,
                ui->button_ok_shift,
            },
        }},
    }};

    numberpad_buttons = {{
        {
            ui->button_1_num,
            ui->button_2_num,
            ui->button_3_num,
            ui->button_backspace_num,
        },
        {
            ui->button_4_num,
            ui->button_5_num,
            ui->button_6_num,
            ui->button_ok_num,
        },
        {
            ui->button_7_num,
            ui->button_8_num,
            ui->button_9_num,
            ui->button_ok_num,
        },
        {
            ui->button_left_optional_num,
            ui->button_0_num,
            ui->button_right_optional_num,
            ui->button_ok_num,
        },
    }};

    all_buttons = {
        ui->button_1,
        ui->button_2,
        ui->button_3,
        ui->button_4,
        ui->button_5,
        ui->button_6,
        ui->button_7,
        ui->button_8,
        ui->button_9,
        ui->button_0,
        ui->button_minus,
        ui->button_backspace,
        ui->button_q,
        ui->button_w,
        ui->button_e,
        ui->button_r,
        ui->button_t,
        ui->button_y,
        ui->button_u,
        ui->button_i,
        ui->button_o,
        ui->button_p,
        ui->button_slash,
        ui->button_return,
        ui->button_a,
        ui->button_s,
        ui->button_d,
        ui->button_f,
        ui->button_g,
        ui->button_h,
        ui->button_j,
        ui->button_k,
        ui->button_l,
        ui->button_colon,
        ui->button_apostrophe,
        ui->button_z,
        ui->button_x,
        ui->button_c,
        ui->button_v,
        ui->button_b,
        ui->button_n,
        ui->button_m,
        ui->button_comma,
        ui->button_dot,
        ui->button_question,
        ui->button_exclamation,
        ui->button_ok,
        ui->button_shift,
        ui->button_language,
        ui->button_space,
        ui->button_hash,
        ui->button_left_bracket,
        ui->button_right_bracket,
        ui->button_dollar,
        ui->button_percent,
        ui->button_circumflex,
        ui->button_ampersand,
        ui->button_asterisk,
        ui->button_left_parenthesis,
        ui->button_right_parenthesis,
        ui->button_underscore,
        ui->button_backspace_shift,
        ui->button_q_shift,
        ui->button_w_shift,
        ui->button_e_shift,
        ui->button_r_shift,
        ui->button_t_shift,
        ui->button_y_shift,
        ui->button_u_shift,
        ui->button_i_shift,
        ui->button_o_shift,
        ui->button_p_shift,
        ui->button_at,
        ui->button_return_shift,
        ui->button_a_shift,
        ui->button_s_shift,
        ui->button_d_shift,
        ui->button_f_shift,
        ui->button_g_shift,
        ui->button_h_shift,
        ui->button_j_shift,
        ui->button_k_shift,
        ui->button_l_shift,
        ui->button_semicolon,
        ui->button_quotation,
        ui->button_z_shift,
        ui->button_x_shift,
        ui->button_c_shift,
        ui->button_v_shift,
        ui->button_b_shift,
        ui->button_n_shift,
        ui->button_m_shift,
        ui->button_less_than,
        ui->button_greater_than,
        ui->button_plus,
        ui->button_equal,
        ui->button_ok_shift,
        ui->button_shift_shift,
        ui->button_language_shift,
        ui->button_space_shift,
        ui->button_1_num,
        ui->button_2_num,
        ui->button_3_num,
        ui->button_backspace_num,
        ui->button_4_num,
        ui->button_5_num,
        ui->button_6_num,
        ui->button_ok_num,
        ui->button_7_num,
        ui->button_8_num,
        ui->button_9_num,
        ui->button_left_optional_num,
        ui->button_0_num,
        ui->button_right_optional_num,
    };

    SetupMouseHover();
    if (Spotlight::IsBigPictureActive()) {
        connect(&Spotlight::ControllerHints::Instance(), &Spotlight::ControllerHints::Changed,
                this, &QtSoftwareKeyboardDialog::SetControllerImage);
        connect(ui->bottomOSK, &QStackedWidget::currentChanged, this, [this] {
            if (isVisible()) {
                HighlightCurrentButton();
            }
        });
    }

    ui->iconOSK->setPixmap(Spotlight::IconPixmap(QStringLiteral("keyboard"), 20,
                                                 Spotlight::Color::Purple(), devicePixelRatioF()));
    for (auto* button : {ui->button_cancel, ui->button_cancel_shift, ui->button_cancel_num}) {
        connect(button, &QPushButton::clicked, this, &QtSoftwareKeyboardDialog::reject);
    }
    if (is_inline) {
        ui->verticalLayout->setAlignment(ui->mainOSK, Qt::AlignHCenter | Qt::AlignBottom);
        setStyleSheet(styleSheet() +
                      QStringLiteral("QDialog#SoftwareKeyboard { background: transparent; }"));
    }

    if (!initialize_parameters.ok_text.empty()) {
        ui->button_ok->setText(QString::fromStdU16String(initialize_parameters.ok_text));
    }

    ui->label_header->setText(QString::fromStdU16String(initialize_parameters.header_text));
    ui->label_sub->setText(QString::fromStdU16String(initialize_parameters.sub_text));
    ui->headerOSK->setHidden(initialize_parameters.header_text.empty());
    ui->subOSK->setHidden(initialize_parameters.sub_text.empty());
    ui->headerBlock->setHidden(ui->headerOSK->isHidden() && ui->subOSK->isHidden());

    ui->button_left_optional_num->setText(QChar{initialize_parameters.left_optional_symbol_key});
    ui->button_right_optional_num->setText(QChar{initialize_parameters.right_optional_symbol_key});

    current_text = initialize_parameters.initial_text;
    cursor_position = initialize_parameters.initial_cursor_position;

    if (picked_language_index == KeyboardLayouts::LATIN) {
        picked_language_index =
            KeyboardLayouts::LayoutForLocale(QLocale::system().name().toStdString());
    }

    SetTextDrawType();
    if (inline_ime) {
        SetupInlineTextField();
    }

    for (auto* button : all_buttons) {
        connect(button, &QPushButton::clicked, this, [this, button](bool) {
            if (is_inline) {
                InlineKeyboardButtonClicked(button);
            } else {
                NormalKeyboardButtonClicked(button);
            }
        });
    }

    // TODO (Morph): Remove this when InputInterpreter no longer relies on the HID backend
    if (system.IsPoweredOn()) {
        input_interpreter = std::make_unique<InputInterpreter>(system);
    }

    input_timer.setInterval(50);
    connect(&input_timer, &QTimer::timeout, this, &QtSoftwareKeyboardDialog::PollInput);
}

QtSoftwareKeyboardDialog::~QtSoftwareKeyboardDialog() {
    StopInputPolling();
}

void QtSoftwareKeyboardDialog::ShowNormalKeyboard(QPoint pos, QSize size) {
    if (isVisible()) {
        return;
    }

    for (int i = 0; i < ui->topOSK->count(); ++i) {
        ui->topOSK->widget(i)->setSizePolicy(QSizePolicy::Preferred, i == ui->topOSK->currentIndex()
                                                                         ? QSizePolicy::Preferred
                                                                         : QSizePolicy::Ignored);
    }

    MoveAndResizeWindow(pos, size);

    SetKeyboardType();
    SetPasswordMode();
    SetControllerImage();
    DisableKeyboardButtons();
    SetBackspaceOkEnabled();

    open();
}

void QtSoftwareKeyboardDialog::ShowTextCheckDialog(
    Service::AM::Frontend::SwkbdTextCheckResult text_check_result,
    std::u16string text_check_message) {
    switch (text_check_result) {
    case SwkbdTextCheckResult::Success:
    case SwkbdTextCheckResult::Silent:
    default:
        break;
    case SwkbdTextCheckResult::Failure: {
        StopInputPolling();

        OverlayDialog dialog(this, system, QString{}, QString::fromStdU16String(text_check_message),
                             QString{}, tr("OK"), Qt::AlignCenter);
        dialog.exec();

        StartInputPolling();
        break;
    }
    case SwkbdTextCheckResult::Confirm: {
        StopInputPolling();

        OverlayDialog dialog(this, system, QString{}, QString::fromStdU16String(text_check_message),
                             tr("Cancel"), tr("OK"), Qt::AlignCenter);
        if (dialog.exec() != QDialog::Accepted) {
            StartInputPolling();
            break;
        }

        const auto text = ui->topOSK->currentIndex() == 1 ? ui->text_edit_osk->toPlainText()
                                                          : ui->line_edit_osk->text();
        auto text_str = Common::U16StringFromBuffer(text.utf16(), text.size());

        emit SubmitNormalText(SwkbdResult::Ok, std::move(text_str), true);
        break;
    }
    }
}

void QtSoftwareKeyboardDialog::ShowInlineKeyboard(
    Core::Frontend::InlineAppearParameters appear_parameters, QPoint pos, QSize size) {
    MoveAndResizeWindow(pos, size);

    ui->titleOSK->hide();
    ui->headerBlock->hide();
    ui->headerOSK->hide();
    ui->subOSK->hide();
    if (!inline_ime) {
        ui->topOSK->setStyleSheet(QStringLiteral("background: rgba(0, 0, 0, 0);"));
        ui->topOSK->hide();
        ui->inputOSK->hide();
        ui->charactersOSK->hide();
    }
    ui->inputBoxOSK->hide();
    ui->charactersBoxOSK->hide();

    initialize_parameters.max_text_length = appear_parameters.max_text_length;
    initialize_parameters.min_text_length = appear_parameters.min_text_length;
    initialize_parameters.type = appear_parameters.type;
    initialize_parameters.key_disable_flags = appear_parameters.key_disable_flags;
    initialize_parameters.enable_backspace_button = appear_parameters.enable_backspace_button;
    initialize_parameters.enable_return_button = appear_parameters.enable_return_button;
    initialize_parameters.disable_cancel_button = appear_parameters.disable_cancel_button;

    SetKeyboardType();
    SetControllerImage();
    DisableKeyboardButtons();
    SetBackspaceOkEnabled();

    open();

    if (inline_ime) {
        ui->line_edit_osk->setFocus();
        ui->line_edit_osk->setMaxLength(static_cast<int>(initialize_parameters.max_text_length));
        // The dialog selects the whole text when it opens, and typing would replace it.
        ui->line_edit_osk->deselect();
        composing_text.clear();
        ignored_text.reset();
        ShowInlineText();
        SetBackspaceOkEnabled();
        ui->line_edit_osk->blockSignals(false);
    }
}

void QtSoftwareKeyboardDialog::HideInlineKeyboard() {
    StopInputPolling();
    // Losing the focus can commit a composition, which the game no longer expects.
    ui->line_edit_osk->blockSignals(true);
    if (ignored_text) {
        current_text = ignored_text->input_text;
        cursor_position = ignored_text->cursor_position;
        ignored_text.reset();
    }
    QDialog::hide();
}

void QtSoftwareKeyboardDialog::InlineTextChanged(
    Core::Frontend::InlineTextParameters text_parameters) {
    if (inline_ime) {
        SendInlineTextField();
    }

    // Some games answer every change with the text they got. The answer can be a key behind, and
    // setting it would end the composition.
    if (isVisible() && !composing_text.empty()) {
        ignored_text = std::move(text_parameters);
        return;
    }

    current_text = text_parameters.input_text;
    cursor_position = text_parameters.cursor_position;

    // A hidden keyboard still has the last length limit. ShowInlineKeyboard shows the text then.
    if (inline_ime && isVisible()) {
        ShowInlineText();
    }

    SetBackspaceOkEnabled();
}

void QtSoftwareKeyboardDialog::ExitKeyboard() {
    StopInputPolling();
    ui->line_edit_osk->blockSignals(true);
    QDialog::done(QDialog::Accepted);
}

void QtSoftwareKeyboardDialog::open() {
    QDialog::open();

    row = 0;
    column = 0;
    HighlightCurrentButton();
    StartInputPolling();
}

void QtSoftwareKeyboardDialog::HighlightCurrentButton() {
    auto* current = bottom_osk_index == BottomOSKIndex::NumberPad
                        ? numberpad_buttons[row][column]
                        : keyboard_buttons[static_cast<std::size_t>(bottom_osk_index)][row][column];
    if (!Spotlight::IsBigPictureActive()) {
        auto position = current->mapToGlobal(current->rect().center());
        if (position == QCursor::pos()) {
            // Another page's button was here. This one is only hovered once the cursor moves.
            position.rx() += 1;
        }
        QCursor::setPos(position);
        return;
    }
    if (highlighted_button) {
        highlighted_button->setStyleSheet({});
    }
    highlighted_button = current;
    current->setStyleSheet(QStringLiteral("QPushButton { border: 2px solid #ffffff; }"));
}

void QtSoftwareKeyboardDialog::HandleControllerAction(ControllerNavAction action) {
    using Button = Core::HID::NpadButton;
    switch (action) {
    case ControllerNavAction::Up:
        TranslateButtonPress(Button::Up);
        break;
    case ControllerNavAction::Down:
        TranslateButtonPress(Button::Down);
        break;
    case ControllerNavAction::Left:
        TranslateButtonPress(Button::Left);
        break;
    case ControllerNavAction::Right:
        TranslateButtonPress(Button::Right);
        break;
    case ControllerNavAction::Confirm:
        TranslateButtonPress(Button::A);
        break;
    case ControllerNavAction::Back:
        TranslateButtonPress(Button::B);
        break;
    case ControllerNavAction::ContextMenu:
    case ControllerNavAction::Guide:
        TranslateButtonPress(Button::X);
        break;
    case ControllerNavAction::Search:
        TranslateButtonPress(Button::Y);
        break;
    case ControllerNavAction::PagePrev:
        TranslateButtonPress(Button::L);
        break;
    case ControllerNavAction::PageNext:
        TranslateButtonPress(Button::R);
        break;
    case ControllerNavAction::Settings:
        TranslateButtonPress(Button::Plus);
        break;
    case ControllerNavAction::ExitBigPicture:
        break;
    }
}

void QtSoftwareKeyboardDialog::reject() {
    // Pressing the ESC key in a dialog calls QDialog::reject().
    // We will override this behavior to the "Cancel" action on the software keyboard.
    TranslateButtonPress(Core::HID::NpadButton::X);
}

void QtSoftwareKeyboardDialog::keyPressEvent(QKeyEvent* event) {
    if (!is_inline) {
        QDialog::keyPressEvent(event);
        return;
    }

    const auto entered_key = event->key();

    switch (entered_key) {
    case Qt::Key_Escape:
        QDialog::keyPressEvent(event);
        return;
    case Qt::Key_Backspace:
        switch (bottom_osk_index) {
        case BottomOSKIndex::LowerCase:
            ui->button_backspace->click();
            break;
        case BottomOSKIndex::UpperCase:
            ui->button_backspace_shift->click();
            break;
        case BottomOSKIndex::NumberPad:
            ui->button_backspace_num->click();
            break;
        default:
            break;
        }
        return;
    case Qt::Key_Return:
    case Qt::Key_Enter:
        switch (bottom_osk_index) {
        case BottomOSKIndex::LowerCase:
            ui->button_ok->click();
            break;
        case BottomOSKIndex::UpperCase:
            ui->button_ok_shift->click();
            break;
        case BottomOSKIndex::NumberPad:
            ui->button_ok_num->click();
            break;
        default:
            break;
        }
        return;
    case Qt::Key_Left:
        MoveTextCursorDirection(Direction::Left);
        return;
    case Qt::Key_Right:
        MoveTextCursorDirection(Direction::Right);
        return;
    default:
        break;
    }

    // The text field already took everything that is text.
    if (inline_ime) {
        return;
    }

    const auto entered_text = event->text();

    if (entered_text.isEmpty()) {
        return;
    }

    InlineTextInsertString(Common::U16StringFromBuffer(entered_text.utf16(), entered_text.size()));
}

bool QtSoftwareKeyboardDialog::eventFilter(QObject* watched, QEvent* event) {
    if (watched == ui->line_edit_osk && event->type() == QEvent::InputMethod) {
        composing_text = static_cast<QInputMethodEvent*>(event)->preeditString().toStdU16String();
        // The text field has no signal for a change of only what is composing.
        watched->event(event);
        if (composing_text.empty()) {
            // Windows ends a composition right before it commits the text. Wait for that, or the
            // character would disappear from the game for a moment.
            QTimer::singleShot(0, this, &QtSoftwareKeyboardDialog::SendInlineTextField);
        } else {
            SendInlineTextField();
        }
        return true;
    }
    if (watched == ui->line_edit_osk && event->type() == QEvent::KeyPress &&
        !initialize_parameters.enable_backspace_button) {
        const auto key = static_cast<QKeyEvent*>(event)->key();
        if (key == Qt::Key_Backspace || key == Qt::Key_Delete) {
            return true;
        }
    }
    return QDialog::eventFilter(watched, event);
}

void QtSoftwareKeyboardDialog::MoveAndResizeWindow(QPoint pos, QSize size) {
    if (Spotlight::IsBigPictureActive() && !is_inline && parentWidget()) {
        pos = parentWidget()->mapToGlobal(QPoint{});
        size = parentWidget()->size();
    }
    QDialog::move(pos);
    RescaleKeyboardElements(size.width(), size.height());
    QDialog::resize(size);
}

void QtSoftwareKeyboardDialog::RescaleKeyboardElements(float width, float height) {
    const float card_height = inline_ime                        ? 430.0f
                              : is_inline                       ? 340.0f
                              : ui->topOSK->currentIndex() == 1 ? 600.0f
                                                                : 560.0f;
    const float scale =
        std::clamp(std::min((width - 32.0f) / 664.0f, (height - 32.0f) / card_height),
                   Spotlight::IsBigPictureActive() ? 0.45f : 0.7f, 1.0f);
    const auto px = [scale](float value) {
        return std::max(1, static_cast<int>(std::lround(value * scale)));
    };

    ui->verticalLayout_2->setContentsMargins(px(24), px(24), px(24), px(24));
    ui->verticalLayout_2->setSpacing(px(14));
    ui->iconOSK->setFixedSize(px(38), px(38));
    ui->label_title->setFont(Spotlight::DisplayFont(px(20)));
    ui->label_header->setFont(Spotlight::Font(px(14), 600));
    ui->label_sub->setFont(Spotlight::Font(px(12)));
    ui->line_edit_osk->setFont(Spotlight::Font(px(14)));
    ui->line_edit_osk->setFixedHeight(px(40));
    ui->text_edit_osk->setFont(Spotlight::Font(px(13)));
    ui->text_edit_osk->setFixedHeight(px(80));
    ui->label_characters->setFont(Spotlight::Font(px(11)));
    ui->label_characters_box->setFont(Spotlight::Font(px(11)));

    for (auto* layout :
         {ui->normalPageVerticalLayout, ui->shiftPageVerticalLayout, ui->numPageVerticalLayout}) {
        layout->setSpacing(px(16));
    }
    for (auto* icon : {ui->icon_controller, ui->icon_controller_shift, ui->icon_controller_num}) {
        icon->setFixedSize(px(22), px(18));
    }
    for (auto* label :
         {ui->label_shift, ui->label_shift_shift, ui->label_cancel, ui->label_cancel_shift,
          ui->label_cancel_num, ui->label_enter, ui->label_enter_shift, ui->label_enter_num}) {
        label->setFont(Spotlight::Font(px(12)));
    }
    for (auto* keycap :
         {ui->key_stick, ui->key_stick_shift, ui->key_cancel, ui->key_cancel_shift,
          ui->key_cancel_num, ui->key_enter, ui->key_enter_shift, ui->key_enter_num}) {
        keycap->setFont(Spotlight::Font(px(10), 700));
        keycap->setMinimumWidth(px(22));
        keycap->setFixedHeight(px(20));
    }
    for (auto* button : {ui->button_cancel, ui->button_cancel_shift, ui->button_cancel_num}) {
        button->setFont(Spotlight::Font(px(13), 600));
        button->setFixedHeight(px(34));
    }

    const int key = px(42);
    const int gap = px(7);
    const int wide = px(76);
    for (auto* grid : {ui->kbOSKnormal, ui->kbOSKshift, ui->kbOSKnum}) {
        const int wide_column = grid == ui->kbOSKnum ? 5 : 12;
        grid->setSpacing(gap);
        for (int i = 0; i < grid->count(); ++i) {
            int item_row, item_column, row_span, column_span;
            grid->getItemPosition(i, &item_row, &item_column, &row_span, &column_span);
            int button_width = gap * (column_span - 1);
            for (int c = item_column; c < item_column + column_span; ++c) {
                button_width += c == wide_column ? wide : key;
            }
            if (auto* widget = grid->itemAt(i)->widget()) {
                widget->setFixedSize(button_width, key);
            }
        }
    }

    for (auto* button : all_buttons) {
        const bool is_label = button->text().size() > 1 || button->text().isEmpty();
        button->setFont(Spotlight::Font(px(is_label ? 12 : 14), 600));
    }
    for (auto* button :
         {ui->button_backspace, ui->button_backspace_shift, ui->button_backspace_num}) {
        button->setIcon(Spotlight::Icon(QStringLiteral("backspace"),
                                        Spotlight::Color::TextSecondary(), px(18)));
        button->setIconSize(QSize(px(18), px(18)));
    }
}

void QtSoftwareKeyboardDialog::SetKeyboardType() {
    switch (initialize_parameters.type) {
    case SwkbdType::Normal:
    case SwkbdType::Qwerty:
    case SwkbdType::Unknown3:
    case SwkbdType::Latin:
    case SwkbdType::SimplifiedChinese:
    case SwkbdType::TraditionalChinese:
    case SwkbdType::Korean:
    default: {
        bottom_osk_index = BottomOSKIndex::LowerCase;
        ui->bottomOSK->setCurrentIndex(static_cast<int>(bottom_osk_index));
        break;
    }
    case SwkbdType::NumberPad: {
        bottom_osk_index = BottomOSKIndex::NumberPad;
        ui->bottomOSK->setCurrentIndex(static_cast<int>(bottom_osk_index));
        break;
    }
    }

    const bool number_pad = bottom_osk_index == BottomOSKIndex::NumberPad;
    for (int i = 0; i < ui->bottomOSK->count(); ++i) {
        const bool number_pad_page = i == static_cast<int>(BottomOSKIndex::NumberPad);
        ui->bottomOSK->widget(i)->setSizePolicy(
            QSizePolicy::Preferred,
            number_pad_page == number_pad ? QSizePolicy::Preferred : QSizePolicy::Ignored);
    }

    SetLayout(initialize_parameters.type == SwkbdType::Qwerty   ? KeyboardLayouts::LATIN
              : initialize_parameters.type == SwkbdType::Korean ? KeyboardLayouts::KOREAN
                                                                : picked_layout_index);
}

void QtSoftwareKeyboardDialog::SetPasswordMode() {
    switch (initialize_parameters.password_mode) {
    case SwkbdPasswordMode::Disabled:
    default:
        ui->line_edit_osk->setEchoMode(QLineEdit::Normal);
        break;
    case SwkbdPasswordMode::Enabled:
        ui->line_edit_osk->setEchoMode(QLineEdit::Password);
        break;
    }
}

void QtSoftwareKeyboardDialog::SetTextDrawType() {
    switch (initialize_parameters.text_draw_type) {
    case SwkbdTextDrawType::Line:
    case SwkbdTextDrawType::DownloadCode: {
        ui->topOSK->setCurrentIndex(0);

        if (is_inline) {
            return;
        }

        connect(ui->line_edit_osk, &QLineEdit::textChanged, [this](const QString& changed_string) {
            EndBuildingIfChanged();

            const auto is_valid = ValidateInputText(changed_string);

            const auto text_length = static_cast<u32>(changed_string.length());

            ui->label_characters->setText(QStringLiteral("%1/%2")
                                              .arg(text_length)
                                              .arg(initialize_parameters.max_text_length));

            ui->button_ok->setEnabled(is_valid);
            ui->button_ok_shift->setEnabled(is_valid);
            ui->button_ok_num->setEnabled(is_valid);

            ui->line_edit_osk->setFocus();
        });

        connect(ui->line_edit_osk, &QLineEdit::cursorPositionChanged,
                [this](int old_cursor_position, int new_cursor_position) {
                    EndBuildingIfChanged();

                    ui->button_backspace->setEnabled(
                        initialize_parameters.enable_backspace_button && new_cursor_position > 0);
                    ui->button_backspace_shift->setEnabled(
                        initialize_parameters.enable_backspace_button && new_cursor_position > 0);
                    ui->button_backspace_num->setEnabled(
                        initialize_parameters.enable_backspace_button && new_cursor_position > 0);

                    ui->line_edit_osk->setFocus();
                });

        connect(
            ui->line_edit_osk, &QLineEdit::returnPressed, this,
            [this] { TranslateButtonPress(Core::HID::NpadButton::Plus); }, Qt::QueuedConnection);

        ui->line_edit_osk->setPlaceholderText(
            QString::fromStdU16String(initialize_parameters.guide_text));
        ui->line_edit_osk->setText(QString::fromStdU16String(initialize_parameters.initial_text));
        ui->line_edit_osk->setMaxLength(initialize_parameters.max_text_length);
        ui->line_edit_osk->setCursorPosition(initialize_parameters.initial_cursor_position);

        ui->label_characters->setText(QStringLiteral("%1/%2")
                                          .arg(initialize_parameters.initial_text.size())
                                          .arg(initialize_parameters.max_text_length));
        break;
    }
    case SwkbdTextDrawType::Box:
    default: {
        ui->topOSK->setCurrentIndex(1);

        if (is_inline) {
            return;
        }

        connect(ui->text_edit_osk, &QTextEdit::textChanged, [this] {
            EndBuildingIfChanged();

            if (static_cast<u32>(ui->text_edit_osk->toPlainText().length()) >
                initialize_parameters.max_text_length) {
                auto text_cursor = ui->text_edit_osk->textCursor();
                ui->text_edit_osk->setTextCursor(text_cursor);
                text_cursor.deletePreviousChar();
            }

            const auto is_valid = ValidateInputText(ui->text_edit_osk->toPlainText());

            const auto text_length = static_cast<u32>(ui->text_edit_osk->toPlainText().length());

            ui->label_characters_box->setText(QStringLiteral("%1/%2")
                                                  .arg(text_length)
                                                  .arg(initialize_parameters.max_text_length));

            ui->button_ok->setEnabled(is_valid);
            ui->button_ok_shift->setEnabled(is_valid);
            ui->button_ok_num->setEnabled(is_valid);

            ui->text_edit_osk->setFocus();
        });

        connect(ui->text_edit_osk, &QTextEdit::cursorPositionChanged, [this] {
            const auto new_cursor_position = ui->text_edit_osk->textCursor().position();

            EndBuildingIfChanged();

            ui->button_backspace->setEnabled(initialize_parameters.enable_backspace_button &&
                                             new_cursor_position > 0);
            ui->button_backspace_shift->setEnabled(initialize_parameters.enable_backspace_button &&
                                                   new_cursor_position > 0);
            ui->button_backspace_num->setEnabled(initialize_parameters.enable_backspace_button &&
                                                 new_cursor_position > 0);

            ui->text_edit_osk->setFocus();
        });

        ui->text_edit_osk->setPlaceholderText(
            QString::fromStdU16String(initialize_parameters.guide_text));
        ui->text_edit_osk->setText(QString::fromStdU16String(initialize_parameters.initial_text));
        ui->text_edit_osk->moveCursor(initialize_parameters.initial_cursor_position == 0
                                          ? QTextCursor::Start
                                          : QTextCursor::End);

        ui->label_characters_box->setText(QStringLiteral("%1/%2")
                                              .arg(initialize_parameters.initial_text.size())
                                              .arg(initialize_parameters.max_text_length));
        break;
    }
    }
}

void QtSoftwareKeyboardDialog::SetControllerImage() {
    if (Spotlight::IsBigPictureActive()) {
        using Spotlight::ControllerGlyph;
        for (auto* label : {ui->icon_controller, ui->icon_controller_shift, ui->icon_controller_num,
                            ui->key_stick, ui->key_stick_shift, ui->label_shift, ui->label_shift_shift}) {
            label->hide();
        }
        for (auto* key : {ui->key_cancel, ui->key_cancel_shift, ui->key_cancel_num}) {
            key->setText(ControllerGlyphLabel(ControllerGlyph::X));
        }
        for (auto* key : {ui->key_enter, ui->key_enter_shift, ui->key_enter_num}) {
            key->setText(ControllerGlyphLabel(ControllerGlyph::Plus));
        }
        for (auto* button : {ui->button_cancel, ui->button_cancel_shift, ui->button_cancel_num}) {
            button->setVisible(!initialize_parameters.disable_cancel_button);
        }
        for (auto* label : {ui->key_cancel, ui->key_cancel_shift, ui->key_cancel_num,
                            ui->label_cancel, ui->label_cancel_shift, ui->label_cancel_num}) {
            label->setVisible(!initialize_parameters.disable_cancel_button);
        }
        return;
    }
    const auto* handheld = system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Handheld);
    const auto* player_1 = system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
    const auto controller_type =
        handheld->IsConnected() ? handheld->GetNpadStyleIndex() : player_1->GetNpadStyleIndex();

    const QString theme = Spotlight::IsLight() ? QString{} : QStringLiteral("_dark");

    switch (controller_type) {
    case Core::HID::NpadStyleIndex::Fullkey:
    case Core::HID::NpadStyleIndex::GameCube:
        ui->icon_controller->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_pro%1.png);").arg(theme));
        ui->icon_controller_shift->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_pro%1.png);").arg(theme));
        ui->icon_controller_num->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_pro%1.png);").arg(theme));
        break;
    case Core::HID::NpadStyleIndex::JoyconDual:
        ui->icon_controller->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_dual_joycon%1.png);").arg(theme));
        ui->icon_controller_shift->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_dual_joycon%1.png);").arg(theme));
        ui->icon_controller_num->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_dual_joycon%1.png);").arg(theme));
        break;
    case Core::HID::NpadStyleIndex::JoyconLeft:
        ui->icon_controller->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_single_joycon_left%1.png);")
                .arg(theme));
        ui->icon_controller_shift->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_single_joycon_left%1.png);")
                .arg(theme));
        ui->icon_controller_num->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_single_joycon_left%1.png);")
                .arg(theme));
        break;
    case Core::HID::NpadStyleIndex::JoyconRight:
        ui->icon_controller->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_single_joycon_right%1.png);")
                .arg(theme));
        ui->icon_controller_shift->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_single_joycon_right%1.png);")
                .arg(theme));
        ui->icon_controller_num->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_single_joycon_right%1.png);")
                .arg(theme));
        break;
    case Core::HID::NpadStyleIndex::Handheld:
        ui->icon_controller->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_handheld%1.png);").arg(theme));
        ui->icon_controller_shift->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_handheld%1.png);").arg(theme));
        ui->icon_controller_num->setStyleSheet(
            QStringLiteral("image: url(:/overlay/controller_handheld%1.png);").arg(theme));
        break;
    default:
        break;
    }
}

void QtSoftwareKeyboardDialog::DisableKeyboardButtons() {
    switch (bottom_osk_index) {
    case BottomOSKIndex::LowerCase:
    case BottomOSKIndex::UpperCase:
    default: {
        for (const auto& keys : keyboard_buttons) {
            for (const auto& rows : keys) {
                for (auto* button : rows) {
                    if (!button) {
                        continue;
                    }

                    button->setEnabled(true);
                }
            }
        }

        const auto& key_disable_flags = initialize_parameters.key_disable_flags;

        ui->button_space->setDisabled(key_disable_flags.space);
        ui->button_space_shift->setDisabled(key_disable_flags.space);

        DisableSymbolKeys();

        // A game that asks for this type takes no other language.
        const bool other_languages = initialize_parameters.type != SwkbdType::Qwerty;
        ui->button_language->setEnabled(other_languages);
        ui->button_language_shift->setEnabled(other_languages);

        ui->button_percent->setDisabled(key_disable_flags.percent || key_disable_flags.username);

        ui->button_1->setDisabled(key_disable_flags.numbers);
        ui->button_2->setDisabled(key_disable_flags.numbers);
        ui->button_3->setDisabled(key_disable_flags.numbers);
        ui->button_4->setDisabled(key_disable_flags.numbers);
        ui->button_5->setDisabled(key_disable_flags.numbers);
        ui->button_6->setDisabled(key_disable_flags.numbers);
        ui->button_7->setDisabled(key_disable_flags.numbers);
        ui->button_8->setDisabled(key_disable_flags.numbers);
        ui->button_9->setDisabled(key_disable_flags.numbers);
        ui->button_0->setDisabled(key_disable_flags.numbers);

        ui->button_return->setEnabled(initialize_parameters.enable_return_button);
        ui->button_return_shift->setEnabled(initialize_parameters.enable_return_button);
        break;
    }
    case BottomOSKIndex::NumberPad: {
        for (const auto& rows : numberpad_buttons) {
            for (auto* button : rows) {
                if (!button) {
                    continue;
                }

                button->setEnabled(true);
            }
        }

        const auto enable_left_optional = initialize_parameters.left_optional_symbol_key != '\0';
        const auto enable_right_optional = initialize_parameters.right_optional_symbol_key != '\0';

        ui->button_left_optional_num->setEnabled(enable_left_optional);
        ui->button_left_optional_num->setVisible(enable_left_optional);

        ui->button_right_optional_num->setEnabled(enable_right_optional);
        ui->button_right_optional_num->setVisible(enable_right_optional);
        break;
    }
    }
}

void QtSoftwareKeyboardDialog::SetBackspaceOkEnabled() {
    if (is_inline) {
        const bool can_submit = current_text.size() >= initialize_parameters.min_text_length;
        const bool can_erase = initialize_parameters.enable_backspace_button && cursor_position > 0;

        ui->button_ok->setEnabled(can_submit);
        ui->button_ok_shift->setEnabled(can_submit);
        ui->button_ok_num->setEnabled(can_submit);

        ui->button_backspace->setEnabled(can_erase);
        ui->button_backspace_shift->setEnabled(can_erase);
        ui->button_backspace_num->setEnabled(can_erase);
    } else {
        const auto text_length = [this] {
            if (ui->topOSK->currentIndex() == 1) {
                return static_cast<u32>(ui->text_edit_osk->toPlainText().length());
            } else {
                return static_cast<u32>(ui->line_edit_osk->text().length());
            }
        }();

        const auto normal_cursor_position = [this] {
            if (ui->topOSK->currentIndex() == 1) {
                return ui->text_edit_osk->textCursor().position();
            } else {
                return ui->line_edit_osk->cursorPosition();
            }
        }();

        ui->button_ok->setEnabled(text_length >= initialize_parameters.min_text_length);
        ui->button_ok_shift->setEnabled(text_length >= initialize_parameters.min_text_length);
        ui->button_ok_num->setEnabled(text_length >= initialize_parameters.min_text_length);

        ui->button_backspace->setEnabled(initialize_parameters.enable_backspace_button &&
                                         normal_cursor_position > 0);
        ui->button_backspace_shift->setEnabled(initialize_parameters.enable_backspace_button &&
                                               normal_cursor_position > 0);
        ui->button_backspace_num->setEnabled(initialize_parameters.enable_backspace_button &&
                                             normal_cursor_position > 0);
    }
}

bool QtSoftwareKeyboardDialog::ValidateInputText(const QString& input_text) {
    const auto& key_disable_flags = initialize_parameters.key_disable_flags;

    const auto input_text_length = static_cast<u32>(input_text.length());

    if (input_text_length < initialize_parameters.min_text_length ||
        input_text_length > initialize_parameters.max_text_length) {
        return false;
    }

    if (key_disable_flags.space && input_text.contains(QLatin1Char{' '})) {
        return false;
    }

    if ((key_disable_flags.at || key_disable_flags.username) &&
        input_text.contains(QLatin1Char{'@'})) {
        return false;
    }

    if ((key_disable_flags.percent || key_disable_flags.username) &&
        input_text.contains(QLatin1Char{'%'})) {
        return false;
    }

    if (key_disable_flags.slash && input_text.contains(QLatin1Char{'/'})) {
        return false;
    }

    if ((key_disable_flags.backslash || key_disable_flags.username) &&
        input_text.contains(QLatin1Char('\\'))) {
        return false;
    }

    if (key_disable_flags.numbers &&
        std::any_of(input_text.begin(), input_text.end(), [](QChar c) { return c.isDigit(); })) {
        return false;
    }

    if (bottom_osk_index == BottomOSKIndex::NumberPad &&
        std::any_of(input_text.begin(), input_text.end(), [this](QChar c) {
            return !c.isDigit() && c != QChar{initialize_parameters.left_optional_symbol_key} &&
                   c != QChar{initialize_parameters.right_optional_symbol_key};
        })) {
        return false;
    }

    return true;
}

void QtSoftwareKeyboardDialog::ChangeBottomOSKIndex() {
    switch (bottom_osk_index) {
    case BottomOSKIndex::LowerCase:
        bottom_osk_index = BottomOSKIndex::UpperCase;
        ui->bottomOSK->setCurrentIndex(static_cast<int>(bottom_osk_index));

        SetCapsLockShown(false);
        break;
    case BottomOSKIndex::UpperCase:
        if (caps_lock_enabled) {
            caps_lock_enabled = false;

            SetCapsLockShown(false);

            ui->label_shift_shift->setText(QStringLiteral("Caps Lock"));

            bottom_osk_index = BottomOSKIndex::LowerCase;
            ui->bottomOSK->setCurrentIndex(static_cast<int>(bottom_osk_index));
        } else {
            caps_lock_enabled = true;

            SetCapsLockShown(true);

            ui->label_shift_shift->setText(QStringLiteral("Caps Lock Off"));
        }
        break;
    case BottomOSKIndex::NumberPad:
    default:
        break;
    }
}

void QtSoftwareKeyboardDialog::SetCapsLockShown(bool locked) {
    ui->button_shift_shift->setProperty("locked", locked);
    ui->button_shift_shift->style()->unpolish(ui->button_shift_shift);
    ui->button_shift_shift->style()->polish(ui->button_shift_shift);
}

void QtSoftwareKeyboardDialog::SetLayout(std::size_t index) {
    using namespace KeyboardLayouts;

    layout_index = index;
    building_text.clear();

    // The first row has the numbers in every language.
    for (std::size_t key = 0; key < NUM_ROWS * NUM_COLUMNS; ++key) {
        const auto key_row = key / NUM_COLUMNS + 1;
        const auto key_column = key % NUM_COLUMNS;
        keyboard_buttons[0][key_row][key_column]->setText(QChar{LAYOUTS[index].lower[key]});
        keyboard_buttons[1][key_row][key_column]->setText(QChar{LAYOUTS[index].upper[key]});
    }

    // The letters show the current language, and the language key the one it switches to.
    const auto name = [](std::size_t layout) {
        const auto text = LAYOUTS[layout].name;
        return QString::fromUtf16(text.data(), text.size());
    };
    const auto language = index == LATIN ? picked_language_index : index;
    ui->button_language->setText(name(index == LATIN ? language : LATIN));
    ui->button_language_shift->setText(name(NextLayout(language)));
}

void QtSoftwareKeyboardDialog::DisableSymbolKeys() {
    const auto& key_disable_flags = initialize_parameters.key_disable_flags;

    // Some languages have a letter there.
    ui->button_at->setDisabled((key_disable_flags.at || key_disable_flags.username) &&
                               ui->button_at->text() == QLatin1Char{'@'});
    ui->button_slash->setDisabled(key_disable_flags.slash &&
                                  ui->button_slash->text() == QLatin1Char{'/'});
}

void QtSoftwareKeyboardDialog::SwitchLayout(bool next_language) {
    using namespace KeyboardLayouts;

    const bool is_latin = layout_index == LATIN;
    if (!is_latin) {
        picked_language_index = layout_index;
    }
    if (next_language) {
        picked_language_index = NextLayout(picked_language_index);
    }
    picked_layout_index = next_language || is_latin ? picked_language_index : LATIN;
    SetLayout(picked_layout_index);
    DisableSymbolKeys();

    // Shift only lasts for one key, as it does for letters.
    if (next_language && !caps_lock_enabled) {
        caps_lock_enabled = true;
        ChangeBottomOSKIndex();
    }
}

std::u16string QtSoftwareKeyboardDialog::EditedText() const {
    if (is_inline) {
        return current_text;
    }
    return (ui->topOSK->currentIndex() == 1 ? ui->text_edit_osk->toPlainText()
                                            : ui->line_edit_osk->text())
        .toStdU16String();
}

s32 QtSoftwareKeyboardDialog::EditedCursor() const {
    if (is_inline) {
        return cursor_position;
    }
    return ui->topOSK->currentIndex() == 1 ? ui->text_edit_osk->textCursor().position()
                                           : ui->line_edit_osk->cursorPosition();
}

void QtSoftwareKeyboardDialog::ReplaceCharacter(std::u16string_view string) {
    if (is_inline && !inline_ime) {
        current_text.replace(cursor_position - 1, 1, string);
        cursor_position += static_cast<s32>(string.size()) - 1;

        SetBackspaceOkEnabled();

        emit SubmitInlineText(SwkbdReplyType::ChangedString, current_text, cursor_position);
        return;
    }

    const auto text = QString::fromUtf16(string.data(), string.size());
    if (!is_inline && ui->topOSK->currentIndex() == 1) {
        auto text_cursor = ui->text_edit_osk->textCursor();
        text_cursor.movePosition(QTextCursor::Left, QTextCursor::KeepAnchor);
        text_cursor.insertText(text);
    } else {
        ui->line_edit_osk->setSelection(ui->line_edit_osk->cursorPosition() - 1, 1);
        ui->line_edit_osk->insert(text);
    }
}

void QtSoftwareKeyboardDialog::TypeKey(const QString& text) {
    const auto compose = KeyboardLayouts::LAYOUTS[layout_index].compose;
    const auto before = EditedText();
    const bool replaces_selection = HasSelection();

    if (compose && IsBuildingCharacter()) {
        const auto replacement = compose(before[EditedCursor() - 1], text[0].unicode());
        if (!replacement.empty()) {
            if (before.size() - 1 + replacement.size() <= initialize_parameters.max_text_length) {
                ReplaceCharacter(replacement);
                SetBuildingCharacter();
            }
            return;
        }
    }

    if (is_inline) {
        InlineTextInsertString(text.toStdU16String());
    } else if (ui->topOSK->currentIndex() == 1) {
        ui->text_edit_osk->insertPlainText(text);
    } else {
        ui->line_edit_osk->insert(text);
    }

    if (compose && (replaces_selection || EditedText() != before)) {
        SetBuildingCharacter();
    }
}

bool QtSoftwareKeyboardDialog::EraseKey() {
    const auto erase = KeyboardLayouts::LAYOUTS[layout_index].erase;
    if (!erase || !IsBuildingCharacter()) {
        return false;
    }

    const auto left = erase(EditedText()[EditedCursor() - 1]);
    if (left.empty()) {
        building_text.clear();
        return false;
    }

    ReplaceCharacter(left);
    SetBuildingCharacter();
    return true;
}

bool QtSoftwareKeyboardDialog::HasSelection() const {
    if (is_inline && !inline_ime) {
        return false;
    }
    return ui->topOSK->currentIndex() == 1 ? ui->text_edit_osk->textCursor().hasSelection()
                                           : ui->line_edit_osk->hasSelectedText();
}

bool QtSoftwareKeyboardDialog::IsBuildingCharacter() const {
    return !building_text.empty() && building_cursor > 0 && building_text == EditedText() &&
           building_cursor == EditedCursor() && !HasSelection();
}

void QtSoftwareKeyboardDialog::EndBuildingIfChanged() {
    // Undoing the change later must not bring the old character back.
    if (!IsBuildingCharacter()) {
        building_text.clear();
    }
}

void QtSoftwareKeyboardDialog::SetBuildingCharacter() {
    building_text = EditedText();
    building_cursor = EditedCursor();
}

void QtSoftwareKeyboardDialog::NormalKeyboardButtonClicked(QPushButton* button) {
    CommitComposition();

    if (button == ui->button_ampersand) {
        if (ui->topOSK->currentIndex() == 1) {
            ui->text_edit_osk->insertPlainText(QStringLiteral("&"));
        } else {
            ui->line_edit_osk->insert(QStringLiteral("&"));
        }
        return;
    }

    if (button == ui->button_return || button == ui->button_return_shift) {
        if (ui->topOSK->currentIndex() == 1) {
            ui->text_edit_osk->insertPlainText(QStringLiteral("\n"));
        } else {
            ui->line_edit_osk->insert(QStringLiteral("\n"));
        }
        return;
    }

    if (button == ui->button_space || button == ui->button_space_shift) {
        if (ui->topOSK->currentIndex() == 1) {
            ui->text_edit_osk->insertPlainText(QStringLiteral(" "));
        } else {
            ui->line_edit_osk->insert(QStringLiteral(" "));
        }
        return;
    }

    if (button == ui->button_shift || button == ui->button_shift_shift) {
        ChangeBottomOSKIndex();
        return;
    }

    if (button == ui->button_language || button == ui->button_language_shift) {
        SwitchLayout(button == ui->button_language_shift);
        return;
    }

    if (button == ui->button_backspace || button == ui->button_backspace_shift ||
        button == ui->button_backspace_num) {
        if (EraseKey()) {
            return;
        }

        if (ui->topOSK->currentIndex() == 1) {
            auto text_cursor = ui->text_edit_osk->textCursor();
            ui->text_edit_osk->setTextCursor(text_cursor);
            text_cursor.deletePreviousChar();
        } else {
            ui->line_edit_osk->backspace();
        }
        return;
    }

    if (button == ui->button_ok || button == ui->button_ok_shift || button == ui->button_ok_num) {
        const auto text = ui->topOSK->currentIndex() == 1 ? ui->text_edit_osk->toPlainText()
                                                          : ui->line_edit_osk->text();
        auto text_str = Common::U16StringFromBuffer(text.utf16(), text.size());

        emit SubmitNormalText(SwkbdResult::Ok, std::move(text_str));
        return;
    }

    TypeKey(button->text());

    // Revert the keyboard to lowercase if the shift key is active.
    if (bottom_osk_index == BottomOSKIndex::UpperCase && !caps_lock_enabled) {
        // This is set to true since ChangeBottomOSKIndex will change bottom_osk_index to LowerCase
        // if bottom_osk_index is UpperCase and caps_lock_enabled is true.
        caps_lock_enabled = true;
        ChangeBottomOSKIndex();
    }
}

void QtSoftwareKeyboardDialog::InlineKeyboardButtonClicked(QPushButton* button) {
    // Some IMEs drop what they were composing here, which can disable OK and backspace.
    CommitComposition();

    if (!button->isEnabled()) {
        return;
    }

    if (button == ui->button_ampersand) {
        InlineTextInsertString(u"&");
        return;
    }

    if (button == ui->button_return || button == ui->button_return_shift) {
        InlineTextInsertString(u"\n");
        return;
    }

    if (button == ui->button_space || button == ui->button_space_shift) {
        InlineTextInsertString(u" ");
        return;
    }

    if (button == ui->button_shift || button == ui->button_shift_shift) {
        ChangeBottomOSKIndex();
        return;
    }

    if (button == ui->button_language || button == ui->button_language_shift) {
        SwitchLayout(button == ui->button_language_shift);
        return;
    }

    if (button == ui->button_backspace || button == ui->button_backspace_shift ||
        button == ui->button_backspace_num) {
        if (EraseKey()) {
            return;
        }

        if (inline_ime) {
            ui->line_edit_osk->backspace();
            return;
        }

        if (cursor_position <= 0 || current_text.empty()) {
            cursor_position = 0;
            return;
        }

        --cursor_position;

        current_text.erase(cursor_position, 1);

        SetBackspaceOkEnabled();

        emit SubmitInlineText(SwkbdReplyType::ChangedString, current_text, cursor_position);
        return;
    }

    if (button == ui->button_ok || button == ui->button_ok_shift || button == ui->button_ok_num) {
        emit SubmitInlineText(SwkbdReplyType::DecidedEnter, current_text, cursor_position);
        return;
    }

    TypeKey(button->text());

    // Revert the keyboard to lowercase if the shift key is active.
    if (bottom_osk_index == BottomOSKIndex::UpperCase && !caps_lock_enabled) {
        // This is set to true since ChangeBottomOSKIndex will change bottom_osk_index to LowerCase
        // if bottom_osk_index is UpperCase and caps_lock_enabled is true.
        caps_lock_enabled = true;
        ChangeBottomOSKIndex();
    }
}

void QtSoftwareKeyboardDialog::InlineTextInsertString(std::u16string_view string) {
    if (inline_ime) {
        ui->line_edit_osk->insert(QString::fromUtf16(string.data(), string.size()));
        return;
    }

    if ((current_text.size() + string.size()) > initialize_parameters.max_text_length) {
        return;
    }

    building_text.clear();
    current_text.insert(cursor_position, string);

    cursor_position += static_cast<s32>(string.size());

    SetBackspaceOkEnabled();

    emit SubmitInlineText(SwkbdReplyType::ChangedString, current_text, cursor_position);
}

void QtSoftwareKeyboardDialog::SetupInlineTextField() {
    ui->topOSK->setCurrentIndex(0);
    ui->boxOSK->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Ignored);
    // The game only hears of changes while the keyboard is shown.
    ui->line_edit_osk->blockSignals(true);
    ui->line_edit_osk->installEventFilter(this);

    connect(ui->line_edit_osk, &QLineEdit::textChanged, this,
            &QtSoftwareKeyboardDialog::SendInlineTextField);
    connect(ui->line_edit_osk, &QLineEdit::cursorPositionChanged, this,
            &QtSoftwareKeyboardDialog::SendInlineTextField);
}

void QtSoftwareKeyboardDialog::SendInlineTextField() {
    if (ui->line_edit_osk->signalsBlocked()) {
        return;
    }

    // The game shows what is composing too, as far as the text field will take it.
    auto text = ui->line_edit_osk->text().toStdU16String();
    auto position = ui->line_edit_osk->cursorPosition();
    const auto composing =
        std::u16string_view{composing_text}.substr(0, ui->line_edit_osk->maxLength() - text.size());
    text.insert(position, composing);
    position += static_cast<s32>(composing.size());

    bool text_changed = text != current_text;
    if (composing_text.empty() && ignored_text) {
        // If the game had set another text, send this one again so that it can do so now.
        text_changed |= text != ignored_text->input_text;
        ignored_text.reset();
    }
    if (!text_changed && position == cursor_position) {
        return;
    }
    current_text = std::move(text);
    cursor_position = position;

    EndBuildingIfChanged();
    ShowInlineTextLength();
    SetBackspaceOkEnabled();

    emit SubmitInlineText(text_changed ? SwkbdReplyType::ChangedString
                                       : SwkbdReplyType::MovedCursor,
                          current_text, cursor_position);
}

void QtSoftwareKeyboardDialog::ShowInlineText() {
    const QSignalBlocker blocker{ui->line_edit_osk};
    const auto text = QString::fromStdU16String(current_text);

    // Setting the text or the cursor ends a composition, so leave them alone if they are right.
    if (ui->line_edit_osk->text() != text) {
        ui->line_edit_osk->setText(text);
        current_text = ui->line_edit_osk->text().toStdU16String();
    }
    if (ui->line_edit_osk->cursorPosition() != cursor_position) {
        ui->line_edit_osk->setCursorPosition(cursor_position);
        cursor_position = ui->line_edit_osk->cursorPosition();
    }

    ShowInlineTextLength();
}

void QtSoftwareKeyboardDialog::ShowInlineTextLength() {
    ui->label_characters->setText(QStringLiteral("%1/%2")
                                      .arg(current_text.size())
                                      .arg(initialize_parameters.max_text_length));
}

void QtSoftwareKeyboardDialog::CommitComposition() {
    // On Windows only reset() commits. commit() is for the platforms that implement it.
    QGuiApplication::inputMethod()->commit();
    QGuiApplication::inputMethod()->reset();
    if (inline_ime) {
        SendInlineTextField();
    }
}

void QtSoftwareKeyboardDialog::SetupMouseHover() {
    // setFocus() has a bug where continuously changing focus will cause the focus UI to
    // mysteriously disappear. A workaround we have found is using the mouse to hover over
    // the buttons to act in place of the button focus. As a result, we will have to set
    // a blank cursor when hovering over all the buttons and set a no focus policy so the
    // buttons do not stay in focus in addition to the mouse hover.
    for (auto* button : all_buttons) {
        button->setCursor(QCursor(Qt::BlankCursor));
        button->setFocusPolicy(Qt::NoFocus);
    }
}

template <Core::HID::NpadButton... T>
void QtSoftwareKeyboardDialog::HandleButtonPressedOnce() {
    const auto f = [this](Core::HID::NpadButton button) {
        if (input_interpreter->IsButtonPressedOnce(button)) {
            TranslateButtonPress(button);
        }
    };

    (f(T), ...);
}

template <Core::HID::NpadButton... T>
void QtSoftwareKeyboardDialog::HandleButtonHold() {
    const auto f = [this](Core::HID::NpadButton button) {
        if (input_interpreter->IsButtonHeld(button)) {
            TranslateButtonPress(button);
        }
    };

    (f(T), ...);
}

void QtSoftwareKeyboardDialog::PollInput() {
    if (!input_interpreter || !isVisible() || Spotlight::IsBigPictureActive()) {
        return;
    }

    input_interpreter->PollInput();
    HandleButtonPressedOnce<
        Core::HID::NpadButton::A, Core::HID::NpadButton::B, Core::HID::NpadButton::X,
        Core::HID::NpadButton::Y, Core::HID::NpadButton::StickL, Core::HID::NpadButton::StickR,
        Core::HID::NpadButton::L, Core::HID::NpadButton::R, Core::HID::NpadButton::Plus,
        Core::HID::NpadButton::Left, Core::HID::NpadButton::Up, Core::HID::NpadButton::Right,
        Core::HID::NpadButton::Down, Core::HID::NpadButton::StickLLeft,
        Core::HID::NpadButton::StickLUp, Core::HID::NpadButton::StickLRight,
        Core::HID::NpadButton::StickLDown, Core::HID::NpadButton::StickRLeft,
        Core::HID::NpadButton::StickRUp, Core::HID::NpadButton::StickRRight,
        Core::HID::NpadButton::StickRDown>();
    HandleButtonHold<
        Core::HID::NpadButton::B, Core::HID::NpadButton::L, Core::HID::NpadButton::R,
        Core::HID::NpadButton::Left, Core::HID::NpadButton::Up, Core::HID::NpadButton::Right,
        Core::HID::NpadButton::Down, Core::HID::NpadButton::StickLLeft,
        Core::HID::NpadButton::StickLUp, Core::HID::NpadButton::StickLRight,
        Core::HID::NpadButton::StickLDown, Core::HID::NpadButton::StickRLeft,
        Core::HID::NpadButton::StickRUp, Core::HID::NpadButton::StickRRight,
        Core::HID::NpadButton::StickRDown>();
}

void QtSoftwareKeyboardDialog::TranslateButtonPress(Core::HID::NpadButton button) {
    const auto previous_osk_index = bottom_osk_index;

    switch (button) {
    case Core::HID::NpadButton::A:
        switch (bottom_osk_index) {
        case BottomOSKIndex::LowerCase:
        case BottomOSKIndex::UpperCase:
            keyboard_buttons[static_cast<std::size_t>(bottom_osk_index)][row][column]->click();
            break;
        case BottomOSKIndex::NumberPad:
            numberpad_buttons[row][column]->click();
            break;
        default:
            break;
        }
        break;
    case Core::HID::NpadButton::B:
        switch (bottom_osk_index) {
        case BottomOSKIndex::LowerCase:
            ui->button_backspace->click();
            break;
        case BottomOSKIndex::UpperCase:
            ui->button_backspace_shift->click();
            break;
        case BottomOSKIndex::NumberPad:
            ui->button_backspace_num->click();
            break;
        default:
            break;
        }
        break;
    case Core::HID::NpadButton::X:
        if (Spotlight::IsBigPictureActive() && initialize_parameters.disable_cancel_button) {
            return;
        }
        if (is_inline) {
            emit SubmitInlineText(SwkbdReplyType::DecidedCancel, current_text, cursor_position);
        } else {
            const auto text = ui->topOSK->currentIndex() == 1 ? ui->text_edit_osk->toPlainText()
                                                              : ui->line_edit_osk->text();
            auto text_str = Common::U16StringFromBuffer(text.utf16(), text.size());

            emit SubmitNormalText(SwkbdResult::Cancel, std::move(text_str));
        }
        break;
    case Core::HID::NpadButton::Y:
        switch (bottom_osk_index) {
        case BottomOSKIndex::LowerCase:
            ui->button_space->click();
            break;
        case BottomOSKIndex::UpperCase:
            ui->button_space_shift->click();
            break;
        case BottomOSKIndex::NumberPad:
        default:
            break;
        }
        break;
    case Core::HID::NpadButton::StickL:
    case Core::HID::NpadButton::StickR:
        switch (bottom_osk_index) {
        case BottomOSKIndex::LowerCase:
            ui->button_shift->click();
            break;
        case BottomOSKIndex::UpperCase:
            ui->button_shift_shift->click();
            break;
        case BottomOSKIndex::NumberPad:
        default:
            break;
        }
        break;
    case Core::HID::NpadButton::L:
        MoveTextCursorDirection(Direction::Left);
        break;
    case Core::HID::NpadButton::R:
        MoveTextCursorDirection(Direction::Right);
        break;
    case Core::HID::NpadButton::Plus:
        switch (bottom_osk_index) {
        case BottomOSKIndex::LowerCase:
            ui->button_ok->click();
            break;
        case BottomOSKIndex::UpperCase:
            ui->button_ok_shift->click();
            break;
        case BottomOSKIndex::NumberPad:
            ui->button_ok_num->click();
            break;
        default:
            break;
        }
        break;
    case Core::HID::NpadButton::Left:
    case Core::HID::NpadButton::StickLLeft:
    case Core::HID::NpadButton::StickRLeft:
        MoveButtonDirection(Direction::Left);
        break;
    case Core::HID::NpadButton::Up:
    case Core::HID::NpadButton::StickLUp:
    case Core::HID::NpadButton::StickRUp:
        MoveButtonDirection(Direction::Up);
        break;
    case Core::HID::NpadButton::Right:
    case Core::HID::NpadButton::StickLRight:
    case Core::HID::NpadButton::StickRRight:
        MoveButtonDirection(Direction::Right);
        break;
    case Core::HID::NpadButton::Down:
    case Core::HID::NpadButton::StickLDown:
    case Core::HID::NpadButton::StickRDown:
        MoveButtonDirection(Direction::Down);
        break;
    default:
        break;
    }

    // Shift shows another page, with its own buttons.
    if (bottom_osk_index != previous_osk_index) {
        HighlightCurrentButton();
    }
}

void QtSoftwareKeyboardDialog::MoveButtonDirection(Direction direction) {
    // Changes the row or column index depending on the direction.
    auto move_direction = [this, direction](std::size_t max_rows, std::size_t max_columns) {
        switch (direction) {
        case Direction::Left:
            column = (column + max_columns - 1) % max_columns;
            break;
        case Direction::Up:
            row = (row + max_rows - 1) % max_rows;
            break;
        case Direction::Right:
            column = (column + 1) % max_columns;
            break;
        case Direction::Down:
            row = (row + 1) % max_rows;
            break;
        default:
            break;
        }
    };

    // Store the initial row and column.
    const auto initial_row = row;
    const auto initial_column = column;

    switch (bottom_osk_index) {
    case BottomOSKIndex::LowerCase:
    case BottomOSKIndex::UpperCase: {
        const auto index = static_cast<std::size_t>(bottom_osk_index);

        const auto* const prev_button = keyboard_buttons[index][row][column];
        move_direction(NUM_ROWS_NORMAL, NUM_COLUMNS_NORMAL);
        auto* curr_button = keyboard_buttons[index][row][column];

        while (!curr_button || !curr_button->isEnabled() || curr_button == prev_button) {
            // If we returned back to where we started from, break the loop.
            if (row == initial_row && column == initial_column) {
                break;
            }

            move_direction(NUM_ROWS_NORMAL, NUM_COLUMNS_NORMAL);
            curr_button = keyboard_buttons[index][row][column];
        }

        HighlightCurrentButton();
        break;
    }
    case BottomOSKIndex::NumberPad: {
        const auto* const prev_button = numberpad_buttons[row][column];
        move_direction(NUM_ROWS_NUMPAD, NUM_COLUMNS_NUMPAD);
        auto* curr_button = numberpad_buttons[row][column];

        while (!curr_button || !curr_button->isEnabled() || curr_button == prev_button) {
            // If we returned back to where we started from, break the loop.
            if (row == initial_row && column == initial_column) {
                break;
            }

            move_direction(NUM_ROWS_NUMPAD, NUM_COLUMNS_NUMPAD);
            curr_button = numberpad_buttons[row][column];
        }

        HighlightCurrentButton();
        break;
    }
    default:
        break;
    }
}

void QtSoftwareKeyboardDialog::MoveTextCursorDirection(Direction direction) {
    building_text.clear();

    if (inline_ime) {
        CommitComposition();
        ui->line_edit_osk->setCursorPosition(ui->line_edit_osk->cursorPosition() +
                                             (direction == Direction::Left ? -1 : 1));
        return;
    }

    switch (direction) {
    case Direction::Left:
        if (is_inline) {
            if (cursor_position <= 0) {
                cursor_position = 0;
            } else {
                --cursor_position;
                emit SubmitInlineText(SwkbdReplyType::MovedCursor, current_text, cursor_position);
            }
        } else {
            if (ui->topOSK->currentIndex() == 1) {
                ui->text_edit_osk->moveCursor(QTextCursor::Left);
            } else {
                ui->line_edit_osk->setCursorPosition(ui->line_edit_osk->cursorPosition() - 1);
            }
        }
        break;
    case Direction::Right:
        if (is_inline) {
            if (cursor_position >= static_cast<s32>(current_text.size())) {
                cursor_position = static_cast<s32>(current_text.size());
            } else {
                ++cursor_position;
                emit SubmitInlineText(SwkbdReplyType::MovedCursor, current_text, cursor_position);
            }
        } else {
            if (ui->topOSK->currentIndex() == 1) {
                ui->text_edit_osk->moveCursor(QTextCursor::Right);
            } else {
                ui->line_edit_osk->setCursorPosition(ui->line_edit_osk->cursorPosition() + 1);
            }
        }
        break;
    default:
        break;
    }
}

void QtSoftwareKeyboardDialog::StartInputPolling() {
    if (input_interpreter) {
        input_timer.start();
    }
}

void QtSoftwareKeyboardDialog::StopInputPolling() {
    input_timer.stop();
    if (input_interpreter) {
        input_interpreter->ResetButtonStates();
    }
}

QtSoftwareKeyboard::QtSoftwareKeyboard(MainWindow& main_window) {
    connect(this, &QtSoftwareKeyboard::MainWindowInitializeKeyboard, &main_window,
            &MainWindow::SoftwareKeyboardInitialize, Qt::QueuedConnection);
    connect(this, &QtSoftwareKeyboard::MainWindowShowNormalKeyboard, &main_window,
            &MainWindow::SoftwareKeyboardShowNormal, Qt::QueuedConnection);
    connect(this, &QtSoftwareKeyboard::MainWindowShowTextCheckDialog, &main_window,
            &MainWindow::SoftwareKeyboardShowTextCheck, Qt::QueuedConnection);
    connect(this, &QtSoftwareKeyboard::MainWindowShowInlineKeyboard, &main_window,
            &MainWindow::SoftwareKeyboardShowInline, Qt::QueuedConnection);
    connect(this, &QtSoftwareKeyboard::MainWindowHideInlineKeyboard, &main_window,
            &MainWindow::SoftwareKeyboardHideInline, Qt::QueuedConnection);
    connect(this, &QtSoftwareKeyboard::MainWindowInlineTextChanged, &main_window,
            &MainWindow::SoftwareKeyboardInlineTextChanged, Qt::QueuedConnection);
    connect(this, &QtSoftwareKeyboard::MainWindowExitKeyboard, &main_window,
            &MainWindow::SoftwareKeyboardExit, Qt::QueuedConnection);
    connect(&main_window, &MainWindow::SoftwareKeyboardSubmitNormalText, this,
            &QtSoftwareKeyboard::SubmitNormalText, Qt::QueuedConnection);
    connect(&main_window, &MainWindow::SoftwareKeyboardSubmitInlineText, this,
            &QtSoftwareKeyboard::SubmitInlineText, Qt::QueuedConnection);
}

QtSoftwareKeyboard::~QtSoftwareKeyboard() = default;

void QtSoftwareKeyboard::InitializeKeyboard(
    bool is_inline, Core::Frontend::KeyboardInitializeParameters initialize_parameters,
    SubmitNormalCallback submit_normal_callback_, SubmitInlineCallback submit_inline_callback_) {
    if (is_inline) {
        submit_inline_callback = std::move(submit_inline_callback_);
    } else {
        submit_normal_callback = std::move(submit_normal_callback_);
    }

    LOG_INFO(Service_AM,
             "\nKeyboardInitializeParameters:"
             "\nok_text={}"
             "\nheader_text={}"
             "\nsub_text={}"
             "\nguide_text={}"
             "\ninitial_text={}"
             "\nmax_text_length={}"
             "\nmin_text_length={}"
             "\ninitial_cursor_position={}"
             "\ntype={}"
             "\npassword_mode={}"
             "\ntext_draw_type={}"
             "\nkey_disable_flags={}"
             "\nuse_blur_background={}"
             "\nenable_backspace_button={}"
             "\nenable_return_button={}"
             "\ndisable_cancel_button={}",
             Common::UTF16ToUTF8(initialize_parameters.ok_text),
             Common::UTF16ToUTF8(initialize_parameters.header_text),
             Common::UTF16ToUTF8(initialize_parameters.sub_text),
             Common::UTF16ToUTF8(initialize_parameters.guide_text),
             Common::UTF16ToUTF8(initialize_parameters.initial_text),
             initialize_parameters.max_text_length, initialize_parameters.min_text_length,
             initialize_parameters.initial_cursor_position, initialize_parameters.type,
             initialize_parameters.password_mode, initialize_parameters.text_draw_type,
             initialize_parameters.key_disable_flags.raw, initialize_parameters.use_blur_background,
             initialize_parameters.enable_backspace_button,
             initialize_parameters.enable_return_button,
             initialize_parameters.disable_cancel_button);

    emit MainWindowInitializeKeyboard(is_inline, std::move(initialize_parameters));
}

void QtSoftwareKeyboard::ShowNormalKeyboard() const {
    emit MainWindowShowNormalKeyboard();
}

void QtSoftwareKeyboard::ShowTextCheckDialog(
    Service::AM::Frontend::SwkbdTextCheckResult text_check_result,
    std::u16string text_check_message) const {
    emit MainWindowShowTextCheckDialog(text_check_result, std::move(text_check_message));
}

void QtSoftwareKeyboard::ShowInlineKeyboard(
    Core::Frontend::InlineAppearParameters appear_parameters) const {
    LOG_INFO(Service_AM,
             "\nInlineAppearParameters:"
             "\nmax_text_length={}"
             "\nmin_text_length={}"
             "\nkey_top_scale_x={}"
             "\nkey_top_scale_y={}"
             "\nkey_top_translate_x={}"
             "\nkey_top_translate_y={}"
             "\ntype={}"
             "\nkey_disable_flags={}"
             "\nkey_top_as_floating={}"
             "\nenable_backspace_button={}"
             "\nenable_return_button={}"
             "\ndisable_cancel_button={}",
             appear_parameters.max_text_length, appear_parameters.min_text_length,
             appear_parameters.key_top_scale_x, appear_parameters.key_top_scale_y,
             appear_parameters.key_top_translate_x, appear_parameters.key_top_translate_y,
             appear_parameters.type, appear_parameters.key_disable_flags.raw,
             appear_parameters.key_top_as_floating, appear_parameters.enable_backspace_button,
             appear_parameters.enable_return_button, appear_parameters.disable_cancel_button);

    emit MainWindowShowInlineKeyboard(std::move(appear_parameters));
}

void QtSoftwareKeyboard::HideInlineKeyboard() const {
    emit MainWindowHideInlineKeyboard();
}

void QtSoftwareKeyboard::InlineTextChanged(
    Core::Frontend::InlineTextParameters text_parameters) const {
    LOG_INFO(Service_AM,
             "\nInlineTextParameters:"
             "\ninput_text={}"
             "\ncursor_position={}",
             Common::UTF16ToUTF8(text_parameters.input_text), text_parameters.cursor_position);

    emit MainWindowInlineTextChanged(std::move(text_parameters));
}

void QtSoftwareKeyboard::ExitKeyboard() const {
    emit MainWindowExitKeyboard();
}

void QtSoftwareKeyboard::SubmitNormalText(Service::AM::Frontend::SwkbdResult result,
                                          std::u16string submitted_text, bool confirmed) const {
    submit_normal_callback(result, submitted_text, confirmed);
}

void QtSoftwareKeyboard::SubmitInlineText(Service::AM::Frontend::SwkbdReplyType reply_type,
                                          std::u16string submitted_text,
                                          s32 cursor_position) const {
    submit_inline_callback(reply_type, submitted_text, cursor_position);
}
