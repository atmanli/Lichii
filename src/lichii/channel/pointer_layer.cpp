// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>

#include <QApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>

#include "common/param_package.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "lichii/channel/channel_theme.h"
#include "lichii/channel/dialog_keys.h"
#include "lichii/channel/pointer_layer.h"

namespace Channel {

namespace {

constexpr int PollMs = 8;
constexpr qint64 GyroRestMs = 5000;
// Turning this fast (turns per second) brings the gyro pointer back after the rest.
constexpr float GyroWakeTurns = 0.12f;
constexpr float MenuStick = 0.5f;
constexpr qint64 HideAfterMs = 8000;
constexpr qint64 RecentreHoldMs = 500;
constexpr std::size_t TrailLength = 10;
constexpr std::size_t HandheldIndex = 8;

// Bits of Core::HID::NpadButton.
constexpr u64 ButtonA = 1ULL << 0;
constexpr u64 ButtonB = 1ULL << 1;
constexpr u64 StickL = 1ULL << 4;
constexpr u64 ButtonL = 1ULL << 6;
constexpr u64 ButtonR = 1ULL << 7;
constexpr u64 ButtonZL = 1ULL << 8;
constexpr u64 ButtonZR = 1ULL << 9;

constexpr u64 DLeft = 1ULL << 12;
constexpr u64 DUp = 1ULL << 13;
constexpr u64 DRight = 1ULL << 14;
constexpr u64 DDown = 1ULL << 15;

constexpr qint64 NavFirstRepeatMs = 380;
constexpr qint64 NavRepeatMs = 110;
constexpr float NavStick = 0.6f;

constexpr float StickMax = 32767.0f;
// Motion reports rotation in turns per second.
constexpr float TurnsToRadians = 6.2831853f;

} // namespace

PointerLayer::PointerLayer(Core::HID::HIDCore& hid_core_, InputCommon::InputSubsystem* input,
                           QWidget* parent)
    : QWidget(parent), hid_core(hid_core_), pads(std::make_unique<PadReader>(input)) {
    pad_refresh.setInterval(1000);
    connect(&pad_refresh, &QTimer::timeout, this, [this] { pads->Refresh(); });
    setObjectName(QStringLiteral("channelPointerLayer"));
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    setFocusPolicy(Qt::NoFocus);
    poll_timer.setInterval(PollMs);
    poll_timer.setTimerType(Qt::PreciseTimer);
    connect(&poll_timer, &QTimer::timeout, this, &PointerLayer::Poll);
    clock.start();
    if (parent) {
        parent->installEventFilter(this);
        setGeometry(parent->rect());
    }
    qApp->installEventFilter(this);
    // Nothing is read under the other home screens: whether the pointers are wanted is checked
    // a few times a second, which reads no input.
    need_timer.setInterval(250);
    connect(&need_timer, &QTimer::timeout, this, &PointerLayer::UpdateRunning);
    need_timer.start();
    hide();
    SetActive(true);
}

PointerLayer::~PointerLayer() {
    qApp->removeEventFilter(this);
}

void PointerLayer::SetEnabledFor(std::function<bool()> enabled) {
    enabled_for = std::move(enabled);
    UpdateRunning();
}

void PointerLayer::SetEmulationState(Pointer::EmulationState new_state) {
    state = new_state;
    SetActive(Pointer::PointersActive(state));
}

void PointerLayer::SetActive(bool new_active) {
    if (active == new_active) {
        return;
    }
    active = new_active;
    UpdateRunning();
    emit ActiveChanged(active);
}

void PointerLayer::UpdateRunning() {
    const bool want = active && enabled_for && enabled_for();
    if (running == want) {
        return;
    }
    running = want;
    if (running) {
        // Buttons still held from the game count as held, not as new presses here.
        prime = true;
        last_poll = clock.elapsed();
        pads->Refresh();
        pad_refresh.start();
        // As often as the menu frame rate asks, but never slower than 30 times a second.
        poll_timer.setInterval(std::clamp(Theme::FrameMs(), PollMs, 33));
        poll_timer.start();
    } else {
        poll_timer.stop();
        pad_refresh.stop();
        // The pads are let go, so their motion sensors go back to how the driver keeps them.
        pads->Clear();
        for (std::size_t i = 0; i < players.size(); ++i) {
            LeaveHover(static_cast<int>(i));
            auto& player = players[i];
            player.visible = false;
            player.trail.clear();
            player.velocity = {};
        }
        hide();
    }
}

QWidget* PointerLayer::TargetAt(QPointF position) const {
    QWidget* host = parentWidget();
    if (!host) {
        return nullptr;
    }
    QWidget* target = host->childAt(position.toPoint());
    return target ? target : host;
}

void PointerLayer::LeaveHover(int index) {
    auto& player = players[static_cast<std::size_t>(index)];
    if (QWidget* last = player.hover_target) {
        player.hover_target = nullptr;
        QEvent leave(QEvent::Leave);
        sending = true;
        QCoreApplication::sendEvent(last, &leave);
        sending = false;
    }
}

void PointerLayer::Hover(int index) {
    auto& player = players[static_cast<std::size_t>(index)];
    const QPointF pos(player.position.x, player.position.y);
    QWidget* target = TargetAt(pos);
    if (target != player.hover_target) {
        LeaveHover(index);
    }
    if (!target) {
        return;
    }
    player.hover_target = target;
    target->setProperty("channelPointerPlayer", index);
    const QPointF local = target->mapFrom(parentWidget(), pos);
    QMouseEvent move(QEvent::MouseMove, local, mapToGlobal(pos), Qt::NoButton, Qt::NoButton,
                     Qt::NoModifier);
    sending = true;
    QCoreApplication::sendEvent(target, &move);
    sending = false;
}

bool PointerLayer::IsShown(int index) const {
    return index >= 0 && index < MaxPlayers && running &&
           players[static_cast<std::size_t>(index)].visible;
}

std::optional<QPoint> PointerLayer::ShownAt(int index) const {
    if (!IsShown(index)) {
        return std::nullopt;
    }
    const auto& player = players[static_cast<std::size_t>(index)];
    return mapToGlobal(QPointF(player.position.x, player.position.y)).toPoint();
}

void PointerLayer::Click(int index) {
    const auto& player = players[static_cast<std::size_t>(index)];
    const QPointF pos(player.position.x, player.position.y);
    QWidget* target = TargetAt(pos);
    if (!target) {
        return;
    }
    target->setProperty("channelPointerPlayer", index);
    const QPointF local = target->mapFrom(parentWidget(), pos);
    QMouseEvent press(QEvent::MouseButtonPress, local, mapToGlobal(pos), Qt::LeftButton,
                      Qt::LeftButton, Qt::NoModifier);
    QMouseEvent release(QEvent::MouseButtonRelease, local, mapToGlobal(pos), Qt::LeftButton,
                        Qt::NoButton, Qt::NoModifier);
    sending = true;
    QPointer<QWidget> guard(target);
    QCoreApplication::sendEvent(target, &press);
    if (guard) {
        QCoreApplication::sendEvent(target, &release);
    }
    sending = false;
}

void PointerLayer::SendKey(int index, int key) {
    QWidget* target = QApplication::focusWidget();
    if (!target || target->window() != window()) {
        target = TargetAt(QPointF(players[static_cast<std::size_t>(index)].position.x,
                                  players[static_cast<std::size_t>(index)].position.y));
    }
    if (target) {
        QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
        key_player = index;
        QCoreApplication::sendEvent(target, &press);
        key_player = -1;
    }
}

void PointerLayer::SendMenuKey(int index, int key) {
    if (window()->isActiveWindow()) {
        SendKey(index, key);
    } else {
        SendKeyToDialog(window(), static_cast<Qt::Key>(key));
    }
}

namespace {

// One player's input for a poll, from their emulated controller or a directly read pad.
struct Input {
    bool connected = false;
    bool direct = false; // A pad read directly, which also navigates the menu.
    u64 buttons = 0;
    bool gyro_seen = false;
    float yaw = 0;   // Turns per second.
    float pitch = 0; // Turns per second.
    float left_x = 0, left_y = 0, right_x = 0, right_y = 0;
};

std::string EngineOf(const Settings::PlayerInput& player) {
    return Common::ParamPackage(player.buttons[Settings::NativeButton::A]).Get("engine", "");
}

bool MappedTo(const Settings::PlayerInput& player, const PadReader::Pad& pad) {
    const Common::ParamPackage param(player.buttons[Settings::NativeButton::A]);
    const std::string engine = param.Get("engine", "");
    return (engine == "sdl" || engine == "joycon") && param.Get("guid", "") == pad.guid &&
           param.Get("port", 0) == pad.port;
}

} // namespace

void PointerLayer::Poll() {
    if (!running) {
        return;
    }
    const qint64 now = clock.elapsed();
    const float dt = std::clamp(static_cast<float>(now - last_poll) / 1000.0f, 0.001f, 0.05f);
    last_poll = now;
    const bool enabled = enabled_for && enabled_for();
    const bool shown = enabled && window()->isActiveWindow();
    // A settings window over the Channel home: directly read pads move through it.
    const bool in_dialog = enabled && !shown && ModalOver(window()) != nullptr;
    const float w = static_cast<float>(width());
    const float h = static_cast<float>(height());
    // On the Controllers page a controller no player uses joins when it presses a button, so its
    // presses don't also move or press anything.
    const QWidget* focus_widget = QApplication::focusWidget();
    const bool joining = focus_widget != nullptr &&
                         focus_widget->property("channelJoining").toBool();
    bool any_visible = false;
    bool repaint = false;

    // Players' emulated controllers first.
    const auto& settings_players = Settings::values.players.GetValue();
    std::array<Input, MaxPlayers> inputs{};
    std::array<bool, MaxPlayers> keyboard_only{};
    for (int i = 0; i < MaxPlayers; ++i) {
        auto* controller = hid_core.GetEmulatedControllerByIndex(static_cast<std::size_t>(i));
        // The settings record of the controller that feeds this player.
        auto feed = static_cast<std::size_t>(i);
        if (i == 0 && (!controller || !controller->IsConnected())) {
            controller = hid_core.GetEmulatedControllerByIndex(HandheldIndex);
            feed = static_cast<std::size_t>(HandheldIndex);
        }
        if (!controller || !controller->IsConnected()) {
            continue;
        }
        Input& in = inputs[static_cast<std::size_t>(i)];
        in.connected = true;
        in.buttons = static_cast<u64>(controller->GetNpadButtons().raw);
        const auto motions = controller->GetMotions();
        auto gyro = motions[0].gyro;
        if (gyro.Length() == 0.0f) {
            gyro = motions[1].gyro;
        }
        in.gyro_seen = gyro.Length() > 1e-5f;
        in.yaw = gyro.elems[2];
        in.pitch = gyro.elems[0];
        const auto sticks = controller->GetSticks();
        in.left_x = static_cast<float>(sticks.left.x) / StickMax;
        in.left_y = static_cast<float>(sticks.left.y) / StickMax;
        in.right_x = static_cast<float>(sticks.right.x) / StickMax;
        in.right_y = static_cast<float>(sticks.right.y) / StickMax;
        const std::string engine = EngineOf(settings_players[feed]);
        keyboard_only[static_cast<std::size_t>(i)] = engine.empty() || engine == "keyboard";
    }

    // Then every game controller read directly. One mapped to a player lends that player its gyro
    // when the mapping has none (motion on keys, say); any other takes the first free player.
    std::array<bool, MaxPlayers> taken{};
    for (const auto& pad : pads->Snapshot()) {
        int slot = -1;
        for (int i = 0; i < MaxPlayers; ++i) {
            const auto& setting = settings_players[static_cast<std::size_t>(i)];
            if (setting.connected && MappedTo(setting, pad)) {
                slot = i;
                break;
            }
        }
        // A pad mapped to the handheld slot is player 1's (the handheld controller reads as
        // player 1 here), and the controller navigation already reads its buttons.
        if (const auto& handheld = settings_players[HandheldIndex];
            slot < 0 && handheld.connected && MappedTo(handheld, pad)) {
            slot = 0;
        }
        if (slot >= 0) {
            Input& in = inputs[static_cast<std::size_t>(slot)];
            if (!in.gyro_seen && pad.has_gyro) {
                in.gyro_seen = true;
                in.yaw = pad.yaw;
                in.pitch = pad.pitch;
            }
            continue;
        }
        for (int i = 0; i < MaxPlayers; ++i) {
            const auto s = static_cast<std::size_t>(i);
            if (!taken[s] && (!inputs[s].connected || keyboard_only[s])) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            continue;
        }
        const auto s = static_cast<std::size_t>(slot);
        taken[s] = true;
        inputs[s] = Input{true,       true,        pad.buttons,  pad.has_gyro, pad.yaw,
                          pad.pitch,  pad.left_x,  pad.left_y,   pad.right_x,  pad.right_y};
    }

    for (int i = 0; i < MaxPlayers; ++i) {
        auto& player = players[static_cast<std::size_t>(i)];
        const Input& in = inputs[static_cast<std::size_t>(i)];
        if (!in.connected) {
            if (player.connected || player.visible) {
                LeaveHover(i);
                player = Player{};
                repaint = true;
            }
            continue;
        }
        if (!player.connected) {
            player.connected = true;
            player.position = Pointer::StartPosition(i, w, h);
        }

        const u64 buttons = in.buttons;
        u64 pressed = prime ? 0 : (buttons & ~player.buttons);
        player.buttons = buttons;
        if (joining && in.direct) {
            player.nav_key = 0;
            continue;
        }

        // A directly read pad moves the menu focus with the d-pad and left stick, as player 1's
        // mapped controller does through the controller navigation.
        int nav = 0;
        if (in.direct) {
            if ((buttons & DUp) || in.left_y > NavStick) {
                nav = Qt::Key_Up;
            } else if ((buttons & DDown) || in.left_y < -NavStick) {
                nav = Qt::Key_Down;
            } else if ((buttons & DLeft) || in.left_x < -NavStick) {
                nav = Qt::Key_Left;
            } else if ((buttons & DRight) || in.left_x > NavStick) {
                nav = Qt::Key_Right;
            }
        }
        const auto navigate = [&] {
            if (prime || nav == 0) {
                player.nav_key = nav;
                return;
            }
            if (nav != player.nav_key) {
                player.nav_key = nav;
                player.nav_next = now + NavFirstRepeatMs;
            } else if (now >= player.nav_next) {
                player.nav_next = now + NavRepeatMs;
            } else {
                return;
            }
            // The focus moved by keys: the pointer steps aside so A acts on the focus.
            LeaveHover(i);
            player.visible = false;
            player.trail.clear();
            repaint = true;
            SendMenuKey(i, nav);
        };

        if (in_dialog && in.direct) {
            navigate();
            if (pressed & ButtonA) {
                SendKeyToDialog(window(), Qt::Key_Return);
            }
            if (pressed & ButtonB) {
                SendKeyToDialog(window(), Qt::Key_Escape);
            }
            continue;
        }
        if (!shown) {
            continue;
        }
        navigate();

        // Moving the menu with the d-pad or the stick turns the gyro pointer off; it comes back
        // when neither has been touched for 5 seconds and the controller is turned.
        const bool dpad_used = (buttons & (DUp | DDown | DLeft | DRight)) != 0;
        const bool stick_used = (i == 0 || in.direct) &&
                                (std::abs(in.left_x) > MenuStick || std::abs(in.left_y) > MenuStick);
        if (dpad_used || stick_used) {
            player.last_nav_input = now;
            player.gyro_off = true;
            if (player.visible) {
                LeaveHover(i);
                player.visible = false;
                player.trail.clear();
                repaint = true;
            }
        }
        float yaw = in.yaw;
        float pitch = in.pitch;
        if (player.gyro_off) {
            const bool turning = std::abs(in.yaw) + std::abs(in.pitch) > GyroWakeTurns;
            if (now - player.last_nav_input >= GyroRestMs && turning) {
                player.gyro_off = false;
            } else {
                yaw = 0;
                pitch = 0;
            }
        }

        // Gyro: yaw turns the pointer left and right, pitch moves it up and down.
        if (in.gyro_seen) {
            player.seen_gyro = true;
        }
        float stick_x = in.right_x;
        float stick_y = in.right_y;
        if (i != 0 && !in.direct && std::abs(stick_x) + std::abs(stick_y) < 0.2f) {
            // Other mapped players may point with the left stick too; player 1's and directly
            // read pads' move the focus.
            stick_x = in.left_x;
            stick_y = in.left_y;
        }
        const auto step = Pointer::Advance(player.position, player.velocity, player.seen_gyro,
                                           yaw * TurnsToRadians, pitch * TurnsToRadians,
                                           stick_x, stick_y, dt, w, h);
        const float moved = std::abs(step.position.x - player.position.x) +
                            std::abs(step.position.y - player.position.y);
        player.position = step.position;
        player.velocity = step.velocity;

        // Hold the left stick in to bring the pointer back to the middle.
        if (buttons & StickL) {
            if (player.recentre_since < 0) {
                player.recentre_since = now;
            } else if (now - player.recentre_since >= RecentreHoldMs) {
                player.position = Pointer::Centre(w, h);
                player.velocity = {};
                player.recentre_since = now + 1000000; // Once per hold.
                player.last_motion = now;
                player.visible = true;
                Hover(i);
            }
        } else {
            player.recentre_since = -1;
        }

        if (moved > 0.4f) {
            player.visible = true;
            player.last_motion = now;
            Hover(i);
        }
        if (player.visible && now - player.last_motion > HideAfterMs) {
            LeaveHover(i);
            player.visible = false;
            player.trail.clear();
            repaint = true;
        }
        if (player.visible) {
            player.trail.push_front(QPointF(player.position.x, player.position.y));
            while (player.trail.size() > TrailLength) {
                player.trail.pop_back();
            }
            repaint = true;
            any_visible = true;
        }

        if (pressed != 0) {
            if (in.direct) {
                // A clicks under the pointer while it shows, otherwise presses the focus.
                if (pressed & ButtonA) {
                    if (player.visible) {
                        Click(i);
                    } else {
                        SendKey(i, Qt::Key_Return);
                    }
                }
                if (pressed & ButtonB) {
                    SendKey(i, Qt::Key_Escape);
                }
            } else {
                // Player 1's A and B already reach the page as Enter and Escape through the
                // controller navigation, which acts on what the pointer hovers.
                if ((pressed & ButtonA) && i != 0) {
                    // Under the pointer only while it shows; a hidden one presses the focus.
                    if (player.visible) {
                        Click(i);
                    } else {
                        SendKey(i, Qt::Key_Return);
                    }
                }
                if ((pressed & ButtonB) && i != 0) {
                    SendKey(i, Qt::Key_Escape);
                }
            }
            if (pressed & (ButtonL | ButtonZL)) {
                SendKey(i, Qt::Key_PageUp);
            }
            if (pressed & (ButtonR | ButtonZR)) {
                SendKey(i, Qt::Key_PageDown);
            }
        }
    }
    prime = false;

    const bool want_visible = shown && any_visible;
    if (want_visible != isVisible()) {
        setVisible(want_visible);
    }
    if (want_visible) {
        raise();
    }
    if (repaint && isVisible()) {
        update();
    }
}

bool PointerLayer::eventFilter(QObject* watched, QEvent* event) {
    if (watched == parentWidget() && event->type() == QEvent::Resize) {
        setGeometry(parentWidget()->rect());
        for (auto& player : players) {
            player.position =
                Pointer::Clamp(player.position, static_cast<float>(width()),
                               static_cast<float>(height()));
        }
    } else if (running && !sending && event->type() == QEvent::MouseMove) {
        // The mouse moves player 1's pointer while it is over the window. Nothing is done under
        // the other home screens, where the pointers aren't read.
        auto* widget = qobject_cast<QWidget*>(watched);
        if (widget && widget->window() == window() && parentWidget() &&
            parentWidget()->isAncestorOf(widget)) {
            const auto* mouse = static_cast<QMouseEvent*>(event);
            const QPointF pos = parentWidget()->mapFromGlobal(mouse->globalPosition());
            auto& player = players[0];
            player.position = Pointer::Clamp({static_cast<float>(pos.x()),
                                              static_cast<float>(pos.y())},
                                             static_cast<float>(width()),
                                             static_cast<float>(height()));
            player.velocity = {};
            player.trail.clear();
        }
    }
    return QWidget::eventFilter(watched, event);
}

void PointerLayer::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const qreal scale = std::max(1.0, std::min(width(), height()) / 560.0);
    // A mouse-style arrow, tip at the origin, in units of the classic 12 x 19 cursor.
    QPainterPath arrow;
    arrow.moveTo(0, 0);
    arrow.lineTo(0, 17);
    arrow.lineTo(4.2, 13.2);
    arrow.lineTo(7.2, 19.6);
    arrow.lineTo(10.0, 18.4);
    arrow.lineTo(7.0, 12.2);
    arrow.lineTo(12.4, 12.2);
    arrow.closeSubpath();
    // Draw player 1 last so it sits on top.
    for (int i = MaxPlayers - 1; i >= 0; --i) {
        const auto& player = players[static_cast<std::size_t>(i)];
        if (!player.visible || player.trail.empty()) {
            continue;
        }
        const QColor color = Theme::PlayerColor(i);
        const QPointF tip = player.trail.front();
        p.save();
        p.translate(tip);
        p.scale(scale * 1.35, scale * 1.35);
        // Soft shadow, then the coloured arrow with a white edge so it reads on any art.
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0, 0, 0, 70));
        p.drawPath(arrow.translated(1.2, 1.6));
        p.setBrush(color);
        p.setPen(QPen(Qt::white, 1.3, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawPath(arrow);
        p.restore();

        // The player number on a small tag beside the arrow.
        p.setFont(Theme::Font(static_cast<int>(11 * scale), 800));
        const QString label = QStringLiteral("P%1").arg(i + 1);
        const qreal tw = p.fontMetrics().horizontalAdvance(label) + 10 * scale;
        const QRectF tag(tip.x() + 15 * scale, tip.y() + 19 * scale, tw, 17 * scale);
        p.setPen(QPen(Qt::white, 1.2));
        p.setBrush(color);
        p.drawRoundedRect(tag, tag.height() / 2, tag.height() / 2);
        p.setPen(Qt::white);
        p.drawText(tag, Qt::AlignCenter, label);
    }
}

} // namespace Channel
