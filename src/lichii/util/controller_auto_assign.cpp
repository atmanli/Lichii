// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <vector>

#include "common/logging.h"
#include "common/param_package.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_util.h"
#include "input_common/main.h"
#include "lichii/util/controller_auto_assign.h"

void AutoAssignController(Core::HID::HIDCore& hid_core,
                          InputCommon::InputSubsystem& input_subsystem, AutoAssignState& state) {
    auto& players = Settings::values.players.GetValue();
    if (players.empty()) {
        return;
    }

    // In docked mode the pad the user holds is Player 1, in handheld mode it is the Handheld
    // entry. Only a connected entry is reconciled, and Player 1 wins if both are connected.
    const Core::HID::NpadIdType candidates[2]{Core::HID::NpadIdType::Player1,
                                              Core::HID::NpadIdType::Handheld};
    Settings::PlayerInput* active{};
    Core::HID::NpadIdType active_id{};
    for (const auto id : candidates) {
        const auto index = Service::HID::NpadIdTypeToIndex(id);
        if (index >= players.size() || !players[index].connected) {
            continue;
        }
        active = &players[index];
        active_id = id;
        break;
    }
    if (active == nullptr) {
        return;
    }
    auto& player = *active;
    const char* const player_name =
        active_id == Core::HID::NpadIdType::Handheld ? "Handheld" : "Player 1";

    const auto is_controller_engine = [](const std::string& engine) {
        return engine.empty() || engine == "any" || engine == "sdl" || engine == "joycon" ||
               engine == "gcpad";
    };

    // Only take over when the buttons are controller mappings, "any" or nothing at all.
    // Keyboard, mouse and UDP mappings are explicit choices and are left alone.
    for (const auto& button : player.buttons) {
        if (!is_controller_engine(Common::ParamPackage{button}.Get("engine", ""))) {
            return;
        }
    }

    const auto device_identity = [](const Common::ParamPackage& d) {
        return d.Get("engine", "") + "|" + d.Get("guid", "") + "|" +
               std::to_string(d.Get("port", -1));
    };

    // Leave the choice to the user when more than one controller is connected.
    std::vector<Common::ParamPackage> controllers;
    for (const auto& device : input_subsystem.GetInputDevices()) {
        const auto engine = device.Get("engine", "");
        if (engine == "sdl" || engine == "joycon" || engine == "gcpad") {
            controllers.push_back(device);
        }
    }
    if (!state.motion_reconciled_device.empty()) {
        const bool still_connected = std::ranges::any_of(controllers, [&](const auto& d) {
            return device_identity(d) == state.motion_reconciled_device;
        });
        if (!still_connected) {
            state.motion_reconciled_device.clear();
        }
    }
    if (controllers.size() != 1) {
        state.last_key.clear();
        return;
    }
    const auto& device = controllers.front();

    const auto device_engine = device.Get("engine", "");
    const auto device_guid = device.Get("guid", "");
    const auto device_port = device.Get("port", -1);
    const std::string current_device_id = device_identity(device);

    const auto is_on_device = [&](const std::string& input) {
        const Common::ParamPackage param{input};
        return param.Get("engine", "") == device_engine && param.Get("guid", "") == device_guid &&
               param.Get("port", -1) == device_port;
    };

    // The pad of another player stays with that player: this one waits for its own to return.
    // Player 1 and Handheld are the same person.
    for (std::size_t index = 0; index < players.size(); ++index) {
        const auto id = Service::HID::IndexToNpadIdType(index);
        const auto& other = players[index];
        if (!other.connected || id == Core::HID::NpadIdType::Player1 ||
            id == Core::HID::NpadIdType::Handheld) {
            continue;
        }
        if (std::ranges::any_of(other.buttons, is_on_device) ||
            std::ranges::any_of(other.analogs, is_on_device) ||
            std::ranges::any_of(other.motions, is_on_device)) {
            state.last_key.clear();
            return;
        }
    }

    const auto motions = input_subsystem.GetMotionMappingForDevice(device);
    const bool device_has_motion = !motions.empty();

    // Re-evaluate when the pad, its motion capability, or the saved mapping changes: a per-game
    // profile can load stale bindings while the same pad stays connected, and this scan runs every
    // second.
    const std::string device_id_key = current_device_id + (device_has_motion ? "|1|" : "|0|");
    const auto build_mapping_key = [&] {
        std::string key = device_id_key;
        for (const auto& button : player.buttons) {
            key += button;
        }
        for (const auto& analog : player.analogs) {
            key += analog;
        }
        for (const auto& motion : player.motions) {
            key += motion;
        }
        return key;
    };
    std::string mapping_key = build_mapping_key();
    if (mapping_key == state.last_key) {
        return;
    }
    state.last_key = std::move(mapping_key);

    // Already bound to the pad that is connected: nothing to do, unless the pad has motion and a
    // motion slot is unset (before reconciliation) or points to a stale controller.
    if (std::ranges::any_of(player.buttons, is_on_device)) {
        if (!device_has_motion) {
            return;
        }
        auto* controller = hid_core.GetEmulatedController(active_id);
        if (controller == nullptr) {
            return;
        }
        const bool already_reconciled = state.motion_reconciled_device == current_device_id;
        const auto display = device.Get("display", "controller");
        bool updated = false;
        for (const auto& [index, mapping] : motions) {
            const auto slot = static_cast<std::size_t>(index);
            if (slot >= player.motions.size() || is_on_device(player.motions[slot])) {
                continue;
            }
            const std::string slot_engine = Common::ParamPackage{player.motions[slot]}.Get("engine", "");
            if (!is_controller_engine(slot_engine)) {
                continue;
            }
            if (already_reconciled && (slot_engine.empty() || slot_engine == "any")) {
                continue;
            }
            auto param = mapping;
            param.Set("display", display);
            player.motions[slot] = param.Serialize();
            controller->SetMotionParam(slot, param);
            updated = true;
        }
        state.motion_reconciled_device = current_device_id;
        if (!updated) {
            return;
        }
        state.last_key = build_mapping_key();
        LOG_INFO(Frontend, "Auto-assigned motion for {} to {} (engine={} guid={} port={})",
                 player_name, display, device_engine, device_guid, device_port);
        return;
    }

    const auto display = device.Get("display", "controller");
    const auto buttons = input_subsystem.GetButtonMappingForDevice(device);
    if (buttons.empty()) {
        return;
    }
    auto* controller = hid_core.GetEmulatedController(active_id);
    if (controller == nullptr) {
        return;
    }

    for (const auto& [index, mapping] : buttons) {
        auto param = mapping;
        param.Set("display", display);
        player.buttons[static_cast<std::size_t>(index)] = param.Serialize();
        controller->SetButtonParam(static_cast<std::size_t>(index), param);
    }
    // Sticks and motion keep a non-controller source the user configured on purpose (a keyboard
    // stick, a cemuhookudp motion server); only controller mappings are replaced.
    for (const auto& [index, mapping] : input_subsystem.GetAnalogMappingForDevice(device)) {
        const auto slot = static_cast<std::size_t>(index);
        if (slot >= player.analogs.size() ||
            !is_controller_engine(Common::ParamPackage{player.analogs[slot]}.Get("engine", ""))) {
            continue;
        }
        auto param = mapping;
        param.Set("display", display);
        player.analogs[slot] = param.Serialize();
        controller->SetStickParam(slot, param);
    }
    for (const auto& [index, mapping] : motions) {
        const auto slot = static_cast<std::size_t>(index);
        if (slot >= player.motions.size() ||
            !is_controller_engine(Common::ParamPackage{player.motions[slot]}.Get("engine", ""))) {
            continue;
        }
        auto param = mapping;
        param.Set("display", display);
        player.motions[slot] = param.Serialize();
        controller->SetMotionParam(slot, param);
    }

    if (device_has_motion) {
        state.motion_reconciled_device = current_device_id;
    } else {
        state.motion_reconciled_device.clear();
    }
    state.last_key = build_mapping_key();
    LOG_INFO(Frontend, "Auto-assigned {} to {} (engine={} guid={} port={})", player_name, display,
             device_engine, device_guid, device_port);
}
