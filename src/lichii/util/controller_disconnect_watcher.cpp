// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <utility>

#include "common/param_package.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "lichii/util/controller_disconnect_watcher.h"

namespace {

std::string DeviceKey(const Common::ParamPackage& params) {
    return params.Get("engine", "") + "|" + params.Get("guid", "") + "|" +
           std::to_string(params.Get("port", 0)) + "|" + std::to_string(params.Get("pad", 0));
}

// Inputs stored inside another one: a second binding, and the buttons that stand in for a stick.
constexpr std::array NestedInputs{"alt", "up", "down", "left", "right", "modifier"};

bool IsMappedTo(const Common::ParamPackage& params, const std::string& device_key) {
    return DeviceKey(params) == device_key ||
           std::ranges::any_of(NestedInputs, [&](const char* name) {
               return params.Has(name) &&
                      IsMappedTo(Common::ParamPackage{params.Get(name, "")}, device_key);
           });
}

// What the connected players play with now. A controller that stands in for a saved one that is away
// is only in the live bindings, not in the settings.
// Motion is left out: a motion server isn't the controller in the player's hands.
std::vector<Common::ParamPackage> InputsInUse(const Core::HID::HIDCore& hid_core) {
    std::vector<Common::ParamPackage> inputs;
    const auto& players = Settings::values.players.GetValue();
    for (std::size_t index = 0; index < players.size(); ++index) {
        const auto& player = players[index];
        if (!player.connected) {
            continue;
        }
        const auto* const controller = hid_core.GetEmulatedControllerByIndex(index);
        if (controller != nullptr && controller->HasTemporaryInputParams()) {
            for (std::size_t i = 0; i < player.buttons.size(); ++i) {
                inputs.push_back(controller->GetButtonParam(i));
            }
            for (std::size_t i = 0; i < player.analogs.size(); ++i) {
                inputs.push_back(controller->GetStickParam(i));
            }
            continue;
        }
        for (const auto& button : player.buttons) {
            inputs.emplace_back(button);
        }
        for (const auto& analog : player.analogs) {
            inputs.emplace_back(analog);
        }
    }
    return inputs;
}

} // namespace

bool ControllerDisconnectWatcher::Update(const std::vector<Common::ParamPackage>& devices,
                                         const Core::HID::HIDCore& hid_core,
                                         bool can_pause) {
    std::vector<std::string> connected;
    for (const auto& device : devices) {
        connected.push_back(DeviceKey(device));
    }
    lost |= std::ranges::any_of(controllers_in_use, [&](const std::string& key) {
        return std::ranges::find(connected, key) == connected.end();
    });

    const auto inputs = InputsInUse(hid_core);
    std::erase_if(connected, [&](const std::string& key) {
        return std::ranges::none_of(inputs,
                                    [&](const auto& input) { return IsMappedTo(input, key); });
    });
    controllers_in_use = std::move(connected);
    return can_pause && std::exchange(lost, false);
}

void ControllerDisconnectWatcher::Reset() {
    controllers_in_use.clear();
    lost = false;
}
