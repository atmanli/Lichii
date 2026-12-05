// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/input.h"
#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"

namespace {

using namespace std::chrono_literals;
using Core::HID::EmulatedController;
using Core::HID::NpadIdType;

constexpr char Engine[] = "device_lifetime_test";

// A device call that the test holds open until it lets it go, and a record of which devices were
// destroyed meanwhile. Devices get a serial number; the test arms one device's call.
struct Gate {
    std::atomic<int> next_serial{0};
    std::atomic<int> armed{-1};
    std::atomic<int> entered{-1};
    std::atomic<bool> release{false};
    std::atomic<int> destroyed_while_inside{0};

    void Enter(int serial) {
        if (armed.load() != serial) {
            return;
        }
        entered = serial;
        while (!release.load()) {
            std::this_thread::sleep_for(1ms);
        }
        entered = -1;
    }
    void Destroyed(int serial) {
        if (entered.load() == serial) {
            destroyed_while_inside.fetch_add(1);
        }
    }
};

Gate gate;

class TestOutput final : public Common::Input::OutputDevice {
public:
    TestOutput() : serial{gate.next_serial.fetch_add(1)} {}
    ~TestOutput() override {
        gate.Destroyed(serial);
    }
    bool IsVibrationEnabled() override {
        gate.Enter(serial);
        return true;
    }
    const int serial;
};

class TestInput final : public Common::Input::InputDevice {
public:
    TestInput() : serial{gate.next_serial.fetch_add(1)} {}
    ~TestInput() override {
        gate.Destroyed(serial);
    }
    void ForceUpdate() override {
        gate.Enter(serial);
    }
    const int serial;
};

std::atomic<int> last_output_left{-1};
std::atomic<TestInput*> last_motion{nullptr};

struct OutputFactory final : Common::Input::Factory<Common::Input::OutputDevice> {
    std::unique_ptr<Common::Input::OutputDevice> Create(const Common::ParamPackage& params) override {
        auto device = std::make_unique<TestOutput>();
        if (params.Get("side", "") == "left") {
            last_output_left = device->serial;
        }
        return device;
    }
};

struct InputFactory final : Common::Input::Factory<Common::Input::InputDevice> {
    std::unique_ptr<Common::Input::InputDevice> Create(const Common::ParamPackage& params) override {
        auto device = std::make_unique<TestInput>();
        if (params.Has("motion")) {
            last_motion = device.get();
        }
        return device;
    }
};

struct Fixture {
    Fixture() : saved{Settings::values.players.GetValue()[0]} {
        Common::Input::RegisterOutputFactory(Engine, std::make_shared<OutputFactory>());
        Common::Input::RegisterInputFactory(Engine, std::make_shared<InputFactory>());
        auto& player = Settings::values.players.GetValue()[0];
        player.connected = true;
        player.controller_type = Settings::ControllerType::ProController;
        player.vibration_enabled = true;
        for (auto& button : player.buttons) {
            button = fmt::format("engine:{}", Engine);
        }
        // The left side's output device is made from this button's params.
        player.buttons[Settings::NativeButton::DRight] = fmt::format("engine:{},side:left", Engine);
        for (auto& motion : player.motions) {
            motion = fmt::format("engine:{},motion:1", Engine);
        }
        gate.armed = -1;
        gate.release = false;
        gate.destroyed_while_inside = 0;
    }
    ~Fixture() {
        Settings::values.players.GetValue()[0] = saved;
        Common::Input::UnregisterOutputFactory(Engine);
        Common::Input::UnregisterInputFactory(Engine);
    }
    Settings::PlayerInput saved;
};

bool WaitFor(const auto& predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

// Runs `call` on one thread until it is inside the armed device, reloads the controller's input on
// another, and checks that the device is not destroyed before the call returns.
void CheckReloadWaitsForCall(EmulatedController& controller, int serial, const auto& call) {
    gate.armed = serial;
    std::thread caller{call};
    REQUIRE(WaitFor([&] { return gate.entered.load() == serial; }));

    std::atomic<bool> reloaded{false};
    std::thread reloader{[&] {
        controller.ReloadFromSettings();
        reloaded = true;
    }};
    // Give the reload time to reach the old devices.
    std::this_thread::sleep_for(200ms);
    CHECK_FALSE(reloaded.load());
    CHECK(gate.destroyed_while_inside.load() == 0);

    gate.release = true;
    caller.join();
    reloader.join();
    CHECK(reloaded.load());
    CHECK(gate.destroyed_while_inside.load() == 0);
}

} // namespace

TEST_CASE("Reloading a controller waits for a call into its output device",
          "[hid][emulated_controller]") {
    const Fixture fixture;
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();
    const int serial = last_output_left.load();
    REQUIRE(serial >= 0);

    CheckReloadWaitsForCall(controller, serial, [&] { controller.IsVibrationEnabled(0); });
    CHECK(last_output_left.load() != serial);
    controller.UnloadInput();
}

TEST_CASE("Reloading a controller waits for a motion refresh in progress",
          "[hid][emulated_controller]") {
    const Fixture fixture;
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();
    TestInput* const motion = last_motion.load();
    REQUIRE(motion != nullptr);
    // A button-type motion sample asks StatusUpdate to refresh the device every update.
    motion->TriggerOnChange({.type = Common::Input::InputType::Button});

    CheckReloadWaitsForCall(controller, motion->serial, [&] { controller.StatusUpdate(); });
    controller.UnloadInput();
}

TEST_CASE("Unloading a controller waits for a call into its output device",
          "[hid][emulated_controller]") {
    const Fixture fixture;
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();
    const int serial = last_output_left.load();
    REQUIRE(serial >= 0);

    gate.armed = serial;
    std::thread caller{[&] { controller.IsVibrationEnabled(0); }};
    REQUIRE(WaitFor([&] { return gate.entered.load() == serial; }));
    std::atomic<bool> unloaded{false};
    std::thread unloader{[&] {
        controller.UnloadInput();
        unloaded = true;
    }};
    std::this_thread::sleep_for(200ms);
    CHECK_FALSE(unloaded.load());
    gate.release = true;
    caller.join();
    unloader.join();
    CHECK(unloaded.load());
    CHECK(gate.destroyed_while_inside.load() == 0);
}
