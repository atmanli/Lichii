// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

#include "common/input.h"
#include "common/param_package.h"
#include "common/settings.h"
#include "common/settings_input.h"
#include "hid_core/frontend/input_converter.h"
#include "input_common/main.h"
#include "lichii/channel/pad_reader.h"

namespace Channel {

struct PadReader::Device {
    Pad pad;
    std::vector<std::unique_ptr<Common::Input::InputDevice>> inputs;
};

namespace {

// The buttons the menu uses, with their bit in Core::HID::NpadButton.
constexpr std::array<std::pair<Settings::NativeButton::Values, int>, 16> MenuButtons{{
    {Settings::NativeButton::A, 0},
    {Settings::NativeButton::B, 1},
    {Settings::NativeButton::X, 2},
    {Settings::NativeButton::Y, 3},
    {Settings::NativeButton::LStick, 4},
    {Settings::NativeButton::RStick, 5},
    {Settings::NativeButton::L, 6},
    {Settings::NativeButton::R, 7},
    {Settings::NativeButton::ZL, 8},
    {Settings::NativeButton::ZR, 9},
    {Settings::NativeButton::Plus, 10},
    {Settings::NativeButton::Minus, 11},
    {Settings::NativeButton::DLeft, 12},
    {Settings::NativeButton::DUp, 13},
    {Settings::NativeButton::DRight, 14},
    {Settings::NativeButton::DDown, 15},
}};

bool IsPadEngine(const std::string& engine) {
    return engine == "sdl" || engine == "joycon";
}

// The player whose Controls mapping uses this device, or nullptr.
const Settings::PlayerInput* MappingFor(const Common::ParamPackage& device) {
    for (const auto& player : Settings::values.players.GetValue()) {
        if (!player.connected) {
            continue;
        }
        const Common::ParamPackage a(player.buttons[Settings::NativeButton::A]);
        if (a.Get("engine", "") == device.Get("engine", "") &&
            a.Get("guid", "") == device.Get("guid", "") &&
            a.Get("port", 0) == device.Get("port", 0)) {
            return &player;
        }
    }
    return nullptr;
}

// Changes when the device or its mapping changes, so the inputs are made again.
std::string KeyOf(const Common::ParamPackage& device) {
    std::string key = device.Get("engine", "") + '|' + device.Get("guid", "") + '|' +
                      device.Get("guid2", "") + '|' + std::to_string(device.Get("port", 0));
    if (const auto* player = MappingFor(device)) {
        for (const auto& [native, bit] : MenuButtons) {
            key += '|' + player->buttons[native];
        }
        key += '|' + player->analogs[Settings::NativeAnalog::LStick] + '|' +
               player->analogs[Settings::NativeAnalog::RStick];
    }
    return key;
}

} // namespace

PadReader::PadReader(InputCommon::InputSubsystem* input_) : input(input_) {}

PadReader::~PadReader() {
    // Drop the inputs before the states their callbacks write to.
    for (auto& device : devices) {
        device->inputs.clear();
    }
}

void PadReader::Clear() {
    std::vector<std::unique_ptr<Device>> old;
    {
        std::scoped_lock lock{mutex};
        old.swap(devices);
        keys.clear();
    }
    // As in the destructor: the inputs go before the states their callbacks write to.
    for (auto& device : old) {
        device->inputs.clear();
    }
}

void PadReader::Refresh() {
    if (input == nullptr) {
        return;
    }
    std::vector<Common::ParamPackage> found;
    std::vector<std::string> found_keys;
    for (const auto& device : input->GetInputDevices()) {
        if (IsPadEngine(device.Get("engine", "")) && device.Has("guid")) {
            found.push_back(device);
            found_keys.push_back(KeyOf(device));
        }
    }
    if (found_keys == keys) {
        return;
    }

    std::vector<std::unique_ptr<Device>> next;
    for (const auto& params : found) {
        auto device = std::make_unique<Device>();
        Device* state = device.get();
        state->pad.guid = params.Get("guid", "");
        state->pad.port = params.Get("port", 0);
        state->pad.params = params.Serialize();

        // The menu follows the buttons set in Settings > Controls for this controller, and the
        // driver's own layout for one that no player uses.
        const Settings::PlayerInput* mapping = MappingFor(params);
        auto buttons = input->GetButtonMappingForDevice(params);
        auto analogs = input->GetAnalogMappingForDevice(params);
        if (mapping != nullptr) {
            for (const auto& [native, bit] : MenuButtons) {
                buttons.insert_or_assign(native, Common::ParamPackage(mapping->buttons[native]));
            }
            for (const auto native : {Settings::NativeAnalog::LStick, Settings::NativeAnalog::RStick}) {
                analogs.insert_or_assign(native, Common::ParamPackage(mapping->analogs[native]));
            }
        }
        for (const auto& [native, bit] : MenuButtons) {
            const auto it = buttons.find(native);
            if (it == buttons.end() || it->second.Get("engine", "").empty()) {
                continue;
            }
            auto button = Common::Input::CreateInputDevice(it->second);
            if (!button) {
                continue;
            }
            const u64 mask = 1ULL << bit;
            button->SetCallback({[this, state, mask](const Common::Input::CallbackStatus& status) {
                const bool down = Core::HID::TransformToButton(status).value;
                std::scoped_lock lock{mutex};
                state->pad.buttons = down ? (state->pad.buttons | mask) : (state->pad.buttons & ~mask);
            }});
            state->inputs.push_back(std::move(button));
        }

        for (const auto native : {Settings::NativeAnalog::LStick, Settings::NativeAnalog::RStick}) {
            const auto it = analogs.find(native);
            if (it == analogs.end() || it->second.Get("engine", "").empty()) {
                continue;
            }
            auto stick = Common::Input::CreateInputDevice(it->second);
            if (!stick) {
                continue;
            }
            const bool left = native == Settings::NativeAnalog::LStick;
            stick->SetCallback({[this, state, left](const Common::Input::CallbackStatus& status) {
                const auto value = Core::HID::TransformToStick(status);
                std::scoped_lock lock{mutex};
                (left ? state->pad.left_x : state->pad.right_x) = value.x.value;
                (left ? state->pad.left_y : state->pad.right_y) = value.y.value;
            }});
            state->inputs.push_back(std::move(stick));
        }

        // Asking for the motion mapping also switches the controller's gyro on.
        const auto motions = input->GetMotionMappingForDevice(params);
        for (const auto native : {Settings::NativeMotion::MotionRight,
                                  Settings::NativeMotion::MotionLeft}) {
            const auto it = motions.find(native);
            if (it == motions.end()) {
                continue;
            }
            auto motion = Common::Input::CreateInputDevice(it->second);
            if (!motion) {
                continue;
            }
            motion->SetCallback({[this, state](const Common::Input::CallbackStatus& status) {
                if (status.type != Common::Input::InputType::Motion) {
                    return;
                }
                const auto value = Core::HID::TransformToMotion(status);
                std::scoped_lock lock{mutex};
                // Same axes as the emulated controller: x is pitch, z is yaw, in turns/s.
                state->pad.pitch = value.gyro.x.value;
                state->pad.yaw = value.gyro.z.value;
                if (std::abs(value.gyro.x.value) + std::abs(value.gyro.y.value) +
                        std::abs(value.gyro.z.value) >
                    1e-5f) {
                    state->pad.has_gyro = true;
                }
            }});
            state->inputs.push_back(std::move(motion));
            break; // One sensor is enough to point with.
        }
        next.push_back(std::move(device));
    }

    std::vector<std::unique_ptr<Device>> old;
    {
        std::scoped_lock lock{mutex};
        old = std::exchange(devices, std::move(next));
        keys = std::move(found_keys);
    }
    for (auto& device : old) {
        device->inputs.clear();
    }
}

std::vector<PadReader::Pad> PadReader::Snapshot() const {
    std::scoped_lock lock{mutex};
    std::vector<Pad> pads;
    pads.reserve(devices.size());
    for (const auto& device : devices) {
        pads.push_back(device->pad);
    }
    return pads;
}

} // namespace Channel
